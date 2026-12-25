/*
 * Receivers for P25 and DMR (simplex), and the 4FSK transmitter.  See dv_modem.h.
 */
#include "hotspot_config.h"
#include "dv_modem.h"

#if HS_DV

#include <math.h>
#include <string.h>

#include "dsp_tools.h"
#include "hs_dsp.h"

#define SPS             5U              /* samples per symbol at 4800 baud */
#define SYNC_SYMBOLS    24U
#define SYNC_MASK24     0x00FFFFFFU
#define SYNC_SPAN       (SPS * (SYNC_SYMBOLS - 1U))

/* a - b for sample numbers, which wrap around after two days */
static inline int32_t since(uint32_t a, uint32_t b)
{
    return (int32_t)(a - b);
}

static inline unsigned int ones(uint32_t v)
{
    return (unsigned int)__builtin_popcount(v);
}

/* The pulses of p25_host (raised cosine) and dmr_host (root raised cosine), 0.2 roll off, 5 samples per symbol */
static const int16_t P25_PULSE[40] = {
    -897, -1636, -1840, -1278, 0, 1613, 2936, 3310, 2315, 0, -3011, -5627, -6580, -4839,
    0, 7482, 16311, 24651, 30607, 32767, 30607, 24651, 16311, 7482, 0, -4839, -6580, -5627,
    -3011, 0, 2315, 3310, 2936, 1613, 0, -1278, -1840, -1636, -897, 0 };
static const int16_t DMR_PULSE[45] = {
    0, 0, 0, 0, 850, 219, -720, -1548, -1795, -1172, 237, 1927, 3120, 3073, 1447, -1431, -4544, -6442,
    -5735, -1633, 5651, 14822, 23810, 30367, 32767, 30367, 23810, 14822, 5651, -1633, -5735, -6442,
    -4544, -1431, 1447, 3073, 3120, 1927, 237, -1172, -1795, -1548, -720, 219, 850 };

static unsigned int dibitOf(float v, float t0, float t1, float t2)
{
    if (v > t1)
    {
        return v > t2 ? 3U : 2U;
    }
    return v > t0 ? 0U : 1U;
}

static inline void putDibit(uint8_t* out, unsigned int i, unsigned int dibit)
{
    out[i >> 2] |= (uint8_t)(dibit << (6U - 2U * (i & 3U)));
}

/* ------------------------------------------------------------------------------------------------------------ */
/* P25                                                                                                          */
/* ------------------------------------------------------------------------------------------------------------ */
#if HS_P25

#include "p25_func.h"

#define P25_SIGNS       0x04CF5FU       /* the sync word, one bit per symbol: 1 = a positive sample; first symbol on top */
#define P25_ACCEPT      0.80F
#define P25_TRACK       0.55F
#define P25_WINDOW      7               /* samples either side of the expected place */
#define P25_GATE        80.0F           /* mean level of the sync below which there is no signal */

enum
{
    P25_IDLE = 0,
    P25_SYNC,
    P25_NID,
    P25_FRAME
};

/* The signal at a sample, two samples back so that the filter has both of its halves.
   A transmitter made for the P25 receive filter (an average over the whole symbol) lifts the high frequencies, others do
   not: the length of the average is chosen for each frame from its sync word, see p25Lock(). */
static inline float p25At(const P25Modem* m, uint32_t i)
{
    int32_t sum = 0;

    for (int k = -m->half; k <= m->half; k++)
    {
        sum += m->ring[(i - 2U + (uint32_t)k) & (P25M_RING - 1U)];
    }
    return (float)sum / (float)(2 * m->half + 1);
}

static inline float p25Sign(unsigned int k)
{
    return ((P25_SIGNS >> (SYNC_SYMBOLS - 1U - k)) & 1U) != 0U ? 1.0F : -1.0F;
}

