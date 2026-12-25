/*
 * Packets of the DMR (Homebrew), NXDN and P25 networks.  Only bytes: no sockets, no state.
 */
#ifndef DV_NET_H
#define DV_NET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void hsSha256(const uint8_t* data, size_t len, uint8_t out[32]);

/* DMR, Homebrew protocol.  id: the hotspot's DMR id. */
typedef struct
{
    const char*  callsign;
    uint32_t     rxHz, txHz;
    unsigned int colorCode;
} HbStation;

size_t hbLogin(uint32_t id, uint8_t* out);                                              /* 8 */
size_t hbKey(uint32_t id, const uint8_t salt[4], const char* password, uint8_t* out);   /* 40 */
size_t hbConfig(uint32_t id, const HbStation* s, uint8_t* out);                         /* 302 */
size_t hbPing(uint32_t id, uint8_t* out);                                               /* 11 */
size_t hbClose(uint32_t id, uint8_t* out);                                              /* 9 */

#define HB_DATA         0x20U           /* kind: burst with a data sync, + data type */
#define HB_VOICE_SYNC   0x10U           /* voice burst A */

/* A burst.  kind: HB_DATA + data type, HB_VOICE_SYNC, or 1 to 5 for the voice bursts B to F */
size_t hbBurst(uint32_t id, uint8_t seq, uint32_t src, uint32_t dst, bool group, unsigned int slot, unsigned int kind,
               uint32_t stream, const uint8_t burst[33], uint8_t* out);                 /* 55 */

typedef struct
{
    uint32_t       src, dst, stream;
    bool           group;
    unsigned int   slot, kind;
    const uint8_t* burst;
} HbBurst;

bool hbParseBurst(const uint8_t* p, size_t len, HbBurst* b);

/* NXDN: the call the frames from the radio belong to, for the packet header */
typedef struct
{
    uint16_t src;
    bool     group;
} NxCall;

size_t nxPoll(const char* callsign, uint16_t tg, bool unlink, uint8_t* out);            /* 17 */
size_t nxData(NxCall* c, uint16_t tg, const uint8_t data[33], uint8_t* out);            /* 43 */

#ifdef __cplusplus
}
#endif

#endif
