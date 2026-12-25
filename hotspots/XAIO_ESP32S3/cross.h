/*
 * DMR to and from YSF (V/D mode 2, "DN") and NXDN: the three carry the same voice, 49 bits every 20 ms, in different
 * wrapping.  The voice is moved over as it is; nothing is decoded to sound.
 * A DMR burst holds 3 of them (60 ms), an NXDN frame 4 (80 ms), a YSF frame 5 (100 ms).
 */
#ifndef CROSS_H
#define CROSS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "hotspot_config.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CROSS_VOICE     7U              /* bytes of 49 bits, left aligned */

extern const uint8_t CROSS_SILENCE[CROSS_VOICE];

/* The three voice blocks of a DMR burst.  A block that is damaged beyond repair is replaced with silence. */
void crossFromDmr(const uint8_t burst[33], uint8_t v[3][CROSS_VOICE]);

/* The burst with the three blocks; what is in its middle (sync, link control) is left to the caller */
void crossToDmr(const uint8_t v[3][CROSS_VOICE], uint8_t burst[33]);

#if HS_CROSS_YSF
#define CROSS_YSF_HEADER    0U
#define CROSS_YSF_VOICE     1U
#define CROSS_YSF_END       2U

/* A reflector packet (155 bytes).  count: packets of this call so far; call: 10 characters; v: only for voice */
void crossYsfPacket(unsigned int kind, const char* call, unsigned int count, const uint8_t v[5][CROSS_VOICE], uint8_t out[155]);

typedef enum
{
    CROSS_YSF_BAD = 0,                  /* damaged or not a call */
    CROSS_YSF_START,
    CROSS_YSF_TALK,                     /* v is filled */
    CROSS_YSF_WIDE,                     /* voice of the other kind (VW): cannot be moved over */
    CROSS_YSF_OVER
} CrossYsf;

CrossYsf crossYsfParse(const uint8_t p[155], uint8_t v[5][CROSS_VOICE]);
#endif

#if HS_CROSS_NXDN
/* The 33 bytes of an NXDN network packet: start or end of a call, and voice.  part: 0 to 3, frame of the superframe */
void crossNxdnHeader(bool end, uint8_t ran, uint16_t src, uint16_t dst, uint8_t out[33]);
void crossNxdnVoice(unsigned int part, uint8_t ran, uint16_t src, uint16_t dst, const uint8_t v[4][CROSS_VOICE], uint8_t out[33]);

typedef enum
{
    CROSS_NXDN_OTHER = 0,
    CROSS_NXDN_START,
    CROSS_NXDN_TALK,
    CROSS_NXDN_OVER
} CrossNxdn;

CrossNxdn crossNxdnParse(const uint8_t d[33], uint8_t v[4][CROSS_VOICE]);
#endif

#ifdef __cplusplus
}
#endif

#endif
