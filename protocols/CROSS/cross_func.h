/***************************************************************************
 *   Copyright (C) 2026 by Rick KD0OSS                                     *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 3 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 *   This program is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU General Public License for more details.                          *
 *                                                                         *
 *   You should have received a copy of the GNU General Public License     *
 *   along with this program; if not, see <http://www.gnu.org/licenses/>   *
 *                                                                         *
 ***************************************************************************/

/*
 * DMR to and from YSF (V/D mode 2, "DN") and NXDN.
 *
 * The three carry the same voice, 49 bits every 20 ms, in different wrapping.
 * The bits are moved over as they are: nothing is decoded to sound, so no
 * AMBE hardware is needed.  A DMR burst holds 3 voice blocks (60 ms), an NXDN
 * frame 4 (80 ms) and a YSF frame 5 (100 ms).
 */

#ifndef CROSS_FUNC_H
#define CROSS_FUNC_H

#include <stdbool.h>
#include <stdint.h>

#define CROSS_VOICE         7U      /* bytes of a voice block: 49 bits, left aligned */
#define CROSS_DMR_BLOCKS    3U
#define CROSS_NXDN_BLOCKS   4U
#define CROSS_YSF_BLOCKS    5U

#define CROSS_YSF_PACKET    155U    /* YSFD packet of a YSF reflector */
#define CROSS_NXDN_FRAME    33U     /* the frame in an NXDND packet */

typedef enum
{
    CROSS_BAD,                      /* damaged, or not part of a voice call */
    CROSS_START,
    CROSS_TALK,                     /* the voice blocks are filled */
    CROSS_WIDE,                     /* YSF full rate voice (VW): cannot be moved over */
    CROSS_OVER
} CrossKind;

extern const uint8_t CROSS_SILENCE[CROSS_VOICE];

void crossFromDmr(const uint8_t* burst, uint8_t (*v)[CROSS_VOICE]);
void crossToDmr(const uint8_t (*v)[CROSS_VOICE], uint8_t* burst);

void crossYsfPacket(CrossKind kind, const char* gateway, const char* source, unsigned int count,
                    const uint8_t (*v)[CROSS_VOICE], uint8_t* out);
CrossKind crossYsfParse(const uint8_t* packet, uint8_t (*v)[CROSS_VOICE]);

void crossNxdnHeader(bool end, uint8_t ran, uint16_t src, uint16_t dst, uint8_t* out);
void crossNxdnVoice(unsigned int part, uint8_t ran, uint16_t src, uint16_t dst, const uint8_t (*v)[CROSS_VOICE],
                    uint8_t* out);
CrossKind crossNxdnParse(const uint8_t* frame, uint8_t (*v)[CROSS_VOICE]);

#endif
