/***************************************************************************
 *   M17 frames, link setup frames and callsigns on top of libm17.         *
 *                                                                         *
 *   Written for OpenMT.  It keeps the names and the calls of the OpenRTX  *
 *   classes that m17_host and m17_gateway used before (M17FrameDecoder,   *
 *   M17FrameEncoder, M17LinkSetupFrame, M17StreamFrame, M17PacketFrame,   *
 *   encode_callsign, decode_callsign), but all the coding is done by      *
 *   libm17 (../libm17), the M17 Project's library.                        *
 *                                                                         *
 *   Frames are 48 bytes: the two bytes of the sync word, then the 46      *
 *   bytes of the 184 payload symbols, two bits to the symbol.             *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 ***************************************************************************/

#ifndef M17_WRAP_H
#define M17_WRAP_H

#ifndef __cplusplus
#error This header is C++ only!
#endif

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace M17
{

using call_t       = std::array< uint8_t, 6 >;    // an encoded callsign
using payload_t    = std::array< uint8_t, 16 >;   // the voice (or data) bytes of a stream frame
using pktPayload_t = std::array< uint8_t, 26 >;   // a packet frame: 25 data bytes, then EOF (bit 7) and frame counter (bits 6..2)
using lich_t       = std::array< uint8_t, 12 >;   // a LICH block, Golay (24,12) coded
using frame_t      = std::array< uint8_t, 48 >;   // a whole frame with its sync word
using syncw_t      = std::array< uint8_t, 2 >;

/* validity bits of a position (libm17's M17_GNSS_*_VALID) */
static constexpr uint8_t GNSS_LAT_LON_VALID = 1U << 3;
static constexpr uint8_t GNSS_ALT_VALID     = 1U << 2;
static constexpr uint8_t GNSS_SPD_BEARING_VALID = 1U << 1;

enum M17DataMode { M17_DATAMODE_PACKET = 0, M17_DATAMODE_STREAM = 1 };
enum M17DataType { M17_DATATYPE_DATA = 1, M17_DATATYPE_VOICE = 2, M17_DATATYPE_VOICE_DATA = 3 };
enum M17EncyptionType { M17_ENCRYPTION_NONE = 0, M17_ENCRYPTION_AES = 1, M17_ENCRYPTION_SCRAMBLER = 2, M17_ENCRYPTION_OTHER = 3 };
enum M17MetaType { M17_META_TEXT = 0, M17_META_GNSS = 1, M17_META_EXTD_CALLSIGN = 2 };
enum M17ScramblingType { M17_SCRAMBLING_8BIT = 0, M17_SCRAMBLING_16BIT = 1, M17_SCRAMBLING_24BIT = 2 };

typedef struct __attribute__((packed))
{
    uint8_t  data_src;
    uint8_t  station_type;
    uint8_t  lat_deg;
    uint16_t lat_dec;
    uint8_t  lon_deg;
    uint16_t lon_dec;
    uint8_t  lat_sign  : 1;
    uint8_t  lon_sign  : 1;
    uint8_t  alt_valid : 1;
    uint8_t  spd_valid : 1;
    uint8_t  _unused   : 4;
    uint16_t altitude;
    uint16_t bearing;
    uint8_t  speed;
}
gnssData_t;

typedef struct __attribute__((packed))
{
    call_t   call1;
    call_t   call2;
    uint16_t _unused;
}
extdCall_t;

typedef union
{
    extdCall_t extended_call_sign;
    gnssData_t gnss_data;
    uint8_t    raw_data[14];
}
meta_t;

typedef union
{
    struct __attribute__((packed))
    {
        uint16_t dataMode   : 1;
        uint16_t dataType   : 2;
        uint16_t encType    : 2;
        uint16_t encSubType : 2;
        uint16_t CAN        : 4;
        uint16_t            : 5;
    } fields;
    uint16_t value;
}
streamType_t;

/* callsigns: libm17's coding.  A broadcast address is shown as "ALL", as it has been. */
bool        encode_callsign(const std::string& callsign, call_t& encodedCall, bool strict = false);
std::string decode_callsign(const call_t& encodedCall);

class M17FrameDecoder;
class M17FrameEncoder;

class M17LinkSetupFrame
{
public:
    M17LinkSetupFrame();

    void         clear();
    void         setSource(const std::string& callsign);
    std::string  getSource();
    void         setDestination(const std::string& callsign);
    std::string  getDestination();
    streamType_t getType();
    void         setType(streamType_t type);
    void         setMetaText(uint8_t *text);
    meta_t&      metadata();
    void         updateCrc();
    uint16_t     m17Crc(const void *data, const size_t len);   /* CRC of len bytes, in the byte order of the frame */
    bool         valid() const;
    const uint8_t *getData();
    lich_t       generateLichSegment(const uint8_t segmentNum);

    /* The position in the META field (the GNSS position data of the M17 specification, version 3), from libm17.  false if the CRC
       of the frame is not good.  latitude and longitude are in degrees (south and west are negative), altitude in meters,
       speed in km/h; validity is libm17's M17_GNSS_*_VALID bits in the high nibble layout of the field: bit 3 latitude and
       longitude, bit 2 altitude, bit 1 speed and bearing, bit 0 radius. */
    bool         getPosition(float& latitude, float& longitude, uint8_t& validity, float& altitude, uint16_t& bearing, float& speed);

private:
    struct __attribute__((packed))
    {
        call_t       dst;
        call_t       src;
        streamType_t type;     /* big-endian in the frame */
        meta_t       meta;
        uint16_t     crc;      /* big-endian in the frame */
    }
    data;

    friend class M17FrameDecoder;
    friend class M17FrameEncoder;
};

class M17StreamFrame
{
public:
    M17StreamFrame() { clear(); }

    void clear() { std::memset(&data, 0x00, sizeof(data)); }
    void setFrameNumber(const uint16_t seqNum) { data.frameNum = __builtin_bswap16(seqNum & FN_MASK); }
    uint16_t getFrameNumber() { return __builtin_bswap16(data.frameNum); }    /* with the last frame flag (0x8000) if it is set */
    void lastFrame() { data.frameNum |= EOS_BIT; }
    bool isLastFrame() { return (data.frameNum & EOS_BIT) != 0; }
    payload_t& payload() { return data.payload; }
    const uint8_t *getData() { return reinterpret_cast< const uint8_t * >(&data); }

private:
    struct __attribute__((packed))
    {
        uint16_t  frameNum;
        payload_t payload;
    }
    data;

    static constexpr uint16_t EOS_BIT = 0x0080;    /* the bit 15 of the frame number, in the byte order of this machine */
    static constexpr uint16_t FN_MASK = 0x7FFF;

    friend class M17FrameDecoder;
};

class M17PacketFrame
{
public:
    M17PacketFrame() { clear(); }

    void clear() { std::memset(&data, 0x00, sizeof(data)); }
    pktPayload_t& payload() { return data.payload; }
    const uint8_t *getData() { return reinterpret_cast< const uint8_t * >(&data); }

private:
    struct __attribute__((packed))
    {
        pktPayload_t payload;
    }
    data;

    friend class M17FrameDecoder;
};

enum class M17FrameType : uint8_t
{
    PREAMBLE   = 0,
    LINK_SETUP = 1,
    STREAM     = 2,
    PACKET     = 3,
    EOT        = 4,
    UNKNOWN    = 5
};

/* Decodes a frame that has the hard bits of the modem: the bits are turned back into symbols for libm17's decoders. */
class M17FrameDecoder
{
public:
    M17FrameDecoder();
    ~M17FrameDecoder();
    M17FrameDecoder(const M17FrameDecoder&) = delete;
    M17FrameDecoder& operator=(const M17FrameDecoder&) = delete;

    void reset();
    M17FrameType decodeFrame(const frame_t& frame);     /* the frame has its sync word in the first two bytes */
    const M17LinkSetupFrame& getLsf() { return lsf; }
    const M17PacketFrame&    getPacketFrame() { return packetFrame; }
    const M17StreamFrame&    getStreamFrame() { return streamFrame; }

    int bitErr;     /* the bit errors the Viterbi decoder corrected in the last link setup, stream or packet frame */

private:
    M17FrameType getFrameType(const syncw_t& syncWord);

    uint8_t           lsfSegmentMap;    /* the LICH segments that have been received */
    M17LinkSetupFrame lsf;              /* the latest link setup frame */
    M17LinkSetupFrame lsfFromLich;      /* the link setup frame being put together from the LICH segments */
    M17StreamFrame    streamFrame;
    M17PacketFrame    packetFrame;
    void*             vit;              /* libm17's Viterbi state: the decoder's own, so that several decoders can run at once */

    static constexpr uint8_t MAX_SYNC_HAMM_DISTANCE = 4;
};

class M17FrameEncoder
{
public:
    M17FrameEncoder();

    void reset();
    void encodeLsf(M17LinkSetupFrame& lsf, frame_t& output);                       /* also sets the CRC of lsf */
    uint16_t encodeStreamFrame(const payload_t& payload, frame_t& output, const bool isLast = false);   /* returns the frame number sent */
    void encodeEotFrame(frame_t& output);
    void encodePacketFrame(const pktPayload_t& payload, frame_t& output);

private:
    M17LinkSetupFrame lsf_;             /* the one whose LICH segments the stream frames carry */
    uint8_t           currentLich;
    uint16_t          streamFrameNumber;
};

}      // namespace M17

#endif // M17_WRAP_H
