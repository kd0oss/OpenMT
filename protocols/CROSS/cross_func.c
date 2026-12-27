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

#include "cross_func.h"

#include <string.h>

#include "../DMR/dmr_fec.h"
#include "../NXDN/nxdn_func.h"
#include "../YSF/ysf_func.h"

/* the voice of the DMR silence burst */
const uint8_t CROSS_SILENCE[CROSS_VOICE] = { 0xF8U, 0x01U, 0xA9U, 0x9FU, 0x8CU, 0xE0U, 0x80U };

/*
 * crossFromDmr()
 *
 * Takes the three voice blocks out of a DMR burst.  A block that is damaged
 * beyond repair is replaced with silence.
 *
 * Parameters:
 *   burst - The 33 byte burst.
 *   v     - Receives the three voice blocks.
 *
 * Returns: nothing.
 */
void crossFromDmr(const uint8_t* burst, uint8_t (*v)[CROSS_VOICE])
{
    for (unsigned int n = 0U; n < 3U; n++)
    {
        unsigned int a = 0U, b = 0U, a12 = 0U, b12 = 0U;

        for (unsigned int i = 0U; i < 24U; i++)
        {
            a = (a << 1) | (DMR_FEC_READ(burst, dmrFecPos(n, DMR_FEC_A[i])) ? 1U : 0U);
        }
        for (unsigned int i = 0U; i < 23U; i++)
        {
            b = (b << 1) | (DMR_FEC_READ(burst, dmrFecPos(n, DMR_FEC_B[i])) ? 1U : 0U);
        }
        if (golay24128_errors24128(a, &a12) > 3U)
        {
            memcpy(v[n], CROSS_SILENCE, CROSS_VOICE);
            continue;
        }
        (void)golay24128_errors23127(b ^ (AMBE_PRNG_TABLE[a12] >> 1), &b12);
        memset(v[n], 0x00, CROSS_VOICE);
        for (unsigned int i = 0U; i < 12U; i++)
        {
            DMR_FEC_WRITE(v[n], i, ((a12 >> (11U - i)) & 1U) != 0U);
            DMR_FEC_WRITE(v[n], 12U + i, ((b12 >> (11U - i)) & 1U) != 0U);
        }
        for (unsigned int i = 0U; i < 25U; i++)
        {
            DMR_FEC_WRITE(v[n], 24U + i, DMR_FEC_READ(burst, dmrFecPos(n, DMR_FEC_C[i])));
        }
    }
}

/*
 * crossToDmr()
 *
 * Puts three voice blocks into a DMR burst, with their error correction.  The
 * middle of the burst (sync or embedded signalling) is left to the caller.
 *
 * Parameters:
 *   v     - The three voice blocks.
 *   burst - The 33 byte burst, changed in place.
 *
 * Returns: nothing.
 */
void crossToDmr(const uint8_t (*v)[CROSS_VOICE], uint8_t* burst)
{
    for (unsigned int n = 0U; n < 3U; n++)
    {
        const unsigned int a12 = ((unsigned int)v[n][0] << 4) | (v[n][1] >> 4);
        const unsigned int b12 = ((v[n][1] & 0x0FU) << 8) | v[n][2];
        const unsigned int a = golay24128_encode24128(a12);
        const unsigned int b = (golay24128_encode23127(b12) >> 1) ^ (AMBE_PRNG_TABLE[a12] >> 1);

        for (unsigned int i = 0U; i < 24U; i++)
        {
            DMR_FEC_WRITE(burst, dmrFecPos(n, DMR_FEC_A[i]), ((a >> (23U - i)) & 1U) != 0U);
        }
        for (unsigned int i = 0U; i < 23U; i++)
        {
            DMR_FEC_WRITE(burst, dmrFecPos(n, DMR_FEC_B[i]), ((b >> (22U - i)) & 1U) != 0U);
        }
        for (unsigned int i = 0U; i < 25U; i++)
        {
            DMR_FEC_WRITE(burst, dmrFecPos(n, DMR_FEC_C[i]), DMR_FEC_READ(v[n], 24U + i));
        }
    }
}

/*
 * crossYsfPacket()
 *
 * Makes a packet for a YSF reflector.
 *
 * Parameters:
 *   kind    - CROSS_START, CROSS_TALK or CROSS_OVER.
 *   gateway - Callsign of this station, 10 characters.
 *   source  - Callsign of the caller, 10 characters.
 *   count   - Number of packets of this call that were made before.
 *   v       - The five voice blocks, only used for CROSS_TALK.
 *   out     - Receives the 155 bytes.
 *
 * Returns: nothing.
 */
