/*
 * p25_rx.h
 *
 * P25 receiver for modems that deliver samples (24000 a second, 5 for each symbol): finds the frame sync, reads
 * the NID and slices the frame.  It is the receiver of OpenMT Radio (clients/openmt_radio/core/p25_mode.cpp) in C.
 *
 *   - The sync is found by its correlation divided by the level, so the strength of the signal does not matter.
 *   - The next sync is looked for in a window around its place, so a few lost samples or a symbol clock that is
 *     slightly off do not end the call; when it is not there, the search starts again at once.
 *   - The levels come from the sync of every frame and are refined from the symbols of that frame.
 *   - The sampling point is followed through the frame (OpenMT Radio does not do this): an LDU lasts 180 ms, so a
 *     modem clock that is 0.1 % off moves it by almost a whole symbol from one sync to the next.
 *
 * Included by p25_host.c only.
 */
#ifndef P25_RX_H
#define P25_RX_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "p25_func.h"

#define P25RX_SPS          5U           /* samples for each symbol */
#define P25RX_SYNC_SYMBOLS 24U
#define P25RX_RING         8192U        /* samples kept; a power of 2, more than one LDU */
#define P25RX_CORRS        512U         /* correlations kept; a power of 2 */
#define P25RX_WINDOW       30           /* samples either side of the place where the next sync should be */
#define P25RX_ACCEPT       0.80f        /* correlation needed to take a sync that was not expected */
#define P25RX_TRACK        0.55f        /* and one that was */
#define P25RX_GATE         80.0f        /* mean level below which there is no signal */
#define P25RX_QUIET        2400U        /* samples without a signal that end a call (100 ms) */
#define P25RX_LOST         24000U       /* samples without a frame that end a call (1 s) */
#define P25RX_NID_ERRS     11U          /* wrong bits allowed in the NID of an expected frame; two NIDs differ in 23 */
#define P25RX_BLOCK        36U          /* symbols that share one sampling point */
#define P25RX_BLOCKS       (P25_LDU_FRAME_LENGTH_SYMBOLS / P25RX_BLOCK)
#define P25RX_SHIFTS       133          /* sampling points tried: -33 to +33 samples in steps of a half */
#define P25RX_NO_ANCHOR    1000
#define P25RX_SYNC_SPAN    (P25RX_SPS * (P25RX_SYNC_SYMBOLS - 1U))

typedef enum
{
    P25RX_IDLE,         /* looking for a sync anywhere */
    P25RX_SYNC,         /* waiting for the sync of the next frame */
    P25RX_NID,          /* waiting for the end of the NID */
    P25RX_FRAME         /* waiting for the end of the frame */
} P25RxState;

typedef struct
{
    /* called with each frame (duid is a data unit id) and, with frame NULL, when a call was lost */
    void       (*frame)(uint8_t duid, uint8_t* frame, uint8_t length);
    float      ring[P25RX_RING];        /* mean of the last five samples, by sample number */
    float      corr[P25RX_CORRS];
    int16_t    last[P25RX_SPS];
    int32_t    sum;
    uint64_t   pos;                     /* number of the next sample */
    P25RxState state;
    bool       active;                  /* frames of a call have been received and its end has not */
    bool       tracked;                 /* the sync came where the frame before said */
    uint64_t   syncEnd;                 /* sample of the last symbol of the sync of this frame */
    uint64_t   scan;                    /* P25RX_IDLE: next sample to look at for a sync */
    uint64_t   nextEnd;                 /* where the next one should be */
    uint64_t   lastFrame;               /* sample at which the last frame ended */
    uint8_t    duid;
    unsigned   symbols;                 /* length of this frame */
    float      centre;
    float      outer;                   /* level of the outer symbols above the centre */
    float      level;                   /* running mean of the signal level */
    unsigned   quiet;                   /* samples in a row without a signal */
    bool       pending;                 /* a frame is complete and waits for the sync behind it */
    int        shift[P25RX_BLOCKS];     /* half samples the sampling point has moved, for each block of the frame */
    unsigned   syncs;                   /* for the debug report: syncs found, */
    unsigned   frames;                  /* frames followed by an expected sync, */
    int        moved;                   /* the samples these syncs were early (-) or late (+), added up, */
    int        movedMost;               /* the largest of them, */
    float      noise;                   /* and the scatter of the symbols around their levels, added up */
    unsigned   noiseFrames;
} P25Rx;

