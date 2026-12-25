/* dstar_modem.c -- see dstar_modem.h.
 *
 * Receive and transmit logic ported from OpenMT Radio's DstarMode (clients/openmt_radio/core/dstar_mode.cpp, which
 * follows protocols/DSTAR/dstar_host.c).  Comments that explain the signal handling are from there. */

#include <string.h>

#include "dstar_modem.h"
#include "dstar_codec.h"
#include "dstar_fec.h"

#define SIGNAL_LEVEL    8.0f            /* average sample magnitude below which there is nothing to look at */
#define SYNC_CORR       0.84f           /* correlation with the sync that starts a header (the bits before it alone: 0.81) */
#define QUIET_RATIO     0.2f            /* a call is over when the level falls below this part of its level at the start */
#define QUIET_SAMPLES   2400U           /* 100 ms of nothing ends a call */
#define HEADER_SKIP     4U              /* the host's sync match takes these first four (always zero) header bits */
#define HEADER_BITS     664U            /* 4 skipped + 660 coded bits */
#define END_ERRORS      3U              /* bit errors allowed in the 48 bit end pattern */
#define FRAME_BITS      96U             /* 72 bits of voice, 24 of slow data */
#define RING_MASK       (DSTAR_RING - 1U)

/* dstar_host's GMSK pulse (TX_GAUSSIAN_0_35_FILTER as arm_fir_interpolate_q15 applies it): three symbols, five samples each */
static const int32_t PULSE[15] = { 0, 0, 0, 0, 1001, 3514, 9333, 18751, 28499, 32767, 28499, 18751, 9333, 3514, 1001 };

static const uint8_t DATA_SYNC[3]  = { 0x55U, 0x2DU, 0x16U };
static const uint8_t END_SYNC[6]   = { 0x55U, 0x55U, 0x55U, 0x55U, 0xC8U, 0x7AU };
static const uint64_t END_PATTERN  = 0x0000AAAAAAAA135EULL;     /* the end pattern as the receiver's bit register sees it */
static const uint8_t FRAME_SYNC[2] = { 0xEAU, 0xA6U };          /* before the header, after the bit sync */

/* AMBE silence and the slow data of a frame without a message (the sync pattern in frame 0, scrambled filler otherwise) */
static const uint8_t AMBE_SILENCE[9] = { 0x9EU, 0x8DU, 0x32U, 0x32U, 0x26U, 0x1AU, 0x3FU, 0x61U, 0xE8U };
static const uint8_t SLOW_FILLER[3]  = { 0x16U, 0x29U, 0xF5U };

/* the bit sync and frame sync as the receiver's register sees them: the last 32 bits before the header */
static uint32_t syncPattern(void)
{
    static uint32_t v = 0U;
    static bool done = false;

    if (!done)
    {
        const uint8_t bytes[4] = { 0xAAU, 0xAAU, FRAME_SYNC[0], FRAME_SYNC[1] };

        for (unsigned int i = 0U; i < 4U; i++)
        {
            for (unsigned int k = 0U; k < 8U; k++)
            {
                v = (v << 1) | ((bytes[i] >> k) & 1U);          /* bits go out least significant first */
            }
        }
        done = true;
    }
    return v;
}

static inline unsigned int popcount32(uint32_t v)
{
    v = v - ((v >> 1) & 0x55555555U);
    v = (v & 0x33333333U) + ((v >> 2) & 0x33333333U);
    v = (v + (v >> 4)) & 0x0F0F0F0FU;
    return (v * 0x01010101U) >> 24;
}

static inline unsigned int popcount64(uint64_t v)
{
    return popcount32((uint32_t)v) + popcount32((uint32_t)(v >> 32));
}

static inline float ringAt(const DstarModem* m, uint64_t i)
{
    return (float)m->ring[i & RING_MASK];
}

/* the three samples around i, less the offset: what a bit is decided from */
static inline float bitValue(const DstarModem* m, uint64_t i)
{
    return ringAt(m, i - 1U) + ringAt(m, i) + ringAt(m, i + 1U) - 3.0f * m->dc;
}