/* How well the 24 symbols that end at a sample match the sync word, 0 to 1; raw: not divided by the level */
static float p25Correlate(const P25Modem* m, uint32_t end, float* raw)
{
    float c = 0.0F, e = 0.0F;

    for (unsigned int k = 0U; k < SYNC_SYMBOLS; k++)
    {
        const float v = p25At(m, end - SYNC_SPAN + k * SPS);

        c += p25Sign(k) * v;
        e += fabsf(v);
    }
    if (raw != NULL)
    {
        *raw = c;
    }
    return e < P25_GATE * (float)SYNC_SYMBOLS ? 0.0F : c / e;
}

static unsigned int p25Symbols(unsigned int duid)
{
    switch (duid)
    {
        case P25_DUID_HDU:
            return P25_HDR_FRAME_LENGTH_SYMBOLS;
        case P25_DUID_LDU1:
        case P25_DUID_LDU2:
            return P25_LDU_FRAME_LENGTH_SYMBOLS;
        case P25_DUID_TDU:
            return P25_TERM_FRAME_LENGTH_SYMBOLS;
        case P25_DUID_TDULC:
            return P25_TERMLC_FRAME_LENGTH_SYMBOLS;
        default:
            return 0U;
    }
}

static void p25Lock(P25Modem* m, uint32_t end)
{
    float best = -1.0e30F, sp = 0.0F, sn = 0.0F, bestSpread = 1.0e30F;
    int half = 2;
    uint32_t bestEnd = end;
    unsigned int np = 0U;

    /* the correlation is flat near its peak: the amplitude of the sync picks the best sampling point */
    for (int d = -3; d <= 3; d++)
    {
        float raw;

        (void)p25Correlate(m, end + (uint32_t)d, &raw);
        if (raw > best)
        {
            best = raw;
            bestEnd = end + (uint32_t)d;
        }
    }
    m->tracked = m->state == P25_SYNC;
    m->syncEnd = bestEnd;

    /* All symbols of the sync word are outer ones, so they should all have the same size: the filter for which they do
       fits this transmitter */
    for (int h = 0; h <= 2; h++)
    {
        float s1 = 0.0F, s2 = 0.0F, up = 0.0F, down = 0.0F, mean;

        m->half = h;
        for (unsigned int k = 0U; k < SYNC_SYMBOLS; k++)
        {
            const float v = p25At(m, bestEnd - SYNC_SPAN + k * SPS);

            if (p25Sign(k) > 0.0F)
            {
                up += v;
            }
            else
            {
                down += v;
            }
        }
        mean = (up / 13.0F + down / 11.0F) / 2.0F;              /* 13 of the 24 symbols are positive */
        for (unsigned int k = 0U; k < SYNC_SYMBOLS; k++)
        {
            const float v = p25Sign(k) * (p25At(m, bestEnd - SYNC_SPAN + k * SPS) - mean);

            s1 += v;
            s2 += v * v;
        }
        s2 = s1 > 0.0F ? (s2 * (float)SYNC_SYMBOLS / (s1 * s1) - 1.0F) : 1.0e30F;
        if (s2 < bestSpread)
        {
            bestSpread = s2;
            half = h;
        }
    }
    m->half = half;

    for (unsigned int k = 0U; k < SYNC_SYMBOLS; k++)
    {
        const float v = p25At(m, bestEnd - SYNC_SPAN + k * SPS);

        if (p25Sign(k) > 0.0F)
        {
            sp += v;
            np++;
        }
        else
        {
            sn += v;
        }
    }
    sp /= (float)np;
    sn /= (float)(SYNC_SYMBOLS - np);
    m->centre = (sp + sn) / 2.0F;
    m->threshold = 0.66F * (sp - sn) / 2.0F;
    m->state = P25_NID;
}

