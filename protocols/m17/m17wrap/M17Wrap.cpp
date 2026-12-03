/* M17 frames on top of libm17: see M17Wrap.hpp. */

#include "M17Wrap.hpp"

extern "C"
{
#include "m17.h"     /* kept out of M17Wrap.hpp: it has a frame_t of its own */
}

#include <algorithm>

namespace M17
{

/* ---- callsigns ---- */

bool encode_callsign(const std::string& callsign, call_t& encodedCall, bool strict)
{
    encodedCall.fill(0x00);
    if (callsign.size() > 9)
        return false;

    if (strict)
    {
        /* only the characters of the alphabet, capital letters only */
        for (char c : callsign)
            if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '/' || c == '.' || c == ' '))
                return false;
    }
    return encode_callsign_bytes(encodedCall.data(), callsign.c_str()) == 0;
}

std::string decode_callsign(const call_t& encodedCall)
{
    char text[16];

    if (std::all_of(encodedCall.begin(), encodedCall.end(), [](uint8_t b) { return b == 0xFF; }))
        return "ALL";

    decode_callsign_bytes(text, encodedCall.data());
    return std::string(text);
}

/* ---- the link setup frame ---- */

M17LinkSetupFrame::M17LinkSetupFrame()
{
    clear();
}

void M17LinkSetupFrame::clear()
{
    std::memset(&data, 0x00, sizeof(data));
    data.dst.fill(0xFF);
}

void M17LinkSetupFrame::setSource(const std::string& callsign)
{
    encode_callsign(callsign, data.src);
}

std::string M17LinkSetupFrame::getSource()
{
    return decode_callsign(data.src);
}

void M17LinkSetupFrame::setDestination(const std::string& callsign)
{
    encode_callsign(callsign, data.dst);
}

std::string M17LinkSetupFrame::getDestination()
{
    return decode_callsign(data.dst);
}

streamType_t M17LinkSetupFrame::getType()
{
    streamType_t type = data.type;

    type.value = __builtin_bswap16(type.value);
    return type;
}

void M17LinkSetupFrame::setType(streamType_t type)
{
    type.value = __builtin_bswap16(type.value);
    data.type  = type;
}

void M17LinkSetupFrame::setMetaText(uint8_t *text)
{
    std::memcpy(data.meta.raw_data, text, 14);
}

meta_t& M17LinkSetupFrame::metadata()
{
    return data.meta;
}

void M17LinkSetupFrame::updateCrc()
{
    uint16_t crc = CRC_M17(reinterpret_cast< const uint8_t * >(&data), 28);

    data.crc = __builtin_bswap16(crc);
}

uint16_t M17LinkSetupFrame::m17Crc(const void *bytes, const size_t len)
{
    return __builtin_bswap16(CRC_M17(reinterpret_cast< const uint8_t * >(bytes), (uint16_t)len));
}

bool M17LinkSetupFrame::valid() const
{
    uint16_t crc = CRC_M17(reinterpret_cast< const uint8_t * >(&data), 28);

    return data.crc == __builtin_bswap16(crc);
}

const uint8_t *M17LinkSetupFrame::getData()
{
    return reinterpret_cast< const uint8_t * >(&data);
}

lich_t M17LinkSetupFrame::generateLichSegment(const uint8_t segmentNum)
{
    lsf_t   l;
    uint8_t chunk[6];
    lich_t  result;

    std::memcpy(&l, &data, sizeof(l));
    extract_LICH(chunk, segmentNum % 6, &l);
    encode_LICH(result.data(), chunk);
    return result;
}

bool M17LinkSetupFrame::getPosition(float& latitude, float& longitude, uint8_t& validity, float& altitude, uint16_t& bearing, float& speed)
{
    lsf_t l;
    float radius;

    std::memcpy(&l, &data, sizeof(l));
    return get_LSF_meta_position(NULL, NULL, &latitude, &longitude, &validity, &altitude, &bearing, &speed, &radius, &l) == 0;
}

/* ---- symbols and frames ---- */

static void unpackSymbols(const frame_t& frame, float symbols[SYM_PER_PLD])
{
    /* the dibits 00, 01, 10 and 11 are the symbols +1, +3, -1 and -3 (libm17's symbol_map) */
    for (unsigned int i = 0U; i < SYM_PER_PLD; i++)
    {
        uint8_t dibit = (uint8_t)((frame[2U + i / 4U] >> (6U - 2U * (i % 4U))) & 3U);

        symbols[i] = (float)symbol_map[dibit];
    }
}

