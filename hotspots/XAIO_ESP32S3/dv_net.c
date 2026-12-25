/*
 * Packets of the DMR (Homebrew), NXDN and P25 networks.  See dv_net.h.
 */
#include "hotspot_config.h"
#include "dv_net.h"

#if HS_DV

#include <stdio.h>
#include <string.h>

static void put24(uint8_t* p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 16);
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)v;
}

static void put32(uint8_t* p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    put24(p + 1, v);
}

#if HS_DMR

/* ---- SHA-256 (FIPS 180-4), for the password of a DMR network ---- */

static uint32_t ror(uint32_t v, unsigned int n)
{
    return (v >> n) | (v << (32U - n));
}

static void shaBlock(uint32_t h[8], const uint8_t* p)
{
    static const uint32_t K[64] = {
        0x428A2F98U, 0x71374491U, 0xB5C0FBCFU, 0xE9B5DBA5U, 0x3956C25BU, 0x59F111F1U, 0x923F82A4U, 0xAB1C5ED5U,
        0xD807AA98U, 0x12835B01U, 0x243185BEU, 0x550C7DC3U, 0x72BE5D74U, 0x80DEB1FEU, 0x9BDC06A7U, 0xC19BF174U,
        0xE49B69C1U, 0xEFBE4786U, 0x0FC19DC6U, 0x240CA1CCU, 0x2DE92C6FU, 0x4A7484AAU, 0x5CB0A9DCU, 0x76F988DAU,
        0x983E5152U, 0xA831C66DU, 0xB00327C8U, 0xBF597FC7U, 0xC6E00BF3U, 0xD5A79147U, 0x06CA6351U, 0x14292967U,
        0x27B70A85U, 0x2E1B2138U, 0x4D2C6DFCU, 0x53380D13U, 0x650A7354U, 0x766A0ABBU, 0x81C2C92EU, 0x92722C85U,
        0xA2BFE8A1U, 0xA81A664BU, 0xC24B8B70U, 0xC76C51A3U, 0xD192E819U, 0xD6990624U, 0xF40E3585U, 0x106AA070U,
        0x19A4C116U, 0x1E376C08U, 0x2748774CU, 0x34B0BCB5U, 0x391C0CB3U, 0x4ED8AA4AU, 0x5B9CCA4FU, 0x682E6FF3U,
        0x748F82EEU, 0x78A5636FU, 0x84C87814U, 0x8CC70208U, 0x90BEFFFAU, 0xA4506CEBU, 0xBEF9A3F7U, 0xC67178F2U };
    uint32_t w[64], s[8];

    for (unsigned int i = 0U; i < 16U; i++)
    {
        w[i] = ((uint32_t)p[4U * i] << 24) | ((uint32_t)p[4U * i + 1U] << 16) | ((uint32_t)p[4U * i + 2U] << 8) | p[4U * i + 3U];
    }
    for (unsigned int i = 16U; i < 64U; i++)
    {
        w[i] = w[i - 16U] + (ror(w[i - 15U], 7) ^ ror(w[i - 15U], 18) ^ (w[i - 15U] >> 3)) + w[i - 7U] +
               (ror(w[i - 2U], 17) ^ ror(w[i - 2U], 19) ^ (w[i - 2U] >> 10));
    }
    memcpy(s, h, sizeof(s));
    for (unsigned int i = 0U; i < 64U; i++)
    {
        const uint32_t t1 = s[7] + (ror(s[4], 6) ^ ror(s[4], 11) ^ ror(s[4], 25)) + ((s[4] & s[5]) ^ (~s[4] & s[6])) + K[i] + w[i];
        const uint32_t t2 = (ror(s[0], 2) ^ ror(s[0], 13) ^ ror(s[0], 22)) + ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));

        memmove(&s[1], &s[0], 7U * sizeof(uint32_t));
        s[4] += t1;
        s[0] = t1 + t2;
    }
    for (unsigned int i = 0U; i < 8U; i++)
    {
        h[i] += s[i];
    }
}

void hsSha256(const uint8_t* data, size_t len, uint8_t out[32])
{
    uint32_t h[8] = { 0x6A09E667U, 0xBB67AE85U, 0x3C6EF372U, 0xA54FF53AU, 0x510E527FU, 0x9B05688CU, 0x1F83D9ABU, 0x5BE0CD19U };
    uint8_t last[128];
    const size_t full = len / 64U * 64U, rest = len - full, pad = rest < 56U ? 64U : 128U;

    for (size_t i = 0U; i < full; i += 64U)
    {
        shaBlock(h, data + i);
    }
    memset(last, 0x00, sizeof(last));
    memcpy(last, data + full, rest);
    last[rest] = 0x80U;
    put32(last + pad - 4U, (uint32_t)(len * 8U));
    for (size_t i = 0U; i < pad; i += 64U)
    {
        shaBlock(h, last + i);
    }
    for (unsigned int i = 0U; i < 8U; i++)
    {
        put32(out + 4U * i, h[i]);
    }
}

/* ---- DMR ---- */

size_t hbLogin(uint32_t id, uint8_t* out)
{
    memcpy(out, "RPTL", 4);
    put32(out + 4, id);
    return 8U;
}

