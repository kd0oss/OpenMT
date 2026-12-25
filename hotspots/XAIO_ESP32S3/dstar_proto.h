/*
 * D-STAR link protocols of the reflectors, and the G2 packets of callsign routing.
 *
 *   DExtra   XRF and XLX reflectors   UDP 30001
 *   D-Plus   REF reflectors           UDP 20001
 *   DCS      DCS and XLX reflectors   UDP 30051
 *   G2       gateway to gateway       UDP 40000   (the DExtra voice packets)
 *
 * Only packets are built and taken apart here: no sockets, no state.
 */
#ifndef DSTAR_PROTO_H
#define DSTAR_PROTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DSL_MAX_PACKET   520U       /* the DCS link request */
#define DSL_HDR_BYTES    41U        /* flags 3, RPT2 8, RPT1 8, UR 8, MY 8, suffix 4, CRC 2 */

typedef enum
{
    DSL_DEXTRA = 0,
    DSL_DPLUS = 1,
    DSL_DCS = 2,
    DSL_G2 = 3
} DslProto;

typedef enum
{
    DSL_UNKNOWN = 0,
    DSL_ACK,                /* linked */
    DSL_NAK,                /* refused */
    DSL_LOGIN,              /* D-Plus: the reflector answers the first request, the login is due */
    DSL_UNLINKED,           /* the reflector ended the link, or confirms our unlink */
    DSL_POLL,               /* keep-alive */
    DSL_HEADER,             /* start of a call: sid, hdr */
    DSL_VOICE               /* voice: sid, seq, last, frame; with hasHdr also hdr (DCS sends it with every frame) */
} DslType;

typedef struct
{
    DslType  type;
    uint16_t sid;
    uint8_t  seq;                   /* 0..20 */
    bool     last;
    bool     hasHdr;
    uint8_t  hdr[DSL_HDR_BYTES];
    uint8_t  frame[12];
} DslPacket;

/* The usual UDP port of a protocol */
uint16_t dslPort(DslProto p);

/* call: 8 characters, the callsign padded with blanks (position 8 is not used); mod: the module of this hotspot;
   ref: 8 characters, the reflector name padded; refMod: its module.  Each returns the length, out holds DSL_MAX_PACKET. */
size_t dslConnect(DslProto p, const uint8_t call[8], char mod, const uint8_t ref[8], char refMod, uint8_t* out);
size_t dslLogin(const uint8_t call[8], uint8_t* out);
size_t dslUnlink(DslProto p, const uint8_t call[8], char mod, const uint8_t ref[8], uint8_t* out);
size_t dslPoll(DslProto p, const uint8_t call[8], char mod, const uint8_t ref[8], char refMod, uint8_t* out);

/* Start of a call; 0 for DCS, which has no such packet */
size_t dslHeader(DslProto p, const uint8_t hdr[DSL_HDR_BYTES], uint16_t sid, uint8_t* out);

/* One voice frame.  hdr and count (frames sent in this call) are used by DCS only. */
size_t dslVoice(DslProto p, const uint8_t hdr[DSL_HDR_BYTES], const uint8_t frame[12], uint8_t seq, bool last,
                uint16_t sid, uint32_t count, uint8_t* out);

/* len is the true length of the packet, buf holds at least its first 100 bytes */
DslType dslParse(DslProto p, const uint8_t* buf, size_t len, DslPacket* out);

/* The request to the D-Plus trust server (56 bytes) */
size_t dslAuthRequest(const uint8_t call[8], uint8_t* out);

/* Its answer: a list of the gateways and reflectors with their addresses, of which one is wanted */
typedef struct
{
    char         want[9];           /* "REF001" */
    size_t       pos, len;          /* in the packet */
    uint8_t      rec[26];
    size_t       recLen;
    unsigned int records;           /* entries read */
    bool         bad;               /* not an answer of the trust server */
    bool         found;
    char         ip[17];
} DslAuthReader;

void dslAuthStart(DslAuthReader* a, const char* want);
void dslAuthFeed(DslAuthReader* a, const uint8_t* data, size_t len);

#ifdef __cplusplus
}
#endif

#endif