static void packSymbols(const int8_t symbols[SYM_PER_FRA], frame_t& out)
{
    out.fill(0x00);
    for (unsigned int i = 0U; i < SYM_PER_FRA; i++)
    {
        uint8_t dibit = 0U;

        for (uint8_t d = 0U; d < 4U; d++)
            if (symbols[i] == symbol_map[d])
                dibit = d;
        out[i / 4U] |= (uint8_t)(dibit << (6U - 2U * (i % 4U)));
    }
}

/* ---- the decoder ---- */

/* libm17's Viterbi metric is about 0xFFFF for a bit error, but the bits that were punctured away (and so are not in the frame)
   cost the same on every path and are in it too.  What they come to for each kind of frame is found once, by decoding a clean
   frame, so that a clean frame is 0 bit errors. */
static uint32_t baselineMetric(int kind)
{
    static uint32_t base[3];
    static bool     done[3];

    if (!done[kind])
    {
        int8_t        sym[SYM_PER_FRA];
        frame_t       f;
        float         pld[SYM_PER_PLD];
        viterbi_ctx_t ctx;
        uint8_t       data[25], lich[5], lc, eof, fn8;
        uint16_t      fn;
        lsf_t         l;
        uint8_t       zero[26];

        std::memset(&l, 0, sizeof(l));
        std::memset(zero, 0, sizeof(zero));
        if (kind == 0)
            gen_frame_i8(sym, NULL, FRAME_LSF, &l, 0, 0);
        else if (kind == 1)
            gen_frame_i8(sym, zero, FRAME_STR, &l, 0, 0);
        else
            gen_frame_i8(sym, zero, FRAME_PKT, NULL, 0, 0);
        packSymbols(sym, f);
        unpackSymbols(f, pld);
        if (kind == 0)
            base[kind] = decode_LSF_ctx(&ctx, &l, pld);
        else if (kind == 1)
            base[kind] = decode_str_frame_ctx(&ctx, data, lich, &fn, &lc, pld);
        else
            base[kind] = decode_pkt_frame_ctx(&ctx, data, &eof, &fn8, pld);
        done[kind] = true;
    }
    return base[kind];
}

static int errorsOf(uint32_t metric, int kind)
{
    uint32_t base = baselineMetric(kind);

    if (metric == UINT32_MAX)
        return 1000;
    if (metric <= base)
        return 0;
    return (int)((metric - base + 0x7FFFU) / 0xFFFFU);
}

M17FrameDecoder::M17FrameDecoder() :
    bitErr(0),
    lsfSegmentMap(0),
    vit(new viterbi_ctx_t())
{
}

M17FrameDecoder::~M17FrameDecoder()
{
    delete static_cast< viterbi_ctx_t * >(vit);
}

void M17FrameDecoder::reset()
{
    lsfSegmentMap = 0;
    lsf.clear();
    lsfFromLich.clear();
    streamFrame.clear();
    packetFrame.clear();
}

/* the type is the sync word, of the four that is nearest in bits, if it is not further than 4 bits */
M17FrameType M17FrameDecoder::getFrameType(const syncw_t& s)
{
    struct Word { uint16_t value; M17FrameType type; };
    static const Word words[] =
    {
        { 0x7777,   M17FrameType::PREAMBLE },
        { SYNC_LSF, M17FrameType::LINK_SETUP },
        { SYNC_STR, M17FrameType::STREAM },
        { SYNC_PKT, M17FrameType::PACKET },
        { EOT_MRKR, M17FrameType::EOT }
    };
    uint16_t     got = (uint16_t)((s[0] << 8) | s[1]);
    M17FrameType type = M17FrameType::PREAMBLE;
    int          best = 99;

    for (const Word& w : words)
    {
        int distance = __builtin_popcount((uint16_t)(got ^ w.value));

        if (distance < best)
        {
            best = distance;
            type = w.type;
        }
    }
    return best > MAX_SYNC_HAMM_DISTANCE ? M17FrameType::UNKNOWN : type;
}