static void padCall(char* d, const char* s, size_t width)
{
    size_t i = 0U;

    for (; i < width && s[i] != '\0'; i++)
    {
        d[i] = s[i];
    }
    for (; i < width; i++)
    {
        d[i] = ' ';
    }
}

void dstarHeaderSet(DstarHeader* h, const char* rpt2, const char* rpt1, const char* ur, const char* my, const char* suffix)
{
    memset(h, 0x00, sizeof(*h));
    padCall(h->rpt2, rpt2, 8U);
    padCall(h->rpt1, rpt1, 8U);
    padCall(h->ur, ur, 8U);
    padCall(h->my, my, 8U);
    padCall(h->suffix, suffix, 4U);
}

void dstarModemInit(DstarModem* m, const DstarCallbacks* cb, void* ctx)
{
    memset(m, 0x00, sizeof(*m));
    m->cb = *cb;
    m->ctx = ctx;
    m->txLevel = 1.0f;
    dstarRxReset(m);
}

void dstarRxReset(DstarModem* m)
{
    m->state = DSTAR_RX_SEARCH;
    m->bitCount = 0U;
    m->prevBit = -1;
    m->quietFrom = 0U;
}

/* ------------------------------------------------------------------------------------------------------------ */
/* Receive                                                                                                      */
/* ------------------------------------------------------------------------------------------------------------ */

static void rxEnd(DstarModem* m, DstarEnd how)
{
    if (!m->rxActive)
    {
        return;
    }
    m->rxActive = false;
    m->rxErrs = 0UL;
    m->rxBits = 0UL;
    if (m->cb.onEnd)
    {
        m->cb.onEnd(m->ctx, how);
    }
}

static void trimCopy(char* dst, const uint8_t* src, size_t width)
{
    memcpy(dst, src, width);
    dst[width] = '\0';
}

static void rxHeader(DstarModem* m)
{
    uint8_t in[83], out[42];
    DstarHeader h;

    memcpy(in, m->hdr, sizeof(in));
    memset(out, 0x00, sizeof(out));

    if (!dstarRxHeader(in, out))
    {
        /* a false sync, or a header too damaged to read */
        m->badHeaders++;
        dstarRxReset(m);
        return;
    }

    memcpy(h.flags, out, 3U);
    trimCopy(h.rpt2, out + 3, 8U);
    trimCopy(h.rpt1, out + 11, 8U);
    trimCopy(h.ur, out + 19, 8U);
    trimCopy(h.my, out + 27, 8U);
    trimCopy(h.suffix, out + 35, 4U);

    if (m->rxActive)
    {
        rxEnd(m, DSTAR_END_LOST);               /* a new header: the call before it never ended */
    }

    m->goodHeaders++;
    m->rxActive = true;
    m->rxErrs = 0UL;
    m->rxBits = 0UL;
    if (m->cb.onHeader)
    {
        m->cb.onHeader(m->ctx, &h);
    }

    m->state = DSTAR_RX_DATA;
    m->bitCount = 0U;
    m->frameIndex = 0U;
    m->syncMisses = 0U;
    m->eotReg = 0U;
    memset(m->frame, 0x00, sizeof(m->frame));
}

static void rxFrame(DstarModem* m)
{
    unsigned int pos = m->frameIndex % 21U;

    if (pos == 0U)
    {
        /* the frame sync: its absence a few times in a row means the signal is not a D-STAR call any more */
        unsigned int wrong = 0U;

        for (unsigned int k = 0U; k < 3U; k++)
        {
            wrong += popcount32((uint32_t)(m->frame[9U + k] ^ DATA_SYNC[k]));
        }
        if (wrong > 6U)
        {
            if (++m->syncMisses >= 3U)
            {
                rxEnd(m, DSTAR_END_LOST);
                dstarRxReset(m);
                return;
            }
        }
        else
        {
            m->syncMisses = 0U;
        }
    }

    uint8_t out[DSTAR_FRAME_BYTES];

    memcpy(out, m->frame, sizeof(out));
    m->rxErrs += dstarFecErrors(out, true);         /* the errors it finds are corrected before the frame goes on */
    m->rxBits += DSTAR_FEC_BITS_PER_FRAME;

    if (m->cb.onFrame)
    {
        m->cb.onFrame(m->ctx, m->frameIndex, out);
    }
    m->frameIndex++;
}