void crossYsfPacket(CrossKind kind, const char* gateway, const char* source, unsigned int count,
                    const uint8_t (*v)[CROSS_VOICE], uint8_t* out)
{
    const uint8_t type    = kind == CROSS_START ? YSF_FI_HEADER : (kind == CROSS_OVER ? YSF_FI_TERMINATOR : YSF_FI_COMMUNICATIONS);
    const unsigned int fn = kind == CROSS_TALK ? (count + 6U) % 7U : 0U;       /* the header was number 0 */
    uint8_t* frame = out + 35;
    YsfFich fich;

    memset(out, 0x00, 155U);
    memcpy(out, "YSFD", 4);
    memcpy(out + 4, gateway, 10);                       /* gateway, source, destination */
    memcpy(out + 14, source, 10);
    memcpy(out + 24, "ALL       ", 10);
    out[34] = (uint8_t)(((count & 0x7FU) << 1) | (kind == CROSS_OVER ? 1U : 0U));

    ysfAddSync(frame);
    ysfFichInit(&fich);
    ysfFichSetFI(&fich, type);
    fich.b[0] |= 0x20U;                                 /* callsign information as in the calls of a radio */
    ysfFichSetCM(&fich, YSF_CM_GROUP1);
    ysfFichSetFN(&fich, (uint8_t)fn);
    ysfFichSetFT(&fich, 6U);
    ysfFichSetDT(&fich, YSF_DT_VD_MODE2);
    ysfFichEncode(&fich, frame);

    if (kind == CROSS_TALK)
    {
        uint8_t text[10];

        memset(text, fn == 0U ? '*' : ' ', sizeof(text));       /* 0 = to all */
        if (fn >= 1U && fn <= 3U)
        {
            memcpy(text, fn == 1U ? source : gateway, sizeof(text));    /* source, downlink, uplink */
        }
        ysfPayloadWriteVDMode2(frame, text, v);
    }
    else
    {
        uint8_t who[20], way[20];

        memset(who, '*', 10);                                   /* destination, source */
        memcpy(who + 10, source, 10);
        memcpy(way, gateway, 10);                                  /* downlink, uplink */
        memcpy(way + 10, gateway, 10);
        ysfPayloadWriteHeader(frame, who, way);
    }
}

/*
 * crossYsfParse()
 *
 * Reads a packet of a YSF reflector.
 *
 * Parameters:
 *   p - The 155 byte packet.
 *   v - Receives the five voice blocks when the result is CROSS_TALK.
 *
 * Returns: What the packet is.
 */
CrossKind crossYsfParse(const uint8_t* p, uint8_t (*v)[CROSS_VOICE])
{
    YsfFich fich;

    if ((p[34] & 0x01U) != 0U)
    {
        return CROSS_OVER;
    }
    ysfFichInit(&fich);
    if (!ysfFichDecode(&fich, p + 35))
    {
        return CROSS_BAD;
    }
    switch (ysfFichGetFI(&fich))
    {
        case YSF_FI_HEADER:
            return ysfFichGetDT(&fich) == YSF_DT_VOICE_FR_MODE ? CROSS_WIDE :
                   (ysfFichGetDT(&fich) == YSF_DT_VD_MODE2 ? CROSS_START : CROSS_BAD);
        case YSF_FI_TERMINATOR:
            return CROSS_OVER;
        case YSF_FI_COMMUNICATIONS:
            if (ysfFichGetDT(&fich) == YSF_DT_VOICE_FR_MODE)
            {
                return CROSS_WIDE;
            }
            if (ysfFichGetDT(&fich) != YSF_DT_VD_MODE2)
            {
                return CROSS_BAD;
            }
            ysfPayloadReadVDMode2(p + 35, v);
            return CROSS_TALK;
        default:
            return CROSS_BAD;
    }
}

/*
 * nxdnCallMessage()
 *
 * Makes the layer 3 message of a group call.
 *
 * Parameters:
 *   l3   - Receives the message.
 *   type - VCALL or TX_REL.
 *   src  - NXDN id of the caller.
 *   dst  - Talk group.
 *
 * Returns: nothing.
 */
static void nxdnCallMessage(uint8_t l3[22], uint8_t type, uint16_t src, uint16_t dst)
{
    memset(l3, 0x00, 22);
    l3[0] = type;
    l3[2] = 0x20U;                                      /* group call */
    l3[3] = (uint8_t)(src >> 8);
    l3[4] = (uint8_t)src;
    l3[5] = (uint8_t)(dst >> 8);
    l3[6] = (uint8_t)dst;
}

/*
 * crossNxdnHeader()
 *
 * Makes the network frame that starts or ends an NXDN call.
 *
 * Parameters:
 *   end - true for the end of the call.
 *   ran - Radio access number.
 *   src - NXDN id of the caller.
 *   dst - Talk group.
 *   out - Receives the 33 bytes.
 *
 * Returns: nothing.
 */