/*
 * p25RxInit()
 *
 * Starts the receiver.
 *
 * Parameters:
 *   rx    - The receiver.
 *   frame - Function that gets the frames; see P25Rx.
 *
 * Returns: nothing.
 */
static void p25RxInit(P25Rx* rx, void (*frame)(uint8_t duid, uint8_t* frame, uint8_t length))
{
    memset(rx, 0x00, sizeof(*rx));
    rx->frame = frame;
}

/* The filtered sample with a number */
static float p25RxAt(const P25Rx* rx, uint64_t n)
{
    return rx->ring[n & (P25RX_RING - 1U)];
}

/* Sign of a symbol of the frame sync: all of them are outer symbols, dibit 01 (+3) is the lowest level */
static int p25RxSign(unsigned symbol)
{
    unsigned bit = 2U * symbol;

    return ((P25_SYNC_BYTES[bit >> 3] >> (7U - (bit & 7U))) & 1U) != 0U ? 1 : -1;
}

/*
 * p25RxCorrelate()
 *
 * Compares the 24 symbols that end at a sample with the frame sync.
 *
 * Parameters:
 *   rx    - The receiver.
 *   end   - Number of the sample of the last symbol.
 *   level - Receives the mean level of the symbols.
 *
 * Returns: the sum of the symbols, each with the sign it has in the sync.
 */
static float p25RxCorrelate(const P25Rx* rx, uint64_t end, float* level)
{
    float c = 0.0f;
    float e = 0.0f;

    for (unsigned k = 0U; k < P25RX_SYNC_SYMBOLS; k++)
    {
        float v = p25RxAt(rx, end - P25RX_SYNC_SPAN + P25RX_SPS * k);

        c += p25RxSign(k) > 0 ? v : -v;
        e += fabsf(v);
    }

    *level = e / (float)P25RX_SYNC_SYMBOLS;
    return c;
}

/* A symbol of the frame, less the centre, taken a number of half samples later than the sync says */
static float p25RxSymbol(const P25Rx* rx, unsigned symbol, int half)
{
    int64_t  offset = (int64_t)(P25RX_SPS * symbol) + (half >= 0 ? half / 2 : -((1 - half) / 2));
    uint64_t at     = rx->syncEnd - P25RX_SYNC_SPAN + (uint64_t)offset;

    if ((half & 1) != 0)
        return (p25RxAt(rx, at) + p25RxAt(rx, at + 1U)) / 2.0f - rx->centre;
    return p25RxAt(rx, at) - rx->centre;
}

/* The same with the sampling point found by p25RxTrack() */
static float p25RxTracked(const P25Rx* rx, unsigned symbol, bool tracked)
{
    if (!tracked)
        return p25RxSymbol(rx, symbol, 0);
    return p25RxSymbol(rx, symbol, rx->shift[symbol / P25RX_BLOCK]);
}

/*
 * p25RxTrack()
 *
 * Follows the sampling point through the frame.  In each block of symbols every point near is tried and rated by the
 * distance of the symbols from their nearest level; the best way through the blocks is taken, on which the point moves
 * as little as possible.  A few samples that were lost on the way are one step on it, a clock that is off many small ones.
 *
 * Parameters:
 *   rx     - The receiver; shift is written.
 *   anchor - Where the next sync showed the point to be at the end of the frame, in half samples, or
 *            P25RX_NO_ANCHOR.  Moving by a whole symbol looks like not moving at all, only this tells them apart.
 *
 * Returns: nothing.
 */