static void rxBit(DstarModem* m, bool bit)
{
    if (m->state == DSTAR_RX_HEADER)
    {
        if (bit && m->bitCount >= HEADER_SKIP)
        {
            unsigned int k = m->bitCount - HEADER_SKIP;     /* dstarRxHeader's buffer starts after them */

            m->hdr[k >> 3] |= (uint8_t)(1U << (k & 7U));
        }
        m->bitCount++;
        if (m->bitCount == HEADER_BITS)
        {
            rxHeader(m);
        }
        return;
    }

    /* the voice frames: the end pattern is looked for at every bit (rxSync looks for the start of a new call) */
    m->eotReg = ((m->eotReg << 1) | (bit ? 1U : 0U)) & 0xFFFFFFFFFFFFULL;

    if (m->frameIndex > 0U && popcount64(m->eotReg ^ END_PATTERN) <= END_ERRORS)
    {
        rxEnd(m, DSTAR_END_NORMAL);
        dstarRxReset(m);
        return;
    }

    if (bit)
    {
        m->frame[m->bitCount >> 3] |= (uint8_t)(1U << (m->bitCount & 7U));
    }
    m->bitCount++;
    if (m->bitCount == FRAME_BITS)
    {
        m->bitCount = 0U;
        rxFrame(m);
        memset(m->frame, 0x00, sizeof(m->frame));
    }
}

/* decides the bits that have arrived, follows the bit clock with the zero crossings of the samples */
static void rxBits(DstarModem* m)
{
    for (;;)
    {
        uint64_t i = (uint64_t)((m->posQ + 128) >> 8);

        if (i + 2U >= m->n)
        {
            return;
        }

        float v = bitValue(m, i);
        int bit = ((v < 0.0f) != m->inv) ? 1 : 0;
        float corr = 0.0f;

        if (m->prevBit >= 0 && bit != m->prevBit)
        {
            /* the crossing between the two centres should be half way (positions relative to 'from') */
            int64_t from = (int64_t)((m->posQ - 5 * 256 + 128) >> 8);
            float mid = (float)(m->posQ - (from << 8)) / 256.0f - 2.5f;
            float best = 1000.0f;

            for (int64_t k = from; k < (int64_t)i; k++)
            {
                float a = ringAt(m, (uint64_t)k) - m->dc;
                float b = ringAt(m, (uint64_t)(k + 1)) - m->dc;

                if ((a < 0.0f) != (b < 0.0f) && a != b)
                {
                    float x = (float)(k - from) + a / (a - b);
                    float d = x - mid;

                    if ((d < 0.0f ? -d : d) < (best < 0.0f ? -best : best))
                    {
                        best = d;
                    }
                }
            }
            if ((best < 0.0f ? -best : best) < 3.0f)
            {
                corr = 0.05f * best;
            }
        }

        m->prevBit = bit;
        m->posQ += (int64_t)((5.0f + corr) * 256.0f + 0.5f);
        rxBit(m, bit != 0);

        if (m->state == DSTAR_RX_SEARCH)
        {
            return;
        }
    }
}

/* c is the sample number that is the candidate centre of a bit: the bit sync and frame sync before a header are looked for
   at each of the five positions in turn.  A match starts the header only a few samples later, when the five positions
   around it can be compared and the one nearest the centre of the bits chosen.  The sync is accepted upside down too. */
/* Looks for the bit sync and frame sync that start a call, at every sample and in every state.

   The match does not use the tracked offset (m->dc): a radio can be 1 to 2 kHz off frequency, more than its deviation, and sweep
   while it keys up.  The pattern is fitted to the 32 bits as amplitude + offset, so the offset comes out of the match, and the bits
   are counted against that.  Some radios (Icom IC-92AD: 110 ms) send a long run of alternating bits first, which matches the sync
   but for three bits, and noise can make that good enough.  So a header that has been started is started again at a better match. */
