/*
 * D-STAR link protocols of the reflectors, and the G2 packets of callsign routing.  See dstar_proto.h.
 */
#include "dstar_proto.h"

#include <string.h>

static const uint8_t END_FRAME[12] = { 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0xC8, 0x7A };
static const uint8_t NULL_AMBE[9] = { 0x9E, 0x8D, 0x32, 0x88, 0x26, 0x1A, 0x3F, 0x61, 0xE8 };
static const uint8_t DPLUS_END[6] = { 0x55, 0x55, 0x55, 0x55, 0xC8, 0x7A };

uint16_t dslPort(DslProto p)
{
    switch (p)
    {
        case DSL_DPLUS:
            return 20001U;
        case DSL_DCS:
            return 30051U;
        case DSL_G2:
            return 40000U;
        default:
            return 30001U;
    }
}

/* Length of a padded callsign without the blanks */
static size_t trimmed(const uint8_t* call, size_t n)
{
    while (n > 0U && call[n - 1U] == ' ')
    {
        n--;
    }
    return n;
}

size_t dslConnect(DslProto p, const uint8_t call[8], char mod, const uint8_t ref[8], char refMod, uint8_t* out)
{
    static const char HTML[] = "<table border=\"0\" width=\"95%\"><tr><td width=\"4%\"><img border=\"0\" src=hotspot.jpg></td>"
                               "<td width=\"96%\"><font size=\"2\"><b>HOTSPOT</b> OpenMT ESP32</font></td></tr></table>";

    if (p == DSL_DPLUS)
    {
        static const uint8_t link[5] = { 0x05, 0x00, 0x18, 0x00, 0x01 };

        memcpy(out, link, sizeof(link));
        return sizeof(link);
    }

    memcpy(out, call, 7);
    out[7] = ' ';
    out[8] = (uint8_t)mod;
    out[9] = (uint8_t)refMod;
    out[10] = 0x00;
    if (p != DSL_DCS)
    {
        return 11U;
    }
    memcpy(out + 11, ref, 7);
    out[18] = ' ';
    memset(out + 19, 0x00, 500);
    memcpy(out + 19, HTML, sizeof(HTML) - 1U);
    return 519U;
}

size_t dslLogin(const uint8_t call[8], uint8_t* out)
{
    memset(out, 0x00, 28);
    out[0] = 0x1C;
    out[1] = 0xC0;
    out[2] = 0x04;
    memcpy(out + 4, call, trimmed(call, 7));
    memcpy(out + 20, "DV019999", 8);
    return 28U;
}

size_t dslUnlink(DslProto p, const uint8_t call[8], char mod, const uint8_t ref[8], uint8_t* out)
{
    if (p == DSL_DPLUS)
    {
        static const uint8_t unlink[5] = { 0x05, 0x00, 0x18, 0x00, 0x00 };

        memcpy(out, unlink, sizeof(unlink));
        return sizeof(unlink);
    }
    memcpy(out, call, 7);
    out[7] = ' ';
    out[8] = (uint8_t)mod;
    out[9] = ' ';                               /* no module: unlink */
    out[10] = 0x00;
    if (p != DSL_DCS)
    {
        return 11U;
    }
    memcpy(out + 11, ref, 7);
    out[18] = ' ';
    return 19U;
}

size_t dslPoll(DslProto p, const uint8_t call[8], char mod, const uint8_t ref[8], char refMod, uint8_t* out)
{
    if (p == DSL_DPLUS)
    {
        out[0] = 0x03;
        out[1] = 0x60;
        out[2] = 0x00;
        return 3U;
    }
    memcpy(out, call, 7);
    if (p == DSL_DCS)
    {
        out[7] = (uint8_t)mod;
        out[8] = 0x00;
        memcpy(out + 9, ref, 7);
        out[16] = (uint8_t)refMod;
        return 17U;
    }
    out[7] = ' ';
    out[8] = 0x00;
    return 9U;
}

