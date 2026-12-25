/*
 * YSF, NXDN, P25 and DMR (simplex): receivers, transmitter and network links of the hotspot.
 *
 * Three tasks use it:
 *   receive task   dvRx(), dvRxReset(): samples from the radio in; decodes, and queues packets for the network
 *   loop           dvReceive(), dvLoop(), dvConfigure(), dvLink(), dvStatus(): the networks; queues frames for the radio
 *   radio task     dvTxReady(), dvTxStart(), dvTxSamples(): turns the queued frames into baseband; never waits
 * The first two take the lock of the port; the queues to the others need none.
 */
#ifndef DV_MODES_H
#define DV_MODES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "hotspot_config.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum
{
    DV_YSF = 0,
    DV_NXDN,
    DV_P25,
    DV_DMR,
    DV_COUNT
} DvMode;

typedef struct
{
    bool     on;                    /* the mode is received and transmitted */
    bool     link;                  /* the link is wanted */
    char     host[64];
    uint16_t port;
} DvModeCfg;

/* Where the calls of a DMR radio go to, and come from */
typedef enum
{
    DMR_TO_DMR = 0,
    DMR_TO_YSF,
    DMR_TO_NXDN
} DmrRoute;

typedef struct
{
    char      callsign[10];
    DvModeCfg mode[DV_COUNT];
    uint8_t   nxdnRan;
    uint16_t  nxdnTg;
    uint16_t  p25Nac;
    uint16_t  p25Tg;                /* 0 = the talk group of the radio */
    uint32_t  dmrId;
    uint8_t   dmrCc;
    char      dmrPass[32];
    uint8_t   dmrRoute;             /* DmrRoute */
    uint32_t  dmrTg;                /* routed: talk group of the radio, until it has sent a call */
    uint32_t  dmrYsfId;             /* routed: the DMR id shown for calls from YSF */
    uint16_t  nxdnId;               /* routed: the NXDN id calls go out with */
    uint32_t  rxHz, txHz;
} DvConfig;

typedef struct
{
    uint32_t (*ms)(void);
    uint32_t (*random)(void);
    void (*lock)(void);
    void (*unlock)(void);
    void* (*alloc)(size_t bytes);                               /* large buffers; NULL when there is no memory */
    void (*log)(const char* text);
    void (*heard)(DvMode m, const char* who, bool fromNet);     /* who NULL: the call is over (calls from the radio only) */
    bool (*claim)(DvMode m, bool rf);                           /* false: another mode has the hotspot now */
    bool (*resolve)(DvMode m, const char* host);                /* loop only */
    void (*send)(DvMode m, const uint8_t* data, size_t len);    /* loop only */
} DvPort;

bool dvModeBuilt(DvMode m);
const char* dvModeName(DvMode m);

/* Takes the memory of the modes that are on.  Call it before the other tasks run. */
void dvBegin(const DvPort* port, const DvConfig* cfg);

/* receive task */
void dvRx(const int16_t* samples, unsigned int count);
void dvRxReset(void);
bool dvRxActive(void);                  /* a call is being received (any task) */

/* loop */
void dvLoop(void);
void dvReceive(DvMode m, const uint8_t* data, size_t len);
void dvConfigure(const DvConfig* cfg);  /* new settings: only the links they concern are made again */
void dvLink(DvMode m, bool on);
bool dvLinked(DvMode m);
uint32_t dvTalkGroup(void);     /* the talk group a routed DMR radio called last, 0 = none since the start */
bool dvNetOn(DvMode m);                 /* its network is used: the mode is on, or DMR calls are routed there */
bool dvCanLink(DvMode m);               /* the settings it needs are there */
void dvStatus(DvMode m, char* out, size_t size);
bool dvEcho(bool on);                   /* echo test: calls from the radio come back to it; false: no memory */
bool dvEchoOn(void);
void dvEchoStatus(char* out, size_t size);

/* radio task */
bool dvTxReady(void);                   /* enough is queued to start a transmission */
DvMode dvTxStart(void);
bool dvTxSamples(float* hz, unsigned int count);    /* false: the transmission is over */
void dvTxDrop(void);                    /* throw away what is queued */

#ifdef __cplusplus
}
#endif

#endif