static void rxSync(DstarModem* m)
{
    if (m->n < DSTAR_SYNC_SPAN + 4U)
    {
        return;
    }

    const uint32_t SYNC = syncPattern();
    uint64_t c = m->n - 2U;                                 /* the centre of the last bit of the pattern */
    float v = (ringAt(m, c - 1U) + ringAt(m, c) + ringAt(m, c + 1U)) * (1.0f / 3.0f);

    m->syncHist[m->syncHistPos] = v;
    m->syncHist[m->syncHistPos + DSTAR_SYNC_SPAN] = v;

    const float* newest = &m->syncHist[m->syncHistPos + DSTAR_SYNC_SPAN];

    m->syncHistPos = (m->syncHistPos + 1U) % DSTAR_SYNC_SPAN;

    float sum = 0.0f, sumSq = 0.0f, sumOnes = 0.0f;
    unsigned int ones = 0U;

    for (unsigned int k = 0U; k < 32U; k++)
    {
        float x = newest[-(int)(5U * k)];

        sum += x;
        sumSq += x * x;
        if (((SYNC >> k) & 1U) != 0U)
        {
            sumOnes += x;
            ones++;
        }
    }

    float n1 = (float)ones, n0 = 32.0f - n1;
    float mean1 = sumOnes / n1, mean0 = (sum - sumOnes) / n0;
    float diff = mean0 - mean1;                             /* positive: a one is the low level, as it should be */
    float power = sumSq - sum * sum * (1.0f / 32.0f);
    float matched = diff * diff * n0 * n1 * (1.0f / 32.0f);  /* the part of the power that the pattern explains */

    if (matched < SYNC_CORR * SYNC_CORR * power || (diff < 0.0f ? -diff : diff) < 2.0f * SIGNAL_LEVEL)
    {
        return;
    }

    float offset = 0.5f * (mean0 + mean1);
    float corr = matched / power;
    unsigned int errs = 0U, tailErrs = 0U;

    for (unsigned int k = 0U; k < 32U; k++)
    {
        bool low = newest[-(int)(5U * k)] < offset;
        bool one = ((SYNC >> k) & 1U) != 0U;

        if ((low == one) != (diff > 0.0f))
        {
            errs++;
            if (k < 16U)
            {
                tailErrs++;
            }
        }
    }
    if (errs > 2U || tailErrs > 2U)
    {
        return;
    }

    if (m->state != DSTAR_RX_SEARCH)
    {
        if (c - m->lockAt <= 4U)
        {
            if (corr <= m->lockCorr)
            {
                return;                                     /* the same sync, one of the samples beside its centre */
            }
        }
        else if (errs > 1U && (m->state == DSTAR_RX_DATA || errs > m->lockErr || corr <= m->lockCorr))
        {
            return;
        }
    }
    if (m->state == DSTAR_RX_DATA)
    {
        rxEnd(m, DSTAR_END_LOST);                           /* a new call: the end of the one before was not heard */
    }

    m->state = DSTAR_RX_HEADER;
    m->inv = diff < 0.0f;
    m->dc = offset;
    m->lockOffset = offset;
    m->level = 0.5f * (diff < 0.0f ? -diff : diff);
    m->lockLevel = m->level;
    m->lockErr = errs;
    m->lockCorr = corr;
    m->lockAt = c;
    m->posQ = (int64_t)(c + 5U) << 8;
    m->prevBit = ((SYNC & 1U) != 0U) ? 1 : 0;
    m->bitCount = 0U;
    m->frameIndex = 0U;
    m->eotReg = 0U;
    m->quietFrom = 0U;
    memset(m->hdr, 0x00, sizeof(m->hdr));
    memset(m->frame, 0x00, sizeof(m->frame));
    m->syncHits++;
}