static void p25RxTrack(P25Rx* rx, int anchor)
{
    static uint8_t from[P25RX_BLOCKS][P25RX_SHIFTS];
    float          cost[P25RX_SHIFTS];
    const int      mid    = P25RX_SHIFTS / 2;
    const unsigned blocks = rx->symbols / P25RX_BLOCK;
    const float    inner  = rx->outer / 3.0f;
    const float    unit   = 1.0f / (inner * inner + 1.0f);
    int            low    = mid - 6;
    int            high   = mid + 6;

    if (anchor != P25RX_NO_ANCHOR)              /* lost samples and a clock move it one way, up to where it ended */
    {
        low  = mid - 1 + (anchor < 0 ? anchor : 0);
        high = mid + 1 + (anchor > 0 ? anchor : 0);
    }
    low  = low < 0 ? 0 : low;
    high = high >= P25RX_SHIFTS ? P25RX_SHIFTS - 1 : high;

    for (int k = low; k <= high; k++)
        cost[k] = 2.0f * (float)abs(k - mid);       /* the sync has just been measured */

    for (unsigned b = 0U; b < blocks; b++)
    {
        float next[P25RX_SHIFTS];

        for (int k = low; k <= high; k++)
        {
            float best = 1.0e30f;
            float fit  = 0.0f;

            for (int j = low; j <= high; j++)
            {
                float step = 2.0f * (float)abs(k - j);
                float c    = cost[j] + (step > 10.0f ? 10.0f : step);

                if (c < best)
                {
                    best       = c;
                    from[b][k] = (uint8_t)j;
                }
            }
            for (unsigned i = b * P25RX_BLOCK; i < (b + 1U) * P25RX_BLOCK; i++)
            {
                float v = fabsf(p25RxSymbol(rx, i, k - mid));

                v    = v > 2.0f * inner ? v - rx->outer : v - inner;
                fit += v * v;
            }
            next[k] = best + fit * unit;
        }
        memcpy(cost, next, sizeof(cost));
    }

    int   at   = mid;
    float best = 1.0e30f;

    for (int k = low; k <= high; k++)
    {
        float c = cost[k];

        if (anchor != P25RX_NO_ANCHOR)
            c += 4.0f * (float)abs(k - mid - anchor);
        if (c < best)
        {
            best = c;
            at   = k;
        }
    }
    for (unsigned b = blocks; b-- > 0U;)
    {
        rx->shift[b] = at - mid;
        at           = from[b][at];
    }
}

/*
 * p25RxSlice()
 *
 * Turns symbols of the frame into bits.
 *
 * Parameters:
 *   rx      - The receiver.
 *   symbols - Number of symbols, from the first of the frame.
 *   out     - Receives the bits, two for each symbol.
 *   adapt   - true to refine the four levels from the symbols themselves, with the sampling points of p25RxTrack().
 *
 * Returns: nothing.
 */
