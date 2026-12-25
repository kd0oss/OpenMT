/* dstar_modem.h -- D-STAR GMSK 4800 bit/s modem on 24 kHz samples, for the ESP32-S3 M17/D-STAR hotspot.
 *
 * C port of the receive and transmit logic of OpenMT Radio's DstarMode (clients/openmt_radio/core/dstar_mode.cpp),
 * which in turn follows protocols/DSTAR/dstar_host.c, so the bit and frame layout, the sync patterns, the GMSK pulse
 * and the header coding are the ones of the OpenMT host.  The header coding itself (dstar_codec.c) and the AMBE frame
 * FEC (dstar_fec.h, fec_tools.c) are used unchanged.
 *
 * What changed from the C++ class:
 *   - no threads, vocoder or modem link: the caller feeds samples in and takes samples out;
 *   - the per sample arithmetic is float (the ESP32-S3 has a single precision FPU only) and the bit clock position
 *     is kept in 1/256 sample units, so a long call cannot lose precision;
 *   - frames are handed over as the 12 bytes seen on the air (9 bytes AMBE after FEC correction, 3 bytes slow data
 *     as sent), which is what a D-STAR network link carries.
 *
 * Samples are in "counts" with the scale of the OpenMT SAMPLE protocol: one count is 1.923 Hz of FM deviation
 * (494 counts = 950 Hz), so the +-1.2 kHz of D-STAR is about +-624 counts.
 */
#ifndef DSTAR_MODEM_H
#define DSTAR_MODEM_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DSTAR_RING          8192U       /* samples kept by the receiver (power of two) */
#define DSTAR_SYNC_SPAN     160U        /* 32 bits of 5 samples: the sync looked for */
#define DSTAR_FRAME_BYTES   12U         /* 9 bytes of voice, 3 of slow data */
#define DSTAR_TXQ           32U         /* frames that can wait for the transmitter (640 ms) */

typedef struct
{
    char    rpt2[9];                    /* callsign padded with spaces, 8 characters + NUL */
    char    rpt1[9];
    char    ur[9];
    char    my[9];
    char    suffix[5];
    uint8_t flags[3];
} DstarHeader;

typedef enum
{
    DSTAR_END_NORMAL = 0,               /* the end pattern was seen */
    DSTAR_END_LOST                      /* the signal was lost or the frame sync stopped */
} DstarEnd;

typedef struct DstarModem DstarModem;

typedef struct
{
    void (*onHeader)(void* ctx, const DstarHeader* header);
    /* index counts from 0 in the call; 'frame' has 12 bytes: AMBE (FEC regenerated) and the slow data as received */
    void (*onFrame)(void* ctx, unsigned int index, const uint8_t* frame);
    void (*onEnd)(void* ctx, DstarEnd how);
} DstarCallbacks;

typedef enum
{
    DSTAR_RX_SEARCH = 0,
    DSTAR_RX_HEADER,
    DSTAR_RX_DATA
} DstarRxState;

typedef enum
{
    DSTAR_TX_IDLE = 0,
    DSTAR_TX_BITSYNC,
    DSTAR_TX_HEADER,
    DSTAR_TX_VOICE,
    DSTAR_TX_END,
    DSTAR_TX_FLUSH
} DstarTxState;

struct DstarModem
{
    DstarCallbacks cb;
    void*          ctx;

    /* receive */
    DstarRxState state;
    int16_t      ring[DSTAR_RING];
    uint64_t     n;                     /* samples received */
    float        dc;
    float        level;
    float        lockLevel;
    int64_t      posQ;                  /* sample number of the centre of the next bit, in 1/256 samples */
    int          prevBit;
    unsigned int bitCount;
    uint8_t      hdr[83];
    uint8_t      frame[12];
    uint64_t     eotReg;
    unsigned int frameIndex;
    unsigned int syncMisses;
    unsigned int lockErr;
    bool         inv;
    uint64_t     quietFrom;
    bool         rxActive;
    unsigned int badHeaders;
    float        syncHist[DSTAR_SYNC_SPAN * 2U];    /* three sample sums, each stored twice so a window is contiguous */
    unsigned int syncHistPos;
    float        lockOffset;            /* the offset (counts) measured on the last sync, 0 = none yet */
    float        lockCorr;              /* how well the sync matched that the header was started at */
    uint64_t     lockAt;                /* its sample number */
    unsigned int syncHits;              /* frame syncs that looked right (diagnostics) */
    unsigned int goodHeaders;
    unsigned long rxErrs;
    unsigned long rxBits;

    /* transmit */
    DstarTxState txState;
    int          txHist[3];             /* the last three symbols (+1 / -1) of the modulator */
    float        txLevel;               /* symbol amplitude in the output (1.0 = nominal) */
    unsigned int txSyncLeft;            /* bit sync bytes still to send */
    unsigned int txWaitBytes;           /* extra bit sync bytes sent while waiting for the first voice frame */
    uint8_t      txStream[2U + 83U];    /* frame sync + coded header */
    unsigned int txPos;                 /* next byte of the current block */
    unsigned int txLen;                 /* length of the current block */
    uint8_t      txBlock[DSTAR_FRAME_BYTES];
    uint8_t      txQ[DSTAR_TXQ][DSTAR_FRAME_BYTES];
    unsigned int txQHead, txQTail;
    bool         txEndRequested;
    unsigned int txFrames;              /* frames sent in this call */
    unsigned int txBitLeft;             /* bits of the current byte still to send */
    uint8_t      txByte;
    unsigned int txP;                   /* sample 0..4 within the current bit, 5 = take the next bit */
    unsigned int txEndLeft;             /* end pattern repeats still to send */
    unsigned int txFlushLeft;           /* symbols of pulse tail still to send */
};

void dstarModemInit(DstarModem* m, const DstarCallbacks* cb, void* ctx);

/* receive: one sample at 24 kHz, in counts.  Call dstarRxReset() while transmitting. */
void dstarRxSample(DstarModem* m, int16_t s);
void dstarRxReset(DstarModem* m);

/* Fill a header structure from calls (space padded); flags are zero */
void dstarHeaderSet(DstarHeader* h, const char* rpt2, const char* rpt1, const char* ur, const char* my, const char* suffix);

/* transmit: begin a call (bit sync of syncMs milliseconds, then the header), queue frames, request the end,
 * and pull samples until dstarTxBusy() is false.  The samples are floats with the steady state about 1.0
 * (+-1.0 is the nominal deviation); the caller scales to Hz. */
bool dstarTxBegin(DstarModem* m, const DstarHeader* h, unsigned int syncMs);
bool dstarTxPushFrame(DstarModem* m, const uint8_t* frame12);       /* false when the queue is full */
void dstarTxEnd(DstarModem* m);                                      /* send the end pattern after the queued frames */
bool dstarTxBusy(const DstarModem* m);
unsigned int dstarTxQueued(const DstarModem* m);
int  dstarTxSamples(DstarModem* m, float* out, int count);          /* count samples; zeros when idle */

/* mean steady state gain of the 3 symbol GMSK pulse (so the caller can set the deviation per unit) */
#define DSTAR_TX_MEAN_GAIN  0.945819f

#ifdef __cplusplus
}
#endif

#endif