static void p25Slice(const P25Modem* m, uint32_t first, unsigned int symbols, uint8_t* out)
{
    float t[3] = { -m->threshold, 0.0F, m->threshold };

    memset(out, 0x00, (symbols + 3U) / 4U);
    if (symbols >= 200U)
    {
        /* a long frame tells the four levels of this transmitter better than the sync word does */
        const float a = m->threshold / 0.66F;
        float c[4] = { -a, -a / 3.0F, a / 3.0F, a };

        for (int iter = 0; iter < 4; iter++)
        {
            float sum[4] = { 0.0F, 0.0F, 0.0F, 0.0F };
            unsigned int cnt[4] = { 0U, 0U, 0U, 0U };
            const float b0 = (c[0] + c[1]) / 2.0F, b1 = (c[1] + c[2]) / 2.0F, b2 = (c[2] + c[3]) / 2.0F;

            for (unsigned int i = 0U; i < symbols; i++)
            {
                const float v = p25At(m, first + i * SPS) - m->centre;
                const unsigned int k = v > b1 ? (v > b2 ? 3U : 2U) : (v > b0 ? 1U : 0U);

                sum[k] += v;
                cnt[k]++;
            }
            for (unsigned int k = 0U; k < 4U; k++)
            {
                if (cnt[k] > 4U)
                {
                    c[k] = sum[k] / (float)cnt[k];
                }
            }
        }
        if (c[0] < c[1] && c[1] < c[2] && c[2] < c[3])
        {
            t[0] = (c[0] + c[1]) / 2.0F;
            t[1] = (c[1] + c[2]) / 2.0F;
            t[2] = (c[2] + c[3]) / 2.0F;
        }
    }
    for (unsigned int i = 0U; i < symbols; i++)
    {
        putDibit(out, i, dibitOf(p25At(m, first + i * SPS) - m->centre, t[0], t[1], t[2]));
    }
}

static void p25Lost(P25Modem* m)
{
    m->state = P25_IDLE;
    m->missed = 0U;
    m->half = 2;
    if (m->active)
    {
        m->active = false;
        m->onLost(m->ctx);
    }
}

static void p25Nid(P25Modem* m)
{
    const uint32_t first = m->syncEnd - SYNC_SPAN;
    uint8_t buf[16];
    unsigned int duid;

    p25Slice(m, first, 60U, buf);
    resetNID(m->nac);
    if (decodeNID(buf))
    {
        duid = getDUID();
    }
    else if (m->active && m->tracked)
    {
        duid = m->lastDuid == P25_DUID_LDU1 ? P25_DUID_LDU2 : P25_DUID_LDU1;    /* damaged, but the order is known */
    }
    else
    {
        m->state = P25_IDLE;
        return;
    }
    m->frameSyms = p25Symbols(duid);
    m->duid = duid;
    m->state = m->frameSyms != 0U ? P25_FRAME : P25_IDLE;
}

static void p25Frame(P25Modem* m)
{
    static uint8_t frame[P25_LDU_FRAME_LENGTH_BYTES];

    p25Slice(m, m->syncEnd - SYNC_SPAN, m->frameSyms, frame);
    m->lastFrame = m->n;
    m->lastDuid = m->duid;
    if (m->duid == P25_DUID_TDU || m->duid == P25_DUID_TDULC)
    {
        m->state = P25_IDLE;
        m->missed = 0U;
        if (m->active)
        {
            m->active = false;
            m->onFrame(m->ctx, m->duid, frame, m->frameSyms / 4U);
        }
        return;
    }
    m->active = true;
    m->onFrame(m->ctx, m->duid, frame, m->frameSyms / 4U);
    m->nextEnd = m->syncEnd + m->frameSyms * SPS;
    m->decideAt = m->nextEnd + (uint32_t)P25_WINDOW + 3U;
    m->state = P25_SYNC;
}

void p25mReset(P25Modem* m)
{
    m->state = P25_IDLE;
    m->active = false;
    m->missed = 0U;
    m->half = 2;
    memset(m->signs, 0x00, sizeof(m->signs));
    memset(m->corr, 0x00, sizeof(m->corr));
}

void p25mInit(P25Modem* m, int16_t* ring, unsigned int nac, P25mFrameFn onFrame, P25mLostFn onLost, void* ctx)
{
    memset(m, 0x00, sizeof(*m));
    memset(ring, 0x00, P25M_RING * sizeof(int16_t));
    m->ring = ring;
    m->nac = nac;
    m->onFrame = onFrame;
    m->onLost = onLost;
    m->ctx = ctx;
    p25mReset(m);
}