static void p25RxSlice(P25Rx* rx, unsigned symbols, uint8_t* out, bool adapt)
{
    float c[4]    = {-rx->outer, -rx->outer / 3.0f, rx->outer / 3.0f, rx->outer};
    float t[3]    = {-0.66f * rx->outer, 0.0f, 0.66f * rx->outer};
    float scatter = 0.0f;

    for (unsigned pass = 0U; adapt && pass < 10U; pass++)
    {
        float    sum[4]   = {0.0f, 0.0f, 0.0f, 0.0f};
        unsigned count[4] = {0U, 0U, 0U, 0U};

        scatter = 0.0f;
        for (unsigned i = 0U; i < symbols; i++)
        {
            float    v = p25RxTracked(rx, i, adapt);
            unsigned k = 0U;

            while (k < 3U && v > (c[k] + c[k + 1U]) / 2.0f)
                k++;
            sum[k]  += v;
            scatter += (v - c[k]) * (v - c[k]);
            count[k]++;
        }
        for (unsigned k = 0U; k < 4U; k++)
        {
            if (count[k] > 4U)
                c[k] = sum[k] / (float)count[k];
        }
    }
    if (adapt)
    {
        rx->noise += sqrtf(scatter / (float)symbols) / (rx->outer / 3.0f + 1.0f);
        rx->noiseFrames++;
    }
    if (adapt && c[0] < c[1] && c[1] < c[2] && c[2] < c[3])
    {
        for (unsigned k = 0U; k < 3U; k++)
            t[k] = (c[k] + c[k + 1U]) / 2.0f;
    }

    memset(out, 0x00, (symbols + 3U) / 4U);
    for (unsigned i = 0U; i < symbols; i++)
    {
        float   v     = p25RxTracked(rx, i, adapt);
        uint8_t dibit = v > t[2] ? 3U : (v > t[1] ? 2U : (v > t[0] ? 0U : 1U));

        out[i >> 2] |= (uint8_t)(dibit << (6U - 2U * (i & 3U)));
    }
}

/* The sampling point near a sync at which its symbols are largest */
static uint64_t p25RxRefine(const P25Rx* rx, uint64_t end)
{
    float    best    = -1.0e30f;
    uint64_t bestEnd = end;

    for (int d = -3; d <= 3; d++)
    {
        float level;
        float c = p25RxCorrelate(rx, end + (uint64_t)(int64_t)d, &level);

        if (c > best)
        {
            best    = c;
            bestEnd = end + (uint64_t)(int64_t)d;
        }
    }

    return bestEnd;
}

/*
 * p25RxLock()
 *
 * Takes a sync and measures the levels.
 *
 * Parameters:
 *   rx  - The receiver.
 *   end - Number of the sample of the last symbol of the sync, from p25RxRefine().
 *
 * Returns: nothing.
 */
static void p25RxLock(P25Rx* rx, uint64_t end)
{
    float    high  = 0.0f;
    float    low   = 0.0f;
    unsigned highs = 0U;

    for (unsigned k = 0U; k < P25RX_SYNC_SYMBOLS; k++)
    {
        float v = p25RxAt(rx, end - P25RX_SYNC_SPAN + P25RX_SPS * k);

        if (p25RxSign(k) > 0)
        {
            high += v;
            highs++;
        }
        else
            low += v;
    }
    high /= (float)highs;
    low  /= (float)(P25RX_SYNC_SYMBOLS - highs);

    rx->tracked = rx->state == P25RX_SYNC;
    rx->syncEnd = end;
    rx->centre  = (high + low) / 2.0f;
    rx->outer   = (high - low) / 2.0f;
    rx->state   = P25RX_NID;
    rx->syncs++;
}

/* The call has gone without a terminator */
static void p25RxDrop(P25Rx* rx)
{
    bool was = rx->active;

    rx->active = false;
    rx->state  = P25RX_IDLE;
    if (was)
        rx->frame(P25_DUID_TERM, NULL, 0U);
}

/*
 * p25NearestNid()
 *
 * Finds the voice frame or terminator whose NID is nearest to the one received, for a frame that is known to be one.
 *
 * Parameters:
 *   frame - The frame, at least 15 bytes.
 *   duid  - Receives the data unit id.
 *
 * Returns: true if no more than P25RX_NID_ERRS bits are wrong.
 */
static bool p25NearestNid(const uint8_t* frame, uint8_t* duid)
{
    static const uint8_t duids[] = {P25_DUID_LDU1, P25_DUID_LDU2, P25_DUID_TDU, P25_DUID_TDULC};
    unsigned             best    = P25RX_NID_ERRS + 1U;

    for (unsigned k = 0U; k < sizeof(duids); k++)
    {
        uint8_t  want[16];
        unsigned errs = 0U;

        memcpy(want, frame, 15U);
        encodeNID(want, duids[k]);
        for (unsigned i = 0U; i < 15U; i++)
            errs += (unsigned)__builtin_popcount((unsigned)(want[i] ^ frame[i]));
        if (errs < best)
        {
            best  = errs;
            *duid = duids[k];
        }
    }

    return best <= P25RX_NID_ERRS;
}