size_t hbKey(uint32_t id, const uint8_t salt[4], const char* password, uint8_t* out)
{
    uint8_t in[4 + 64];
    const size_t n = strnlen(password, 64);

    memcpy(in, salt, 4);
    memcpy(in + 4, password, n);
    memcpy(out, "RPTK", 4);
    put32(out + 4, id);
    hsSha256(in, 4U + n, out + 8);
    return 40U;
}

size_t hbConfig(uint32_t id, const HbStation* s, uint8_t* out)
{
    char t[300];

    memcpy(out, "RPTC", 4);
    put32(out + 4, id);
    /* callsign, rx, tx, power, colour code, latitude, longitude, height, location, description, slots (4 = simplex), url,
       software, package */
    snprintf(t, sizeof(t), "%-8.8s%09lu%09lu%02u%02u%8.8s%9.9s%03d%-20.20s%-19.19s%c%-124.124s%-40.40s%-40.40s", s->callsign,
             (unsigned long)s->rxHz, (unsigned long)s->txHz, 1U, s->colorCode % 100U, "0.000000", "00.000000", 0, "", "OpenMT hotspot",
             '4', "", "20261224", "OpenMT_ESP32_SX1255");
    memcpy(out + 8, t, 294);
    return 302U;
}

size_t hbPing(uint32_t id, uint8_t* out)
{
    memcpy(out, "RPTPING", 7);
    put32(out + 7, id);
    return 11U;
}

size_t hbClose(uint32_t id, uint8_t* out)
{
    memcpy(out, "RPTCL", 5);
    put32(out + 5, id);
    return 9U;
}

size_t hbBurst(uint32_t id, uint8_t seq, uint32_t src, uint32_t dst, bool group, unsigned int slot, unsigned int kind,
               uint32_t stream, const uint8_t burst[33], uint8_t* out)
{
    memcpy(out, "DMRD", 4);
    out[4] = seq;
    put24(out + 5, src);
    put24(out + 8, dst);
    put32(out + 11, id);
    out[15] = (uint8_t)((slot == 2U ? 0x80U : 0x00U) | (group ? 0x00U : 0x40U) | (kind & 0x3FU));
    put32(out + 16, stream);
    memcpy(out + 20, burst, 33);
    out[53] = 0U;
    out[54] = 0U;
    return 55U;
}

bool hbParseBurst(const uint8_t* p, size_t len, HbBurst* b)
{
    if (len < 53U || memcmp(p, "DMRD", 4) != 0)
    {
        return false;
    }
    b->src = ((uint32_t)p[5] << 16) | ((uint32_t)p[6] << 8) | p[7];
    b->dst = ((uint32_t)p[8] << 16) | ((uint32_t)p[9] << 8) | p[10];
    b->slot = (p[15] & 0x80U) != 0U ? 2U : 1U;
    b->group = (p[15] & 0x40U) == 0U;
    b->kind = p[15] & 0x3FU;
    b->stream = ((uint32_t)p[16] << 24) | ((uint32_t)p[17] << 16) | ((uint32_t)p[18] << 8) | p[19];
    b->burst = p + 20;
    return true;
}

#endif

/* ---- NXDN ---- (the packets of OpenMT's nxdn_gateway) */
#if HS_NXDN

#define NX_VCALL        0x01U
#define NX_TX_REL       0x08U
#define NX_DCALL_HDR    0x09U

size_t nxPoll(const char* callsign, uint16_t tg, bool unlink, uint8_t* out)
{
    memcpy(out, unlink ? "NXDNU" : "NXDNP", 5);
    memset(out + 5, ' ', 10);
    memcpy(out + 5, callsign, strnlen(callsign, 10));
    out[15] = (uint8_t)(tg >> 8);
    out[16] = (uint8_t)tg;
    return 17U;
}

size_t nxData(NxCall* c, uint16_t tg, const uint8_t d[33], uint8_t* out)
{
    uint8_t flags = 0U;

    if (d[0] == 0x81U || d[0] == 0x83U)
    {
        const uint8_t type = d[5] & 0x3FU;

        if (type == NX_VCALL || type == NX_TX_REL)
        {
            c->group = ((d[7] >> 5) & 0x07U) <= 1U;
            c->src = (uint16_t)((d[8] << 8) | d[9]);
            flags = type == NX_VCALL ? 0x04U : 0x08U;
        }
    }
    else if ((d[0] & 0xF0U) == 0x90U)
    {
        const uint8_t type = d[2] & 0x3FU;

        flags = 0x02U;
        if (type == NX_DCALL_HDR)
        {
            c->group = ((d[4] >> 5) & 0x07U) == 1U;
            c->src = (uint16_t)((d[5] << 8) | d[6]);
        }
        if (d[0] == 0x90U || d[0] == 0x92U || d[0] == 0x9CU || d[0] == 0x9EU)
        {
            flags |= type == NX_DCALL_HDR ? 0x04U : (type == NX_TX_REL ? 0x08U : 0x00U);
        }
    }
    memcpy(out, "NXDND", 5);
    out[5] = (uint8_t)(c->src >> 8);
    out[6] = (uint8_t)c->src;
    out[7] = (uint8_t)(tg >> 8);
    out[8] = (uint8_t)tg;
    out[9] = (uint8_t)(flags | (c->group ? 0x01U : 0x00U));
    memcpy(out + 10, d, 33);
    return 43U;
}

#endif

#endif
