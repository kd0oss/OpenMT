/*
 * DMR to and from YSF and NXDN, see cross.h.
 */
#include "cross.h"

#if HS_CROSS_YSF || HS_CROSS_NXDN

#include <string.h>

#include "fec_tools.h"
#include "dmr_fec.h"
#if HS_CROSS_YSF
#include "ysf_func.h"
#endif
#if HS_CROSS_NXDN
#include "nxdn_func.h"
#endif

/* the voice of the DMR silence burst */
const uint8_t CROSS_SILENCE[CROSS_VOICE] = { 0xF8U, 0x01U, 0xA9U, 0x9FU, 0x8CU, 0xE0U, 0x80U };

void crossFromDmr(const uint8_t burst[33], uint8_t v[3][CROSS_VOICE])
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

void crossToDmr(const uint8_t v[3][CROSS_VOICE], uint8_t burst[33])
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

#if HS_CROSS_YSF

void crossYsfPacket(unsigned int kind, const char* call, unsigned int count, const uint8_t v[5][CROSS_VOICE], uint8_t out[155])
{
    static const uint8_t type[3] = { YSF_FI_HEADER, YSF_FI_COMMUNICATIONS, YSF_FI_TERMINATOR };
    const unsigned int fn = kind == CROSS_YSF_VOICE ? (count + 6U) % 7U : 0U;       /* the header was number 0 */
    uint8_t* frame = out + 35;
    YsfFich fich;

    memset(out, 0x00, 155U);
    memcpy(out, "YSFD", 4);
    memcpy(out + 4, call, 10);                          /* gateway, source, destination */
    memcpy(out + 14, call, 10);
    memcpy(out + 24, "ALL       ", 10);
    out[34] = (uint8_t)(((count & 0x7FU) << 1) | (kind == CROSS_YSF_END ? 1U : 0U));

    ysfAddSync(frame);
    ysfFichInit(&fich);
    ysfFichSetFI(&fich, type[kind]);
    fich.b[0] |= 0x20U;                                 /* callsign information as in the calls of a radio */
    ysfFichSetCM(&fich, YSF_CM_GROUP1);
    ysfFichSetFN(&fich, (uint8_t)fn);
    ysfFichSetFT(&fich, 6U);
    ysfFichSetDT(&fich, YSF_DT_VD_MODE2);
    ysfFichEncode(&fich, frame);

    if (kind == CROSS_YSF_VOICE)
    {
        uint8_t text[10];

        memset(text, fn == 0U ? '*' : ' ', sizeof(text));       /* 0 = to all */
        if (fn >= 1U && fn <= 3U)
        {
            memcpy(text, call, sizeof(text));                   /* source, downlink, uplink */
        }
        ysfPayloadWriteVDMode2(frame, text, v);
    }
    else
    {
        uint8_t who[20], way[20];

        memset(who, '*', 10);                                   /* destination, source */
        memcpy(who + 10, call, 10);
        memcpy(way, call, 10);                                  /* downlink, uplink */
        memcpy(way + 10, call, 10);
        ysfPayloadWriteHeader(frame, who, way);
    }
}

CrossYsf crossYsfParse(const uint8_t p[155], uint8_t v[5][CROSS_VOICE])
{
    YsfFich fich;

    if ((p[34] & 0x01U) != 0U)
    {
        return CROSS_YSF_OVER;
    }
    ysfFichInit(&fich);
    if (!ysfFichDecode(&fich, p + 35))
    {
        return CROSS_YSF_BAD;
    }
    switch (ysfFichGetFI(&fich))
    {
        case YSF_FI_HEADER:
            return ysfFichGetDT(&fich) == YSF_DT_VOICE_FR_MODE ? CROSS_YSF_WIDE :
                   (ysfFichGetDT(&fich) == YSF_DT_VD_MODE2 ? CROSS_YSF_START : CROSS_YSF_BAD);
        case YSF_FI_TERMINATOR:
            return CROSS_YSF_OVER;
        case YSF_FI_COMMUNICATIONS:
            if (ysfFichGetDT(&fich) == YSF_DT_VOICE_FR_MODE)
            {
                return CROSS_YSF_WIDE;
            }
            if (ysfFichGetDT(&fich) != YSF_DT_VD_MODE2)
            {
                return CROSS_YSF_BAD;
            }
            ysfPayloadReadVDMode2(p + 35, v);
            return CROSS_YSF_TALK;
        default:
            return CROSS_YSF_BAD;
    }
}

#endif

#if HS_CROSS_NXDN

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

void crossNxdnHeader(bool end, uint8_t ran, uint16_t src, uint16_t dst, uint8_t out[33])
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

void crossNxdnVoice(unsigned int part, uint8_t ran, uint16_t src, uint16_t dst, const uint8_t v[4][CROSS_VOICE], uint8_t out[33])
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

CrossNxdn crossNxdnParse(const uint8_t d[33], uint8_t v[4][CROSS_VOICE])
{
    const uint8_t usc = NXDN_LICH_FCT(d[0]), option = NXDN_LICH_OPTION(d[0]);

    if (usc == NXDN_LICH_USC_SACCH_NS)
    {
        const uint8_t type = d[5] & 0x3FU;

        return type == NXDN_MESSAGE_TYPE_VCALL ? CROSS_NXDN_START : (type == NXDN_MESSAGE_TYPE_TX_REL ? CROSS_NXDN_OVER : CROSS_NXDN_OTHER);
    }
    if (usc != NXDN_LICH_USC_SACCH_SS || option == NXDN_LICH_STEAL_FACCH)
    {
        return CROSS_NXDN_OTHER;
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
    return CROSS_NXDN_TALK;
}

#endif

#endif