void dstarRxSample(DstarModem* m, int16_t s)
{
    m->ring[m->n & RING_MASK] = s;
    m->n++;

    float fs = (float)s;

    float mag = fs - m->dc;

    m->level += ((mag < 0.0f ? -mag : mag) - m->level) * (1.0f / 64.0f);
    /* The offset of a receiver differs from burst to burst, and the alternating bits that start a call are balanced: while no call is
       being received the offset is followed quickly, during a call slowly (voice bits are not balanced) */
    m->dc += (fs - m->dc) * (m->state == DSTAR_RX_SEARCH ? (1.0f / 256.0f) : (1.0f / 4096.0f));

    rxSync(m);
    if (m->state == DSTAR_RX_SEARCH)
    {
        return;
    }

    /* a call whose signal has gone */
    if (m->level < QUIET_RATIO * m->lockLevel)
    {
        if (m->quietFrom == 0U)
        {
            m->quietFrom = m->n;
        }
        else if (m->n - m->quietFrom > QUIET_SAMPLES)
        {
            rxEnd(m, DSTAR_END_LOST);
            dstarRxReset(m);
            return;
        }
    }
    else
    {
        m->quietFrom = 0U;
    }

    rxBits(m);
}

/* ------------------------------------------------------------------------------------------------------------ */
/* Transmit                                                                                                     */
/* ------------------------------------------------------------------------------------------------------------ */

bool dstarTxBusy(const DstarModem* m)
{
    return m->txState != DSTAR_TX_IDLE;
}

unsigned int dstarTxQueued(const DstarModem* m)
{
    return (m->txQHead + DSTAR_TXQ - m->txQTail) % DSTAR_TXQ;
}

bool dstarTxBegin(DstarModem* m, const DstarHeader* h, unsigned int syncMs)
{
    uint8_t header[42], coded[83];

    if (m->txState != DSTAR_TX_IDLE)
    {
        return false;
    }

    memset(header, 0x00, sizeof(header));
    memcpy(header, h->flags, 3U);
    memcpy(header + 3, h->rpt2, 8U);
    memcpy(header + 11, h->rpt1, 8U);
    memcpy(header + 19, h->ur, 8U);
    memcpy(header + 27, h->my, 8U);
    memcpy(header + 35, h->suffix, 4U);
    dstarHeaderCrc(header);

    memset(coded, 0x00, sizeof(coded));
    dstarTxHeader(header, coded);

    m->txStream[0] = FRAME_SYNC[0];
    m->txStream[1] = FRAME_SYNC[1];
    memcpy(m->txStream + 2, coded, sizeof(coded));

    m->txHist[0] = m->txHist[1] = m->txHist[2] = 0;
    m->txSyncLeft = (syncMs * 6U) / 10U;                /* 600 bytes a second */
    m->txWaitBytes = 0U;
    m->txQHead = m->txQTail = 0U;
    m->txEndRequested = false;
    m->txFrames = 0U;
    m->txBitLeft = 0U;
    m->txP = 5U;
    m->txPos = m->txLen = 0U;
    m->txState = DSTAR_TX_BITSYNC;
    return true;
}

bool dstarTxPushFrame(DstarModem* m, const uint8_t* frame12)
{
    unsigned int next = (m->txQHead + 1U) % DSTAR_TXQ;

    if (next == m->txQTail)
    {
        return false;
    }
    memcpy(m->txQ[m->txQHead], frame12, DSTAR_FRAME_BYTES);
    m->txQHead = next;
    return true;
}

void dstarTxEnd(DstarModem* m)
{
    m->txEndRequested = true;
}