/* The 15 bytes in front of a header or a voice frame */
static void dsvt(uint8_t* o, DslProto p, bool header, uint16_t sid, uint8_t seq)
{
    memcpy(o, "DSVT", 4);
    o[4] = header ? 0x10 : 0x20;
    o[5] = 0x00;
    o[6] = p == DSL_G2 ? 0x15 : 0x00;
    o[7] = p == DSL_G2 ? 0x09 : 0x00;
    o[8] = 0x20;
    o[9] = 0x00;
    o[10] = 0x01;
    o[11] = p == DSL_G2 ? 0x01 : 0x00;
    if (p == DSL_DPLUS)
    {
        o[12] = (uint8_t)(sid & 0xFFU);
        o[13] = (uint8_t)(sid >> 8);
    }
    else
    {
        o[12] = (uint8_t)(sid >> 8);
        o[13] = (uint8_t)(sid & 0xFFU);
    }
    o[14] = seq;
}

size_t dslHeader(DslProto p, const uint8_t hdr[DSL_HDR_BYTES], uint16_t sid, uint8_t* out)
{
    size_t n = 0U;

    if (p == DSL_DCS)
    {
        return 0U;
    }
    if (p == DSL_DPLUS)
    {
        out[0] = 0x3A;
        out[1] = 0x80;
        n = 2U;
    }
    dsvt(out + n, p, true, sid, 0x80);
    memcpy(out + n + 15U, hdr, DSL_HDR_BYTES);
    return n + 56U;
}

size_t dslVoice(DslProto p, const uint8_t hdr[DSL_HDR_BYTES], const uint8_t frame[12], uint8_t seq, bool last,
                uint16_t sid, uint32_t count, uint8_t* out)
{
    const uint8_t s = (uint8_t)(seq | (last ? 0x40U : 0x00U));

    if (p == DSL_DCS)
    {
        memset(out, 0x00, 100);
        memcpy(out, "0001", 4);
        memcpy(out + 4, hdr, DSL_HDR_BYTES - 2U);
        out[43] = (uint8_t)(sid & 0xFFU);
        out[44] = (uint8_t)(sid >> 8);
        out[45] = s;
        if (last)
        {
            memcpy(out + 46, NULL_AMBE, 9);
            memset(out + 55, 0x55, 3);
        }
        else
        {
            memcpy(out + 46, frame, 12);
        }
        out[58] = (uint8_t)(count & 0xFFU);
        out[59] = (uint8_t)((count >> 8) & 0xFFU);
        out[60] = (uint8_t)((count >> 16) & 0xFFU);
        out[61] = 0x01;
        out[62] = 0x00;
        out[63] = 0x21;
        memset(out + 64, ' ', 20);              /* the text of the radio: not decoded here */
        return 100U;
    }
    if (p == DSL_DPLUS)
    {
        out[0] = last ? 0x20 : 0x1D;
        out[1] = 0x80;
        dsvt(out + 2, p, false, sid, s);
        if (last)
        {
            memcpy(out + 17, NULL_AMBE, 9);
            memcpy(out + 26, DPLUS_END, 6);
            return 32U;
        }
        memcpy(out + 17, frame, 12);
        return 29U;
    }
    dsvt(out, p, false, sid, s);
    memcpy(out + 15, last ? END_FRAME : frame, 12);
    return 27U;
}

static DslType parseDsvt(const uint8_t* b, size_t len, bool dplus, DslPacket* o)
{
    o->sid = dplus ? (uint16_t)((b[13] << 8) | b[12]) : (uint16_t)((b[12] << 8) | b[13]);
    if (b[4] == 0x10 && len == 56U)
    {
        memcpy(o->hdr, b + 15, DSL_HDR_BYTES);
        o->hasHdr = true;
        o->type = DSL_HEADER;
    }
    else if (b[4] == 0x20 && (len == 27U || (dplus && len == 30U)))
    {
        o->seq = b[14] & 0x1FU;
        o->last = (b[14] & 0x40U) != 0U;
        memcpy(o->frame, b + 15, 12);
        o->type = DSL_VOICE;
    }
    return o->type;
}

static DslType ackNak(const uint8_t* b)
{
    if (memcmp(b, "ACK", 3) == 0)
    {
        return DSL_ACK;
    }
    return memcmp(b, "NAK", 3) == 0 ? DSL_NAK : DSL_UNKNOWN;
}