void crossNxdnHeader(bool end, uint8_t ran, uint16_t src, uint16_t dst, uint8_t* out)
{
    static const uint8_t idle[3] = { 0x10U, 0x00U, 0x00U };
    uint8_t l3[22], sacch[5], raw[12];

    memset(out, 0x00, 33);
    memset(sacch, 0x00, sizeof(sacch));
    nxdnCallMessage(l3, end ? NXDN_MESSAGE_TYPE_TX_REL : NXDN_MESSAGE_TYPE_VCALL, src, dst);
    out[0] = nxdnLichMake(NXDN_LICH_RFCT_RDCH, NXDN_LICH_USC_SACCH_NS, NXDN_LICH_STEAL_FACCH, NXDN_LICH_DIRECTION_INBOUND);
    nxdnSacchSetRAN(sacch, ran);
    nxdnSacchSetStructure(sacch, NXDN_SR_SINGLE);
    nxdnSacchSetData(sacch, idle);
    nxdnSacchGetRaw(sacch, out + 1);
    nxdnFacch1GetRaw(l3, raw);
    memcpy(out + 5, raw, 12);
    memcpy(out + 19, raw, 12);
}

/*
 * crossNxdnVoice()
 *
 * Makes a network frame with voice.  Four of them in a row repeat the call
 * message, a quarter in each.
 *
 * Parameters:
 *   part - Place in the group of four, 0 to 3.
 *   ran  - Radio access number.
 *   src  - NXDN id of the caller.
 *   dst  - Talk group.
 *   v    - The four voice blocks.
 *   out  - Receives the 33 bytes.
 *
 * Returns: nothing.
 */
void crossNxdnVoice(unsigned int part, uint8_t ran, uint16_t src, uint16_t dst, const uint8_t (*v)[CROSS_VOICE],
                    uint8_t* out)
{
    uint8_t l3[22], sacch[5], data[3];

    memset(out, 0x00, 33);
    memset(sacch, 0x00, sizeof(sacch));
    memset(data, 0x00, sizeof(data));
    nxdnCallMessage(l3, NXDN_MESSAGE_TYPE_VCALL, src, dst);
    for (unsigned int i = 0U; i < 18U; i++)
    {
        DMR_FEC_WRITE(data, i, DMR_FEC_READ(l3, part * 18U + i));
    }
    out[0] = nxdnLichMake(NXDN_LICH_RFCT_RDCH, NXDN_LICH_USC_SACCH_SS, NXDN_LICH_STEAL_NONE, NXDN_LICH_DIRECTION_INBOUND);
    nxdnSacchSetRAN(sacch, ran);
    nxdnSacchSetStructure(sacch, (uint8_t)(3U - part));
    nxdnSacchSetData(sacch, data);
    nxdnSacchGetRaw(sacch, out + 1);
    for (unsigned int n = 0U; n < 4U; n++)
    {
        for (unsigned int i = 0U; i < 49U; i++)
        {
            DMR_FEC_WRITE(out + 5 + (n / 2U) * 14U, (n % 2U) * 49U + i, DMR_FEC_READ(v[n], i));
        }
    }
}

/*
 * crossNxdnParse()
 *
 * Reads the network frame of an NXDN packet.
 *
 * Parameters:
 *   d - The 33 byte frame.
 *   v - Receives the four voice blocks when the result is CROSS_TALK.
 *
 * Returns: What the frame is.
 */
CrossKind crossNxdnParse(const uint8_t* d, uint8_t (*v)[CROSS_VOICE])
{
    const uint8_t usc = NXDN_LICH_FCT(d[0]), option = NXDN_LICH_OPTION(d[0]);

    if (usc == NXDN_LICH_USC_SACCH_NS)
    {
        const uint8_t type = d[5] & 0x3FU;

        return type == NXDN_MESSAGE_TYPE_VCALL ? CROSS_START : (type == NXDN_MESSAGE_TYPE_TX_REL ? CROSS_OVER : CROSS_BAD);
    }
    if (usc != NXDN_LICH_USC_SACCH_SS || option == NXDN_LICH_STEAL_FACCH)
    {
        return CROSS_BAD;
    }
    for (unsigned int n = 0U; n < 4U; n++)
    {
        /* half of the voice can have made room for a message */
        if ((n < 2U && option == NXDN_LICH_STEAL_FACCH1_1) || (n >= 2U && option == NXDN_LICH_STEAL_FACCH1_2))
        {
            memcpy(v[n], CROSS_SILENCE, CROSS_VOICE);
            continue;
        }
        memset(v[n], 0x00, CROSS_VOICE);
        for (unsigned int i = 0U; i < 49U; i++)
        {
            DMR_FEC_WRITE(v[n], i, DMR_FEC_READ(d + 5 + (n / 2U) * 14U, (n % 2U) * 49U + i));
        }
    }
    return CROSS_TALK;
}