/*
 * p25RxReadNid()
 *
 * Reads the NID behind the sync to find out what the frame is.  A sync that came where one was due in a call is
 * trusted: the NID that is nearest is taken.  Behind any other sync it must be nearly right, or it was noise.
 *
 * Parameters:
 *   rx - The receiver.
 *
 * Returns: nothing.
 */
static void p25RxReadNid(P25Rx* rx)
{
    uint8_t buf[16];

    p25RxSlice(rx, 60U, buf, false);
    if (decodeNID(buf))
        rx->duid = getDUID();
    else if (!rx->active || !rx->tracked || !p25NearestNid(buf, &rx->duid))
    {
        rx->state = P25RX_IDLE;
        return;
    }

    switch (rx->duid)
    {
        case P25_DUID_HDU:
            rx->symbols = P25_HDR_FRAME_LENGTH_SYMBOLS;
            break;
        case P25_DUID_TDU:
            rx->symbols = P25_TERM_FRAME_LENGTH_SYMBOLS;
            break;
        case P25_DUID_TDULC:
            rx->symbols = P25_TERMLC_FRAME_LENGTH_SYMBOLS;
            break;
        case P25_DUID_TSDU:
            rx->symbols = P25_TSDU_FRAME_LENGTH_SYMBOLS;
            break;
        case P25_DUID_PDU:
            rx->symbols = P25_PDU_HDR_FRAME_LENGTH_SYMBOLS;
            break;
        default:
            rx->symbols = P25_LDU_FRAME_LENGTH_SYMBOLS;
            break;
    }
    rx->state = P25RX_FRAME;
}

/*
 * p25RxTakeFrame()
 *
 * Slices the complete frame and hands it on, with a clean NID.
 *
 * Parameters:
 *   rx     - The receiver.
 *   anchor - See p25RxTrack().
 *
 * Returns: nothing.
 */
static void p25RxTakeFrame(P25Rx* rx, int anchor)
{
    uint8_t frame[P25_LDU_FRAME_LENGTH_BYTES];
    bool    follow = rx->symbols >= 200U;       /* the short ones hold too few symbols, and need it less */

    if (follow)
        p25RxTrack(rx, anchor);
    p25RxSlice(rx, rx->symbols, frame, follow);
    encodeNID(frame, rx->duid);

    rx->pending   = false;
    rx->lastFrame = rx->pos;
    rx->frame(rx->duid, frame, (uint8_t)(rx->symbols / 4U));
}

/*
 * p25RxFrameEnd()
 *
 * The last symbol of the frame is in.  A frame that another one follows waits for the sync of that one, which tells
 * how far the sampling point has moved; the others are passed on at once.
 *
 * Parameters:
 *   rx - The receiver.
 *
 * Returns: nothing.
 */
static void p25RxFrameEnd(P25Rx* rx)
{
    if (rx->duid == P25_DUID_HDU || rx->duid == P25_DUID_LDU1 || rx->duid == P25_DUID_LDU2)
    {
        rx->active  = true;
        rx->pending = true;
        rx->nextEnd = rx->syncEnd + P25RX_SPS * rx->symbols;
        rx->state   = P25RX_SYNC;
        return;
    }

    if (rx->duid == P25_DUID_TDU || rx->duid == P25_DUID_TDULC)
        rx->active = false;
    rx->state = P25RX_IDLE;
    p25RxTakeFrame(rx, P25RX_NO_ANCHOR);
}

/*
 * p25RxSample()
 *
 * Takes one sample from the modem.
 *
 * Parameters:
 *   rx     - The receiver.
 *   sample - The sample.
 *
 * Returns: nothing.
 */