void p25mSamples(P25Modem* m, const int16_t* s, unsigned int count)
{
    for (unsigned int i = 0U; i < count; i++)
    {
        const uint32_t n = m->n++;
        uint32_t* sg = &m->signs[n % SPS];

        m->sum += s[i] - m->last[m->lastPos];
        m->last[m->lastPos] = s[i];
        m->lastPos = m->lastPos == SPS - 1U ? 0U : m->lastPos + 1U;
        m->ring[n & (P25M_RING - 1U)] = s[i];

        /* the signs are compared first: the correlation is only worth its time when nearly all of them are right */
        *sg = (*sg << 1) | (m->sum > 0 ? 1U : 0U);
        m->corr[n & 15U] = ones((*sg ^ P25_SIGNS) & SYNC_MASK24) <= 3U ? p25Correlate(m, n, NULL) : 0.0F;

        switch (m->state)
        {
            case P25_IDLE:
            {
                if (m->active && since(n, m->lastFrame) > 24000)
                {
                    p25Lost(m);
                    break;
                }

                /* a sync is a peak of the correlation: look back from the newest sample, so there are samples after it */
                const uint32_t e = n - 5U;
                const float ce = m->corr[e & 15U];

                if (ce >= P25_ACCEPT)
                {
                    bool peak = true;

                    for (int d = -5; d <= 5 && peak; d++)
                    {
                        peak = d == 0 || m->corr[(e + (uint32_t)d) & 15U] <= ce;
                    }
                    if (peak)
                    {
                        p25Lock(m, e);
                    }
                }
                break;
            }

            case P25_SYNC:
                if (since(n, m->decideAt) >= 0)
                {
                    float best = -2.0F;
                    uint32_t bestEnd = m->nextEnd;

                    for (int d = -P25_WINDOW; d <= P25_WINDOW; d++)
                    {
                        const float c = p25Correlate(m, m->nextEnd + (uint32_t)d, NULL);

                        if (c > best)
                        {
                            best = c;
                            bestEnd = m->nextEnd + (uint32_t)d;
                        }
                    }
                    if (best >= P25_TRACK)
                    {
                        m->missed = 0U;
                        p25Lock(m, bestEnd);
                    }
                    else if (++m->missed > 1U)
                    {
                        p25Lost(m);
                    }
                    else
                    {
                        m->state = P25_IDLE;    /* a gap or a fade: look for the next one */
                    }
                }
                break;

            case P25_NID:
                if (since(n, m->syncEnd + SPS * 36U) >= 0)
                {
                    p25Nid(m);
                }
                break;

            default:
                if (since(n, m->syncEnd - SYNC_SPAN + SPS * (m->frameSyms - 1U)) >= 0)
                {
                    p25Frame(m);
                }
                break;
        }
    }
}

#endif

/* ------------------------------------------------------------------------------------------------------------ */
/* DMR                                                                                                          */
/* ------------------------------------------------------------------------------------------------------------ */
#if HS_DMR

#define BURST_SYMBOLS   132U
#define SYNC_LAST       77U             /* the sync word is symbols 54 to 77 of the burst */
#define PERIOD          1440U           /* a burst every 60 ms */
#define DMR_WINDOW      4
#define DMR_GATE        150.0F          /* smallest level of the outer symbols */

/* The data sync words, one bit per symbol (1 = positive sample, first symbol on top); a voice sync is the complement.
   Worked out from the words below. */
static uint32_t dmrSigns[3];

/* The 48 bit sync words themselves: mobile station, direct mode time slot 1 and 2 */
static const uint64_t DMR_DATA_SYNC[3] = { 0xD5D7F77FD757ULL, 0xF7FDD5DDFD55ULL, 0xD7557F5FF7F5ULL };

enum
{
    DMR_IDLE = 0,
    DMR_BURST,                          /* waiting for the end of the burst at 'due' */
    DMR_NEXT                            /* waiting for the sync place of the next one */
};