M17FrameType M17FrameDecoder::decodeFrame(const frame_t& frame)
{
    float        symbols[SYM_PER_PLD];
    M17FrameType type = getFrameType(syncw_t{ frame[0], frame[1] });

    if (type != M17FrameType::LINK_SETUP && type != M17FrameType::STREAM && type != M17FrameType::PACKET)
        return type;

    unpackSymbols(frame, symbols);

    if (type == M17FrameType::LINK_SETUP)
    {
        lsf_t l;

        bitErr = errorsOf(decode_LSF_ctx(static_cast< viterbi_ctx_t * >(vit), &l, symbols), 0);
        std::memcpy(&lsf.data, &l, sizeof(l));
    }
    else if (type == M17FrameType::STREAM)
    {
        uint8_t  payload[16], lich[5], lichCnt = 0xFF;
        uint16_t fn = 0U;
        uint32_t metric = decode_str_frame_ctx(static_cast< viterbi_ctx_t * >(vit), payload, lich, &fn, &lichCnt, symbols);

        if (lichCnt <= 5U)
        {
            /* put the LICH segment in its place in the link setup frame that is being put together */
            std::memcpy(reinterpret_cast< uint8_t * >(&lsfFromLich.data) + lichCnt * 5U, lich, 5U);
            lsfSegmentMap |= (uint8_t)(1U << lichCnt);

            if (lsfSegmentMap == 0x3F)
            {
                if (lsfFromLich.valid())
                    lsf = lsfFromLich;
                lsfSegmentMap = 0;
                lsfFromLich.clear();
            }
        }

        streamFrame.data.frameNum = __builtin_bswap16(fn);      /* the frame number, with the last frame flag, as it came */
        std::memcpy(streamFrame.data.payload.data(), payload, 16);
        bitErr = errorsOf(metric, 1);
    }
    else
    {
        uint8_t data[25], eof = 0U, fn = 0U;
        uint32_t metric = decode_pkt_frame_ctx(static_cast< viterbi_ctx_t * >(vit), data, &eof, &fn, symbols);

        std::memcpy(packetFrame.data.payload.data(), data, 25);
        packetFrame.data.payload[25] = (uint8_t)((eof << 7) | ((fn & 0x1F) << 2));
        bitErr = errorsOf(metric, 2);
    }
    return type;
}

/* ---- the encoder ---- */

M17FrameEncoder::M17FrameEncoder() :
    currentLich(0),
    streamFrameNumber(0)
{
}

void M17FrameEncoder::reset()
{
    currentLich       = 0;
    streamFrameNumber = 0;
    std::memset(&lsf_.data, 0x00, sizeof(lsf_.data));
}

void M17FrameEncoder::encodeLsf(M17LinkSetupFrame& lsf, frame_t& output)
{
    int8_t sym[SYM_PER_FRA];
    lsf_t  l;

    lsf.updateCrc();
    lsf_ = lsf;                         /* its segments are the LICH of the stream frames that follow */
    std::memcpy(&l, &lsf.data, sizeof(l));
    gen_frame_i8(sym, NULL, FRAME_LSF, &l, 0, 0);
    packSymbols(sym, output);
}

uint16_t M17FrameEncoder::encodeStreamFrame(const payload_t& payload, frame_t& output, const bool isLast)
{
    int8_t   sym[SYM_PER_FRA];
    lsf_t    l;
    uint16_t fn = (uint16_t)(streamFrameNumber | (isLast ? 0x8000U : 0U));

    std::memcpy(&l, &lsf_.data, sizeof(l));
    gen_frame_i8(sym, payload.data(), FRAME_STR, &l, currentLich, fn);
    packSymbols(sym, output);

    currentLich       = (uint8_t)((currentLich + 1U) % 6U);
    streamFrameNumber = (uint16_t)((streamFrameNumber + 1U) & 0x7FFFU);
    return fn;
}

void M17FrameEncoder::encodePacketFrame(const pktPayload_t& payload, frame_t& output)
{
    int8_t sym[SYM_PER_FRA];

    gen_frame_i8(sym, payload.data(), FRAME_PKT, NULL, 0, 0);
    packSymbols(sym, output);
}

void M17FrameEncoder::encodeEotFrame(frame_t& output)
{
    int8_t   sym[SYM_PER_FRA];
    uint32_t cnt = 0U;

    gen_eot_i8(sym, &cnt);
    packSymbols(sym, output);
}

}      // namespace M17