static void p25RxSample(P25Rx* rx, int16_t sample)
{
    const uint64_t n = rx->pos++;
    float          level;
    float          c;

    /* the mean of one symbol: what the P25 standard asks of a receiver for C4FM */
    rx->sum += sample - rx->last[n % P25RX_SPS];
    rx->last[n % P25RX_SPS] = sample;
    rx->ring[n & (P25RX_RING - 1U)] = (float)rx->sum / (float)P25RX_SPS;

    rx->level = rx->level * 0.99f + fabsf((float)sample) * 0.01f;
    rx->quiet = rx->level < P25RX_GATE ? rx->quiet + 1U : 0U;

    c = 0.0f;
    if (n >= P25RX_SYNC_SPAN + P25RX_SPS)
    {
        c = p25RxCorrelate(rx, n, &level);
        c = level < P25RX_GATE ? 0.0f : c / (level * (float)P25RX_SYNC_SYMBOLS);
    }
    rx->corr[n & (P25RX_CORRS - 1U)] = c;

    switch (rx->state)
    {
        case P25RX_IDLE:
        {
            if (rx->active && (n > rx->lastFrame + P25RX_LOST || rx->quiet >= P25RX_QUIET))
            {
                p25RxDrop(rx);
                break;
            }
            if (n < P25RX_SYNC_SPAN + 16U)
                break;

            /* a sync is a peak of the correlation: samples are looked at when there are 5 behind them.  After noise
             * was taken for a sync, the samples that went by meanwhile are looked at too, so the real sync that
             * came just behind it is not lost. */
            if (rx->scan + P25RX_CORRS / 2U < n)
                rx->scan = n - P25RX_CORRS / 2U;
            for (; rx->scan + 5U <= n && rx->state == P25RX_IDLE; rx->scan++)
            {
                float ce   = rx->corr[rx->scan & (P25RX_CORRS - 1U)];
                bool  peak = ce >= P25RX_ACCEPT;

                for (int d = -5; d <= 5 && peak; d++)
                {
                    if (rx->corr[(rx->scan + (uint64_t)(int64_t)d) & (P25RX_CORRS - 1U)] > ce)
                        peak = false;
                }
                if (peak)
                    p25RxLock(rx, p25RxRefine(rx, rx->scan));
            }
            break;
        }

        case P25RX_SYNC:
        {
            if (n < rx->nextEnd + (uint64_t)P25RX_WINDOW + 3U)
                break;

            float    best    = 0.0f;
            uint64_t bestEnd = rx->nextEnd;

            for (int d = -P25RX_WINDOW; d <= P25RX_WINDOW; d++)
            {
                uint64_t e = rx->nextEnd + (uint64_t)(int64_t)d;

                if (rx->corr[e & (P25RX_CORRS - 1U)] > best)
                {
                    best    = rx->corr[e & (P25RX_CORRS - 1U)];
                    bestEnd = e;
                }
            }
            if (best >= P25RX_TRACK)
            {
                bestEnd = p25RxRefine(rx, bestEnd);

                int moved = (int)(int64_t)(bestEnd - rx->nextEnd);

                rx->frames++;
                rx->moved += moved;
                if (abs(moved) > abs(rx->movedMost))
                    rx->movedMost = moved;
                p25RxTakeFrame(rx, 2 * moved);
                p25RxLock(rx, bestEnd);
            }
            else
            {
                p25RxTakeFrame(rx, P25RX_NO_ANCHOR);
                rx->state = P25RX_IDLE;
                rx->scan  = rx->nextEnd - (uint64_t)P25RX_WINDOW;
            }
            break;
        }

        case P25RX_NID:
            if (n >= rx->syncEnd + P25RX_SPS * 36U)
                p25RxReadNid(rx);
            break;

        case P25RX_FRAME:
            if (n >= rx->syncEnd - P25RX_SYNC_SPAN + P25RX_SPS * (rx->symbols - 1U) + 4U)
                p25RxFrameEnd(rx);
            break;
    }
}

#endif