DslType dslParse(DslProto p, const uint8_t* b, size_t len, DslPacket* o)
{
    memset(o, 0x00, sizeof(*o));

    if (p == DSL_DPLUS)
    {
        if (len >= 29U && memcmp(b + 2, "DSVT", 4) == 0)
        {
            return parseDsvt(b + 2, len - 2U, true, o);
        }
        if (len == 3U)
        {
            o->type = DSL_POLL;
        }
        else if (len == 5U)
        {
            o->type = b[4] == 0x00 ? DSL_UNLINKED : DSL_LOGIN;
        }
        else if (len == 8U)
        {
            o->type = memcmp(b + 4, "OKRW", 4) == 0 ? DSL_ACK : DSL_NAK;
        }
        return o->type;
    }

    if (p == DSL_DCS)
    {
        if (len >= 100U && memcmp(b, "0001", 4) == 0)
        {
            memcpy(o->hdr, b + 4, DSL_HDR_BYTES - 2U);
            o->hasHdr = true;
            o->sid = (uint16_t)((b[44] << 8) | b[43]);
            o->seq = b[45] & 0x1FU;
            o->last = (b[45] & 0x40U) != 0U;
            memcpy(o->frame, b + 46, 12);
            o->type = DSL_VOICE;
        }
        else if (len == 14U)
        {
            o->type = ackNak(b + 10);
        }
        else if (len == 19U && b[9] == ' ')
        {
            o->type = DSL_UNLINKED;
        }
        else if (len == 8U || len == 9U || len == 15U || len == 17U || len == 22U)
        {
            o->type = DSL_POLL;
        }
        return o->type;
    }

    if (len >= 27U && memcmp(b, "DSVT", 4) == 0)
    {
        return parseDsvt(b, len, false, o);
    }
    if (p == DSL_G2)
    {
        return DSL_UNKNOWN;
    }
    if (len == 14U)
    {
        o->type = ackNak(b + 10);
    }
    else if (len == 9U)
    {
        o->type = DSL_POLL;
    }
    else if (len == 12U && memcmp(b, "DISCONNECTED", 12) == 0)
    {
        o->type = DSL_UNLINKED;
    }
    return o->type;
}

size_t dslAuthRequest(const uint8_t call[8], uint8_t* out)
{
    memset(out, ' ', 56);
    out[0] = 0x38;
    out[1] = 0xC0;
    out[2] = 0x01;
    out[3] = 0x00;
    memcpy(out + 4, call, trimmed(call, 7));
    memcpy(out + 12, "DV019999", 8);
    memcpy(out + 28, "W7IB2", 5);
    memcpy(out + 40, "DHS0257", 7);
    return 56U;
}

void dslAuthStart(DslAuthReader* a, const char* want)
{
    memset(a, 0x00, sizeof(*a));
    strncpy(a->want, want, sizeof(a->want) - 1U);
}

static void authRecord(DslAuthReader* a)
{
    const uint8_t* r = a->rec;              /* address 16, name 8, 1, flags 1 */
    const size_t n = trimmed(r + 16, 8);

    a->records++;
    if (n == strlen(a->want) && memcmp(r + 16, a->want, n) == 0 && (r[25] & 0x80U) != 0U)
    {
        const size_t k = trimmed(r, 16);

        memcpy(a->ip, r, k);
        a->ip[k] = '\0';
        a->found = k > 0U;
    }
}

void dslAuthFeed(DslAuthReader* a, const uint8_t* data, size_t len)
{
    for (size_t i = 0; i < len && !a->bad; i++)
    {
        const uint8_t c = data[i];

        if (a->pos == 0U)
        {
            a->len = c;
            a->recLen = 0U;
        }
        else if (a->pos == 1U)
        {
            a->len += (size_t)(c & 0x0FU) << 8;
            a->bad = (c & 0xC0U) != 0xC0U || a->len < 8U;
        }
        else if (a->pos == 2U)
        {
            a->bad = c != 0x01U;
        }
        else if (a->pos >= 8U)
        {
            a->rec[a->recLen++] = c;
            if (a->recLen == sizeof(a->rec))
            {
                authRecord(a);
                a->recLen = 0U;
            }
        }
        a->pos++;
        if (a->pos >= 3U && a->pos >= a->len)
        {
            a->pos = 0U;
        }
    }
}