static inline float dmrAt(const DmrModem* m, uint32_t i)
{
    return (float)m->ring[i & (DMRM_RING - 1U)];
}

static uint32_t dmrSignsAt(const DmrModem* m, uint32_t end)
{
    uint32_t v = 0U;

    for (unsigned int k = 0U; k < SYNC_SYMBOLS; k++)
    {
        v = (v << 1) | (dmrAt(m, end - SYNC_SPAN + k * SPS) > 0.0F ? 1U : 0U);
    }
    return v;
}

/* 1 = data sync, 2 = voice sync, 0 = none; *signs is the pattern it matched */
static int dmrMatch(uint32_t v, unsigned int errors, uint32_t* signs)
{
    for (unsigned int f = 0U; f < 3U; f++)
    {
        const unsigned int d = ones((v ^ dmrSigns[f]) & SYNC_MASK24);

        if (d <= errors)
        {
            *signs = dmrSigns[f];
            return 1;
        }
        if (d >= SYNC_SYMBOLS - errors)
        {
            *signs = ~dmrSigns[f] & SYNC_MASK24;
            return 2;
        }
    }
    return 0;
}

/* The correlation (0 to 1) of the sync word that ends at a sample, its size and its middle */
static float dmrCorrelate(const DmrModem* m, uint32_t end, uint32_t signs, float* raw, float* centre)
{
    float sp = 0.0F, sn = 0.0F, e = 0.0F, c;
    unsigned int np = 0U;

    for (unsigned int k = 0U; k < SYNC_SYMBOLS; k++)
    {
        const float v = dmrAt(m, end - SYNC_SPAN + k * SPS);

        if (((signs >> (SYNC_SYMBOLS - 1U - k)) & 1U) != 0U)
        {
            sp += v;
            np++;
        }
        else
        {
            sn += v;
        }
    }
    c = (sp / (float)np + sn / (float)(SYNC_SYMBOLS - np)) / 2.0F;
    *raw = (sp - c * (float)np) - (sn - c * (float)(SYNC_SYMBOLS - np));
    *centre = c;
    for (unsigned int k = 0U; k < SYNC_SYMBOLS; k++)
    {
        /* the outer symbols all have the same size: what differs from it is noise */
        e += fabsf(fabsf(dmrAt(m, end - SYNC_SPAN + k * SPS) - c) - *raw / (float)SYNC_SYMBOLS);
    }
    return *raw <= 0.0F ? 0.0F : 1.0F - e / *raw;
}

static void dmrIdle(DmrModem* m)
{
    m->state = DMR_IDLE;
    m->candKind = 0;
    m->noSync = 0U;
    if (m->active)
    {
        m->active = false;
        m->onLost(m->ctx);
    }
}

static void dmrLock(DmrModem* m, uint32_t end, int kind, float raw, float centre)
{
    m->syncEnd = end;
    m->kind = kind;
    m->centre = centre;
    m->threshold = raw / (float)SYNC_SYMBOLS * (2.0F / 3.0F);
    m->due = end + SPS * (BURST_SYMBOLS - 1U - SYNC_LAST);
    m->state = DMR_BURST;
    m->candKind = 0;
    m->noSync = 0U;
}

static void dmrBurst(DmrModem* m)
{
    uint8_t burst[33];
    const uint32_t first = m->syncEnd - SPS * SYNC_LAST;

    memset(burst, 0x00, sizeof(burst));
    for (unsigned int i = 0U; i < BURST_SYMBOLS; i++)
    {
        putDibit(burst, i, dibitOf(dmrAt(m, first + i * SPS) - m->centre, -m->threshold, 0.0F, m->threshold));
    }

    if (m->kind == 2)
    {
        m->index = 0U;
    }
    else if (m->kind == 0)
    {
        m->index = (m->index + 1U) % 6U;
    }
    if (!m->onBurst(m->ctx, m->kind, m->index, burst))
    {
        m->active = false;              /* the end of the call, or not a burst at all */
        dmrIdle(m);
        return;
    }
    m->active = true;
    m->nextEnd = m->syncEnd + PERIOD;
    m->state = DMR_NEXT;
}

