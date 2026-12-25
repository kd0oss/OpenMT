/*
 * Receivers for P25 and DMR (simplex), and the 4FSK transmitter for YSF, NXDN, P25 and DMR.
 *
 * The receivers are C ports of the ones in OpenMT Radio (p25_mode.cpp, dmr_mode.cpp), in single precision because the
 * ESP32-S3 has no double precision hardware, and with a cheaper search for the sync word.  YSF and NXDN are received
 * by OpenMT's own engine (dsp_tools.c).
 *
 * Samples: 24 kHz, a negative sample is a frequency above the channel (the OpenMT SAMPLE scale and sign).
 */
#ifndef DV_MODEM_H
#define DV_MODEM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- P25 ---- */
#define P25M_RING       8192U           /* an LDU is 4320 samples; int16 */

typedef void (*P25mFrameFn)(void* ctx, unsigned int duid, uint8_t* frame, unsigned int length);
typedef void (*P25mLostFn)(void* ctx);

typedef struct
{
    P25mFrameFn  onFrame;
    P25mLostFn   onLost;
    void*        ctx;
    int16_t*     ring;                  /* the samples */
    uint32_t     n;                     /* number of the next sample */
    int32_t      sum;
    int16_t      last[5];
    unsigned int lastPos;
    uint32_t     signs[5];              /* the signs of the last 24 symbols, for each of the 5 sample phases */
    float        corr[16];
    int          state;
    bool         tracked;
    bool         active;                /* a call is being received */
    uint32_t     syncEnd, nextEnd, decideAt, lastFrame;
    unsigned int duid, lastDuid, frameSyms, missed;
    float        centre, threshold;
    unsigned int nac;
    int          half;                  /* the receive filter is the average of 2 * half + 1 samples */
} P25Modem;

void p25mInit(P25Modem* m, int16_t* ring, unsigned int nac, P25mFrameFn onFrame, P25mLostFn onLost, void* ctx);
void p25mReset(P25Modem* m);
void p25mSamples(P25Modem* m, const int16_t* s, unsigned int count);

/* ---- DMR ---- */
#define DMRM_RING       2048U

/* kind: 1 = burst with a data sync, 2 = voice burst with a sync (A), 0 = voice burst without one (index 1 to 5 = B to F) */
typedef bool (*DmrmBurstFn)(void* ctx, int kind, unsigned int index, uint8_t* burst33);
typedef void (*DmrmLostFn)(void* ctx);

typedef struct
{
    DmrmBurstFn  onBurst;               /* false: not a burst of a call, search again */
    DmrmLostFn   onLost;
    void*        ctx;
    int16_t*     ring;                  /* the samples after the matched filter */
    float        taps[45];
    float        in[90];                /* the last samples, stored twice so that a window is in one piece */
    unsigned int inPos;
    uint32_t     n;
    uint32_t     signs[5];
    int          state;
    bool         active;
    int          candKind;              /* a sync that was seen, and is waited on to be the best one */
    uint32_t     candEnd;
    float        candRaw;
    uint32_t     syncEnd, due, nextEnd;
    int          kind;
    unsigned int index;
    unsigned int noSync;                /* bursts since the last sync */
    float        centre, threshold;
} DmrModem;

void dmrmInit(DmrModem* m, int16_t* ring, DmrmBurstFn onBurst, DmrmLostFn onLost, void* ctx);
void dmrmReset(DmrModem* m);
void dmrmSamples(DmrModem* m, const int16_t* s, unsigned int count);

/* ---- transmitter ---- */
typedef enum
{
    PULSE_YSF = 0,
    PULSE_NXDN,
    PULSE_P25,
    PULSE_DMR
} PulseKind;

typedef struct
{
    float        taps[13][10];          /* one row per symbol of the pulse, one column per sample of a symbol */
    float        hist[13];
    float        devHz;                 /* deviation of the outer symbols */
    unsigned int span, sps;
} PulseTx;

void pulseInit(PulseTx* t, PulseKind kind);

/* One symbol (+3, +1, -1, -3, or 0 for none): sps samples, in Hz from the channel centre */
void pulseSymbol(PulseTx* t, int symbol, float* outHz);

/* The symbol of two bits: 01 = +3, 00 = +1, 10 = -1, 11 = -3 */
static inline int pulseDibit(unsigned int dibit)
{
    static const int8_t sym[4] = { 1, 3, -1, -3 };

    return sym[dibit & 3U];
}

#ifdef __cplusplus
}
#endif

#endif