/* the next byte to modulate, or false when the transmission is over */
static bool txNextByte(DstarModem* m, uint8_t* out)
{
    for (;;)
    {
        switch (m->txState)
        {
        case DSTAR_TX_BITSYNC:
            if (m->txSyncLeft > 0U)
            {
                m->txSyncLeft--;
                *out = 0xAAU;
                return true;
            }
            /* The call must not start without voice behind the header: a frame that is not there when the voice starts
               would be filled with silence and move the frame sync.  Keep the bit sync going (up to 1.5 s) until the
               first frame is queued; the caller queues frames as they arrive from the network. */
            if (m->txQTail == m->txQHead && !m->txEndRequested && m->txWaitBytes < 900U)
            {
                m->txWaitBytes++;
                *out = 0xAAU;
                return true;
            }
            m->txState = DSTAR_TX_HEADER;
            m->txPos = 0U;
            break;

        case DSTAR_TX_HEADER:
            if (m->txPos < sizeof(m->txStream))
            {
                *out = m->txStream[m->txPos++];
                return true;
            }
            m->txState = DSTAR_TX_VOICE;
            m->txPos = m->txLen = 0U;
            break;

        case DSTAR_TX_VOICE:
            if (m->txPos < m->txLen)
            {
                *out = m->txBlock[m->txPos++];
                return true;
            }
            if (m->txQTail != m->txQHead)
            {
                memcpy(m->txBlock, m->txQ[m->txQTail], DSTAR_FRAME_BYTES);
                m->txQTail = (m->txQTail + 1U) % DSTAR_TXQ;
            }
            else if (m->txEndRequested)
            {
                m->txState = DSTAR_TX_END;
                m->txEndLeft = 3U;
                m->txPos = m->txLen = 0U;
                break;
            }
            else
            {
                /* nothing has come: keep the signal going with silence rather than letting the call end on the air */
                unsigned int pos = m->txFrames % 21U;

                memcpy(m->txBlock, AMBE_SILENCE, 9U);
                memcpy(m->txBlock + 9, pos == 0U ? DATA_SYNC : SLOW_FILLER, 3U);
            }
            m->txLen = DSTAR_FRAME_BYTES;
            m->txPos = 0U;
            m->txFrames++;
            break;

        case DSTAR_TX_END:
            if (m->txPos < sizeof(END_SYNC))
            {
                *out = END_SYNC[m->txPos++];
                return true;
            }
            if (--m->txEndLeft > 0U)
            {
                m->txPos = 0U;
                break;
            }
            m->txState = DSTAR_TX_FLUSH;
            m->txFlushLeft = 3U;                /* the last symbols leave the pulse shape */
            return false;

        default:
            return false;
        }
    }
}

/* One sample of the pulse shape: five samples per symbol through the pulse of three symbols */
static inline float txPulse(const DstarModem* m, unsigned int p)
{
    int32_t y = 0;

    for (unsigned int j = 0U; j < 3U; j++)
    {
        y += PULSE[14U - (p + 5U * j)] * m->txHist[j];
    }
    return m->txLevel * (float)y * (1.0f / 32768.0f);
}

int dstarTxSamples(DstarModem* m, float* out, int count)
{
    for (int i = 0; i < count; i++)
    {
        if (m->txState == DSTAR_TX_IDLE)
        {
            out[i] = 0.0f;
            continue;
        }

        if (m->txP >= 5U)
        {
            /* next symbol: a 1 is the low level, bits go out least significant first */
            int x = 0;
            bool flush = (m->txState == DSTAR_TX_FLUSH);

            if (!flush)
            {
                if (m->txBitLeft == 0U)
                {
                    uint8_t b;

                    if (txNextByte(m, &b))
                    {
                        m->txByte = b;
                        m->txBitLeft = 8U;
                    }
                    else
                    {
                        flush = true;           /* the end pattern is out: the pulse shape runs out */
                    }
                }
                if (!flush)
                {
                    x = ((m->txByte & 1U) != 0U) ? -1 : 1;
                    m->txByte >>= 1;
                    m->txBitLeft--;
                }
            }
            if (flush)
            {
                if (m->txFlushLeft == 0U)
                {
                    m->txState = DSTAR_TX_IDLE;
                    out[i] = 0.0f;
                    continue;
                }
                m->txFlushLeft--;
                x = 0;
            }
            m->txHist[2] = m->txHist[1];
            m->txHist[1] = m->txHist[0];
            m->txHist[0] = x;
            m->txP = 0U;
        }
        out[i] = txPulse(m, m->txP);
        m->txP++;
    }
    return count;
}