static void dmrNext(DmrModem* m)
{
    int bestKind = 0;
    float bestRaw = 0.0F, bestCentre = 0.0F;
    uint32_t bestEnd = m->nextEnd;

    for (int d = -DMR_WINDOW; d <= DMR_WINDOW; d++)
    {
        const uint32_t end = m->nextEnd + (uint32_t)d;
        uint32_t signs;
        const int kind = dmrMatch(dmrSignsAt(m, end), 2U, &signs);

        if (kind != 0)
        {
            float raw, centre;

            if (dmrCorrelate(m, end, signs, &raw, &centre) >= 0.55F && raw > bestRaw)
            {
                bestRaw = raw;
                bestCentre = centre;
                bestKind = kind;
                bestEnd = end;
            }
        }
    }
    if (bestKind != 0)
    {
        dmrLock(m, bestEnd, bestKind, bestRaw, bestCentre);
        return;
    }
    if (++m->noSync > 17U)              /* three superframes without a sync: the timing is not known any more */
    {
        dmrIdle(m);
        return;
    }
    m->syncEnd = m->nextEnd;
    m->kind = 0;
    m->due = m->syncEnd + SPS * (BURST_SYMBOLS - 1U - SYNC_LAST);
    m->state = DMR_BURST;
}

void dmrmReset(DmrModem* m)
{
    m->active = false;
    m->state = DMR_IDLE;
    m->candKind = 0;
    m->noSync = 0U;
    memset(m->signs, 0x00, sizeof(m->signs));
}

void dmrmInit(DmrModem* m, int16_t* ring, DmrmBurstFn onBurst, DmrmLostFn onLost, void* ctx)
{
    /* dibit 11 is a positive sample (the lowest frequency), 01 a negative one */
    for (unsigned int f = 0U; f < 3U; f++)
    {
        dmrSigns[f] = 0U;
        for (unsigned int k = 0U; k < SYNC_SYMBOLS; k++)
        {
            dmrSigns[f] = (dmrSigns[f] << 1) | (uint32_t)((DMR_DATA_SYNC[f] >> (47U - 2U * k)) & 1U);
        }
    }
    memset(m, 0x00, sizeof(*m));
    memset(ring, 0x00, DMRM_RING * sizeof(int16_t));

    /* the receive filter is the pulse of the transmitter; scaled so that its gain is one */
    {
        float sum = 0.0F;

        for (unsigned int i = 0U; i < 45U; i++)
        {
            sum += (float)DMR_PULSE[i];
        }
        for (unsigned int i = 0U; i < 45U; i++)
        {
            m->taps[i] = (float)DMR_PULSE[44U - i] / sum;
        }
    }
    m->ring = ring;
    m->onBurst = onBurst;
    m->onLost = onLost;
    m->ctx = ctx;
    dmrmReset(m);
}

void dmrmSamples(DmrModem* m, const int16_t* s, unsigned int count)
{
    for (unsigned int i = 0U; i < count; i++)
    {
        const uint32_t n = m->n++;
        uint32_t* sg = &m->signs[n % SPS];

        float v;

        m->in[m->inPos] = (float)s[i];
        m->in[m->inPos + 45U] = (float)s[i];
        m->inPos = m->inPos == 44U ? 0U : m->inPos + 1U;
        v = hsDot(&m->in[m->inPos], m->taps, 45);
        v = v > 32000.0F ? 32000.0F : (v < -32000.0F ? -32000.0F : v);
        m->ring[n & (DMRM_RING - 1U)] = (int16_t)v;
        *sg = (*sg << 1) | (v > 0.0F ? 1U : 0U);

        if (m->state == DMR_IDLE)
        {
            uint32_t signs;
            const int kind = dmrMatch(*sg, 1U, &signs);

            if (kind != 0)
            {
                float raw, centre;

                if (dmrCorrelate(m, n, signs, &raw, &centre) >= 0.70F && raw > DMR_GATE * (float)SYNC_SYMBOLS &&
                    (m->candKind == 0 || raw > m->candRaw))
                {
                    m->candKind = kind;
                    m->candEnd = n;
                    m->candRaw = raw;
                    m->centre = centre;
                }
            }
            if (m->candKind != 0 && since(n, m->candEnd) >= 3)
            {
                dmrLock(m, m->candEnd, m->candKind, m->candRaw, m->centre);
            }
        }
        else if (m->state == DMR_BURST)
        {
            if (since(n, m->due) >= 0)
            {
                dmrBurst(m);
            }
        }
        else if (since(n, m->nextEnd + (uint32_t)DMR_WINDOW) >= 0)
        {
            dmrNext(m);
        }
    }
}

#endif

/* ------------------------------------------------------------------------------------------------------------ */
/* Transmitter                                                                                                  */
/* ------------------------------------------------------------------------------------------------------------ */

/* Deviation of one count of an OpenMT host at transmit level 50 */
#define HZ_PER_COUNT    (10.0F / 7.0F)

static void pulseTable(PulseTx* t, const int16_t* taps, unsigned int count)
{
    t->sps = SPS;
    t->span = count / SPS;
    for (unsigned int i = 0U; i < count; i++)
    {
        t->taps[i / SPS][i % SPS] = (float)taps[i] / 32768.0F;
    }
}

void pulseInit(PulseTx* t, PulseKind kind)
{
    memset(t, 0x00, sizeof(*t));
    if (kind == PULSE_P25)
    {
        t->devHz = 1260.0F * HZ_PER_COUNT;
        pulseTable(t, P25_PULSE, 40U);
#if HS_P25_TX_C4FM
        /* The standard's shaping filter on top: it lifts the high frequencies by what an average over one symbol takes
           away (the LOWPASS_FILTER of p25_func.h) */
        {
            float in[40 + 31 + 31], out[65];

            memset(in, 0x00, sizeof(in));
            for (unsigned int i = 0U; i < 40U; i++)
            {
                in[31U + i] = (float)P25_PULSE[i] / 32768.0F;
            }
            memset(t->taps, 0x00, sizeof(t->taps));
            t->span = 13U;
            for (unsigned int i = 0U; i < 65U; i++)
            {
                /* 71 samples long: three at each end, which are close to nothing, are left out */
                out[i] = 0.0F;
                for (unsigned int k = 0U; k < 32U; k++)
                {
                    out[i] += in[31U + 3U + i - k] * (float)LOWPASS_FILTER[k] / 32768.0F;
                }
                t->taps[i / SPS][i % SPS] = out[i];
            }
        }
#endif
    }
    else if (kind == PULSE_DMR)
    {
        t->devHz = 1362.0F * HZ_PER_COUNT;
        pulseTable(t, DMR_PULSE, 45U);
    }
#if HS_YSF || HS_NXDN
    else
    {
        /* OpenMT's own filter: root raised cosine, 0.2 */
        static float taps[FSK4_MAX_TAPS];
        const unsigned int sps = kind == PULSE_YSF ? 5U : 10U;

        fsk4MakePulse(taps, sps, FSK4_MAX_SPAN);
        t->sps = sps;
        t->span = 2U * FSK4_MAX_SPAN + 1U;
        t->devHz = (kind == PULSE_YSF ? 1890.0F : 735.0F) * HZ_PER_COUNT;
        for (unsigned int i = 0U; i < 2U * FSK4_MAX_SPAN * sps + 1U; i++)
        {
            t->taps[i / sps][i % sps] = taps[i];
        }
    }
#endif
}

void pulseSymbol(PulseTx* t, int symbol, float* outHz)
{
    memmove(&t->hist[1], &t->hist[0], (t->span - 1U) * sizeof(float));
    t->hist[0] = (float)symbol * (t->devHz / 3.0F);
    for (unsigned int j = 0U; j < t->sps; j++)
    {
        float y = 0.0F;

        for (unsigned int k = 0U; k < t->span; k++)
        {
            y += t->hist[k] * t->taps[k][j];
        }
        outHz[j] = y;
    }
}

#endif
