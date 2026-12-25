/* Created by Rick KD0OSS */
/*
 *   This program is free software; you can redistribute it and/or modify
 *   it under the terms of the GNU General Public License as published by
 *   the Free Software Foundation; either version 2 of the License, or
 *   (at your option) any later version.
 *
 *   This program is distributed in the hope that it will be useful,
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *   GNU General Public License for more details.
 *
 *   You should have received a copy of the GNU General Public License
 *   along with this program; if not, write to the Free Software
 *   Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
 */

#include <Arduino.h>
#include <SPI.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <WebServer.h>
#include <Preferences.h>
#include <driver/i2s_std.h>
#include <esp_timer.h>

#include "hotspot_config.h"         // which modes and networks are built in: change it there

// D-STAR modem and codecs from OpenMT (files next to this sketch)
extern "C" {
#include "dstar_modem.h"
#include "dstar_codec.h"
#include "dstar_proto.h"
#include "ircddb.h"
#include "dv_modes.h"
}
#include "hs_dsp.h"
#include <esp_heap_caps.h>
#if HS_HOSTLISTS
#include <HTTPClient.h>
#include <LittleFS.h>
#include <NetworkClientSecure.h>
#include <mbedtls/platform.h>
#include "hostlist.h"
#endif
#define JB_SLOTS 128
#include "dstar_jitter.h"
#include <math.h>
#include <time.h>

// Defined here, before any function, so the Arduino auto-generated prototypes can see it
struct DsEvent
{
    uint8_t type;
    uint8_t seq;
    uint8_t data[41];               // header: 41 bytes with CRC; frame: 12 bytes
};

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

// ============================================================================
// 1. DEFAULT HOTSPOT SETTINGS (Editable via Web UI at http://<ESP-IP>/)
// ============================================================================
#define DEFAULT_WIFI_SSID      "ssid"
#define DEFAULT_WIFI_PASS      "changeme"
#define DEFAULT_CALLSIGN       "N0CALL"
#define DEFAULT_REFLECTOR_HOST "m17.openquad.net"
#define DEFAULT_REFLECTOR_PORT 17000
#define DEFAULT_MODULE         'S'
#define DEFAULT_RX_FREQ        444900000UL
#define DEFAULT_TX_FREQ        449900000UL
// D-STAR reflector link, off until enabled on the web page
#define DEFAULT_DSTAR_ENABLE   false
#define DEFAULT_DSTAR_HOST     ""
#define DEFAULT_DSTAR_PORT     30001
#define DEFAULT_DSTAR_NAME     "XRF757"
#define DEFAULT_DSTAR_REFMOD   'A'
#define DEFAULT_DSTAR_LOCMOD   'B'
#define DEFAULT_IRCDDB_HOST    "ircv4.openquad.net"     // QuadNet, for callsign routing

// ============================================================================
// 2. PIN DEFINITIONS (SX1255 RPi Zero Shield J3 -> XIAO ESP32S3)
// ============================================================================
#define PIN_SPI_SCK    7   // D8  -> Hat Pin 23 (SCK)
#define PIN_SPI_MISO   8   // D9  -> Hat Pin 21 (MISO)
#define PIN_SPI_MOSI   9   // D10 -> Hat Pin 19 (MOSI)
#define PIN_SPI_CS     1   // D0  -> Hat Pin 24 (CS)
#define PIN_SX_RST     2   // D1  -> Hat Pin 22 (RST, active high)

#define PIN_I2S_BCLK   43  // D6  -> Hat Pin 12 (OUT / CK_OUT, 8 MHz)
#define PIN_I2S_WS     4   // D3  -> Hat Pin 35 (DIO2 / LRCLK, 125 kHz)
#define PIN_I2S_DIN    5   // D4  -> Hat Pin 38 (I_OUT -> ESP32 RX)
#define PIN_I2S_DOUT   6   // D5  -> Hat Pin 40 (I_IN  <- ESP32 TX)

#ifndef LED_BUILTIN
#define LED_BUILTIN    21
#endif

// ============================================================================
// 3. SX1255 REGISTERS & RADIO PARAMETERS
// ============================================================================
#define REG_CONTROL         0x00
#define REG_RX_FREQ_MSB     0x01
#define REG_TX_FREQ_MSB     0x04
#define REG_VERSION         0x07
#define REG_TX_DAC_GAIN     0x08
#define REG_TX_FILTER_BW    0x0A
#define REG_TX_DAC_TAPS     0x0B
#define REG_RX_LNA_PGA      0x0C
#define REG_RX_BW_FILTER    0x0D
#define REG_RX_PLL_BW       0x0E
#define REG_PLL_STATUS      0x11
#define REG_I2S_RATE0       0x12
#define REG_I2S_RATE1       0x13

#define MODE_REF_ENABLE     0x01
#define MODE_RX_ENABLE      0x02
#define MODE_TX_ENABLE      0x04
#define MODE_DRIVER_ENABLE  0x08
#define MODE_MASK           0x0F
#define MODE_TX_BITS        (MODE_TX_ENABLE | MODE_DRIVER_ENABLE)

#define CHIP_VERSION        0x11
#define CLK_FREQ_HZ         32000000.0

// ============================================================================
// 4. FWDSP CONSTANTS & TABLES (125 kHz IQ <-> 24 kHz Baseband, 5 SPS @ 4800 Bd)
// ============================================================================
#define FWDSP_IQ_RATE_HZ    125000
#define FWDSP_BLOCK_IQ      500       // 4 ms block
#define FWDSP_BLOCK_AUDIO   96        // 96 samples @ 24 kHz = 19.2 symbols
#define FWDSP_RX_SCALING    1.24f
#define FWDSP_BB_DC_AVG     2000

#define NOMINAL_RATE        125000.0f
#define DECIM_FACTOR        10
#define DECIM_TAPS          200
#define RES_TAPS_PER_PHASE  24
#define RX_INTERP           48
#define RX_DECIM            25
#define TX_INTERP           125
#define TX_DECIM            24

#pragma GCC push_options
#pragma GCC optimize ("O3")

struct cf_t {
  float re;
  float im;
};
struct dc_filter_r_t {
  float avgCnt;
  float movingAvg;
};
struct poly_resampler_t {
  int interpFactor, decimFactor, bufIdx, outPhase;
  float* phases;
  float buffer[2 * RES_TAPS_PER_PHASE];
};

static float rxPhases[RX_INTERP * RES_TAPS_PER_PHASE];
static float txPhases[TX_INTERP * RES_TAPS_PER_PHASE];
static float decimPhase[DECIM_FACTOR][DECIM_TAPS / DECIM_FACTOR];
static cf_t  decimBuf[DECIM_TAPS];
static int decimBufIdx = 0, decimCount = 0;
static float dcAvgI = 0.0f, dcAvgQ = 0.0f;
static const float dcAlpha = 0.9999f;
static cf_t fmPrev = {1.0f, 0.0f};
static dc_filter_r_t bbDc;
static poly_resampler_t rxRes, txRes;
static float txPhase = 0.0f;

#define HEARD_LOG_SIZE 10
struct HeardEntry {
  char call[12];
  char dir[12];   // "RF -> Net" or "Net -> RF"
  char mode[12]; // "M17 Voice", "M17 Packet", "D-STAR", ...
  char timeStr[12];
  uint32_t startMs;
  uint32_t durMs;   // 0 = not known
  bool open;        // the call is not over
};

static HeardEntry heardLog[HEARD_LOG_SIZE];
static uint8_t heardCount = 0;
void heardEnd(bool net, uint32_t atMs);     // the call in the list is over
void heardKeyed(uint32_t atMs);             // the transmitter is on for a call from the network

#define SIN_TAB_N 1024
static float sinTab[SIN_TAB_N + SIN_TAB_N / 4 + 2];

static void sincos_init() {
  for (int i = 0; i < SIN_TAB_N + SIN_TAB_N / 4 + 2; i++) {
    sinTab[i] = (float)sin(2.0 * M_PI * (double)i / (double)SIN_TAB_N);
  }
}

static inline void fast_sincos(float phase, float* s, float* c) {
  float a = phase * ((float)SIN_TAB_N / (2.0f * (float)M_PI));
  if (a < 0.0f) a += (float)SIN_TAB_N;
  if (a >= (float)SIN_TAB_N) a -= (float)SIN_TAB_N;
  int i = (int)a;
  float f = a - (float)i;
  *s = sinTab[i] + f * (sinTab[i + 1] - sinTab[i]);
  *c = sinTab[i + SIN_TAB_N / 4] + f * (sinTab[i + SIN_TAB_N / 4 + 1] - sinTab[i + SIN_TAB_N / 4]);
}

static float fir_tap(int i, int numTaps, float cutoffNorm, int interp) {
  float center = (float)(numTaps - 1) * 0.5f;
  float wc = cutoffNorm * (float)M_PI;
  float n = (float)i - center;
  float h = (fabsf(n) < 1e-6f) ? (wc / (float)M_PI) : (sinf(wc * n) / ((float)M_PI * n));
  float w = 0.42f - 0.5f * cosf(2.0f * (float)M_PI * (float)i / (float)(numTaps - 1)) +
            0.08f * cosf(4.0f * (float)M_PI * (float)i / (float)(numTaps - 1));
  return h * w * (float)interp;
}

static void poly_resampler_init(poly_resampler_t* r, float* phases, int interpFactor, int decimFactor) {
  int max_id = interpFactor > decimFactor ? interpFactor : decimFactor;
  float cutoffNorm = 1.0f / (float)max_id;
  int numTaps = interpFactor * RES_TAPS_PER_PHASE;
  r->interpFactor = interpFactor;
  r->decimFactor = decimFactor;
  r->phases = phases;
  for (int p = 0; p < interpFactor; p++) {
    for (int t = 0; t < RES_TAPS_PER_PHASE; t++) {
      phases[p * RES_TAPS_PER_PHASE + t] = fir_tap(t * interpFactor + p, numTaps, cutoffNorm, interpFactor);
    }
  }
  memset(r->buffer, 0, sizeof(r->buffer));
  r->bufIdx = 0; r->outPhase = 0;
}

static int poly_resampler_process(poly_resampler_t* r, float sample, float* out, int max_out) {
  int n = 0;
  const int len = RES_TAPS_PER_PHASE;
  const int pos = r->bufIdx;
  r->buffer[pos] = sample;
  r->buffer[pos + len] = sample;
  r->bufIdx = (pos + 1) % len;
  const float* newest = r->buffer + pos + len;
  while (r->outPhase < r->interpFactor) {
    const float* ph = r->phases + r->outPhase * RES_TAPS_PER_PHASE;
    float acc = 0.0f;
    for (int t = 0; t < len; t++) acc += newest[-t] * ph[t];
    if (n < max_out) out[n++] = acc;
    r->outPhase += r->decimFactor;
  }
  r->outPhase -= r->interpFactor;
  return n;
}

static inline bool decim_process(cf_t s, cf_t* out) {
  const int M = DECIM_FACTOR, T = DECIM_TAPS / DECIM_FACTOR;
  cf_t acc = {0.0f, 0.0f};
  decimBuf[decimBufIdx] = s;
  decimBufIdx = (decimBufIdx + 1) % DECIM_TAPS;
  if (++decimCount % M != 0) return false;
  for (int p = 0; p < M; p++) {
    int startIdx = decimBufIdx - M + p;
    if (startIdx < 0) startIdx += DECIM_TAPS;
    for (int t = 0; t < T; t++) {
      int idx = startIdx - t * M;
      while (idx < 0) idx += DECIM_TAPS;
      acc.re += decimBuf[idx].re * decimPhase[p][t];
      acc.im += decimBuf[idx].im * decimPhase[p][t];
    }
  }
  *out = acc;
  return true;
}

void fwdsp_rx_reset() {
  memset(decimBuf, 0, sizeof(decimBuf));
  decimBufIdx = 0; decimCount = 0; dcAvgI = 0.0f; dcAvgQ = 0.0f;
  fmPrev = {1.0f, 0.0f};
  bbDc.avgCnt = (float)FWDSP_BB_DC_AVG; bbDc.movingAvg = 0.0f;
  memset(rxRes.buffer, 0, sizeof(rxRes.buffer)); rxRes.bufIdx = 0; rxRes.outPhase = 0;
}

void fwdsp_tx_reset() {
  memset(txRes.buffer, 0, sizeof(txRes.buffer)); txRes.bufIdx = 0; txRes.outPhase = 0;
  txPhase = 0.0f;
}

void fwdsp_init() {
  for (int p = 0; p < DECIM_FACTOR; p++) {
    for (int t = 0; t < DECIM_TAPS / DECIM_FACTOR; t++) {
      decimPhase[p][t] = fir_tap(t * DECIM_FACTOR + p, DECIM_TAPS, 12500.0f / NOMINAL_RATE, 1);
    }
  }
  poly_resampler_init(&rxRes, rxPhases, RX_INTERP, RX_DECIM);
  poly_resampler_init(&txRes, txPhases, TX_INTERP, TX_DECIM);
  sincos_init();
  fwdsp_rx_reset();
  fwdsp_tx_reset();
}

// ============================================================================
// 5. M17 BASEBAND RRC FILTER, SYNC, FEC (VOICE + PACKET) & CALLSIGN ENCODER
// ============================================================================
#define M17_RRC_TAPS 41
static float m17Rrc[M17_RRC_TAPS];
static float rxRrcHist[2 * M17_RRC_TAPS];
static int   rxRrcPos = 0;
static float txRrcHist[2 * M17_RRC_TAPS];
static int   txRrcPos = 0;

// M17 Syncwords (8 symbols = 16 bits):
// LSF    = 0x55F7 (+3,+3,+3,+3,-3,-3,+3,-3)
// Stream = 0xFF5D (-3,-3,-3,-3,+3,+3,-3,+3)
// Packet = 0x75FF (+3,-3,+3,+3,-3,-3,-3,-3)
static const int8_t M17_SYNC_LSF[8] = { +3, +3, +3, +3, -3, -3, +3, -3 };
static const int8_t M17_SYNC_STR[8] = { -3, -3, -3, -3, +3, +3, -3, +3 };
static const int8_t M17_SYNC_PKT[8] = { +3, -3, +3, +3, -3, -3, -3, -3 };
static const int8_t M17_DIBIT_TO_SYM[4] = { +1, +3, -1, -3 };

static const uint8_t M17_SCRAMBLER[46] = {
  0xD6, 0xB5, 0xE2, 0x30, 0x82, 0xFF, 0x84, 0x62, 0xBA, 0x4E, 0x96, 0x90,
  0xD8, 0x98, 0xDD, 0x5D, 0x0C, 0xC8, 0x52, 0x43, 0x91, 0x1D, 0xF8, 0x6E,
  0x68, 0x2F, 0x35, 0xDA, 0x14, 0xEA, 0xCD, 0x76, 0x19, 0x8D, 0xD5, 0x80,
  0xD1, 0x33, 0x87, 0x13, 0x57, 0x18, 0x2D, 0x29, 0x78, 0xC3
};

// M17 puncture pattern P1 (61 entries, 46 ones): [1, M x 15], M = [1 0 1 1]. Applied repeatedly (8 x 61 = 488 bits).
static inline bool m17_p1_keep(int i) {
  int k = i % 61;
  return (k == 0) ? true : ((k - 1) & 3) != 1;
}

// M17 puncture pattern P3 (period 8: [1, 1, 1, 1, 1, 1, 1, 0] -> 7/8 rate, 420 -> 368 bits)
static inline bool m17_p3_keep(int i) {
  return (i & 7) != 7;
}

static float m17TxDevHz = 357.8f;

void m17_init_rrc() {
  const float alpha = 0.5f;
  const float sps = 5.0f;
  const int mid = (M17_RRC_TAPS - 1) / 2;
  float sumSq = 0.0f;
  for (int i = 0; i < M17_RRC_TAPS; i++) {
    float t = (float)(i - mid) / sps;
    float h;
    if (fabsf(t) < 1e-6f) {
      h = 1.0f - alpha + (4.0f * alpha / (float)M_PI);
    } else if (fabsf(fabsf(t) - 1.0f / (4.0f * alpha)) < 1e-5f) {
      h = (alpha / sqrtf(2.0f)) * ((1.0f + 2.0f / (float)M_PI) * sinf((float)M_PI / (4.0f * alpha)) +
                                   (1.0f - 2.0f / (float)M_PI) * cosf((float)M_PI / (4.0f * alpha)));
    } else {
      float num = sinf((float)M_PI * t * (1.0f - alpha)) + 4.0f * alpha * t * cosf((float)M_PI * t * (1.0f + alpha));
      float den = (float)M_PI * t * (1.0f - 16.0f * alpha * alpha * t * t);
      h = num / den;
    }
    m17Rrc[i] = h;
    sumSq += h * h;
  }
  float norm = 1.0f / sqrtf(sumSq);
  float sum = 0.0f;
  for (int i = 0; i < M17_RRC_TAPS; i++) {
    m17Rrc[i] *= norm;
    sum += m17Rrc[i];
  }
  m17TxDevHz = 800.0f / sum;
}
uint16_t m17_crc(const uint8_t* data, size_t len) {
  uint16_t crc = 0xFFFF;
  for (size_t i = 0; i < len; i++) {
    crc ^= (uint16_t)data[i] << 8;
    for (int b = 0; b < 8; b++) {
      crc = (crc & 0x8000) ? ((crc << 1) ^ 0x5935) : (crc << 1);
    }
  }
  return crc;
}
void m17_encode_callsign(const char* call, uint8_t out[6]) {
  static const char map[] = " ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-/.";
  uint64_t encoded = 0;
  int len = strlen(call);
  if (len > 9) len = 9;
  for (int i = len - 1; i >= 0; i--) {
    char c = toupper((unsigned char)call[i]);
    const char* p = strchr(map, c);
    uint64_t idx = p ? (uint64_t)(p - map) : 0;
    encoded = encoded * 40ULL + idx;
  }
  for (int i = 5; i >= 0; i--) {
    out[i] = (uint8_t)(encoded & 0xFFULL);
    encoded >>= 8;
  }
}
void m17_decode_callsign(const uint8_t in[6], char out[10]) {
  static const char map[] = " ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-/.";
  uint64_t val = 0;
  for (int i = 0; i < 6; i++) val = (val << 8) | in[i];
  if (val == 0xFFFFFFFFFFFFULL) {
    strcpy(out, "ALL");
    return;
  }
  int pos = 0;
  while (val > 0 && pos < 9) {
    out[pos++] = map[val % 40ULL];
    val /= 40ULL;
  }
  out[pos] = '\0';
}
uint32_t m17_golay24_encode(uint16_t data12) {
  uint32_t d = data12 & 0x0FFFU;
  uint32_t rem = d << 11;
  const uint32_t poly = 0xC75U;
  for (int i = 11; i >= 0; i--) {
    if (rem & (1UL << (i + 11))) rem ^= (poly << i);
  }
  uint32_t cw23 = (d << 11) | (rem & 0x07FFU);
  uint8_t parity = __builtin_popcount(cw23) & 1U;
  return (cw23 << 1) | parity;
}
size_t m17_conv_encode(const uint8_t* bits, size_t nBits, uint8_t* outBits) {
  uint8_t shift = 0;
  size_t outIdx = 0;
  for (size_t i = 0; i < nBits + 4; i++) {
    uint8_t b = (i < nBits) ? bits[i] : 0;
    shift = ((shift << 1) | b) & 0x1F;
    outBits[outIdx++] = __builtin_parity(shift & 0x19);
    outBits[outIdx++] = __builtin_parity(shift & 0x17);
  }
  return outIdx;
}
static void m17_interleave_and_map(const uint8_t coded368[368], int8_t symOut[192]) {
  uint8_t interleaved[368];
  for (int i = 0; i < 368; i++) {
    int pi = (45 * i + 92 * i * i) % 368;
    uint8_t scr = (M17_SCRAMBLER[i >> 3] >> (7 - (i & 7))) & 1;
    interleaved[i] = coded368[pi] ^ scr;
  }
  for (int i = 0; i < 184; i++) {
    uint8_t dibit = (interleaved[2 * i] << 1) | interleaved[2 * i + 1];
    symOut[8 + i] = M17_DIBIT_TO_SYM[dibit];
  }
}
// Build 192 symbols for one 40 ms M17 Stream or LSF frame
void m17_build_rf_symbols(const uint8_t lich6[6], const uint8_t payload18[18], bool isLsf, int8_t symOut[192]) {
  for (int i = 0; i < 8; i++) symOut[i] = isLsf ? M17_SYNC_LSF[i] : M17_SYNC_STR[i];
  uint8_t coded368[368];
  memset(coded368, 0, sizeof(coded368));
  if (isLsf) {
    uint8_t inBits[240];
    for (int i = 0; i < 240; i++) inBits[i] = (payload18[i >> 3] >> (7 - (i & 7))) & 1;
    uint8_t raw488[488];
    m17_conv_encode(inBits, 240, raw488);
    int cIdx = 0;
    for (int i = 0; i < 488 && cIdx < 368; i++) {
      if (m17_p1_keep(i)) coded368[cIdx++] = raw488[i];
    }
  } else {
    uint16_t w0 = ((uint16_t)lich6[0] << 4) | (lich6[1] >> 4);
    uint16_t w1 = (((uint16_t)lich6[1] & 0x0F) << 8) | lich6[2];
    uint16_t w2 = ((uint16_t)lich6[3] << 4) | (lich6[4] >> 4);
    uint16_t w3 = (((uint16_t)lich6[4] & 0x0F) << 8) | lich6[5];
    uint32_t g[4] = { m17_golay24_encode(w0), m17_golay24_encode(w1), m17_golay24_encode(w2), m17_golay24_encode(w3) };
    int cIdx = 0;
    for (int k = 0; k < 4; k++) {
      for (int b = 23; b >= 0; b--) coded368[cIdx++] = (g[k] >> b) & 1;
    }
    uint8_t inBits[144];
    for (int i = 0; i < 144; i++) inBits[i] = (payload18[i >> 3] >> (7 - (i & 7))) & 1;
    uint8_t raw296[296];
    m17_conv_encode(inBits, 144, raw296);
    for (int i = 0; i < 296 && cIdx < 368; i++) {
      if ((i % 12) != 11) coded368[cIdx++] = raw296[i];
    }
  }
  m17_interleave_and_map(coded368, symOut);
}
// Build 192 symbols for one 40 ms M17 Packet RF frame (25 payload bytes + 1 EOF/counter byte)
void m17_build_packet_symbols(const uint8_t chunk25[25], bool isLast, uint8_t countOrFn, int8_t symOut[192]) {
  for (int i = 0; i < 8; i++) symOut[i] = M17_SYNC_PKT[i];
  uint8_t frame26[26];
  memcpy(frame26, chunk25, 25);
  frame26[25] = (uint8_t)((isLast ? 0x80U : 0x00U) | ((countOrFn & 0x1FU) << 2));
  uint8_t inBits[206];
  for (int i = 0; i < 206; i++) inBits[i] = (frame26[i >> 3] >> (7 - (i & 7))) & 1;
  uint8_t raw420[420];
  m17_conv_encode(inBits, 206, raw420);
  uint8_t coded368[368];
  memset(coded368, 0, sizeof(coded368));
  int cIdx = 0;
  for (int i = 0; i < 420 && cIdx < 368; i++) {
    if (m17_p3_keep(i)) coded368[cIdx++] = raw420[i];
  }
  m17_interleave_and_map(coded368, symOut);
}
// ============================================================================
// 6. M17 RX DEMODULATOR, VITERBI DECODER & SYMBOL SLICERS (STREAM + PACKET)
// ============================================================================
// How far the last decoded frame was from a real one, per bit: 0 = perfect.  Noise that happened to look like a syncword
// is far away; this is what tells them apart.
static float m17FrameDist = 0.0f;

void m17_viterbi_decode(const int16_t* softBits, size_t nPairs, uint8_t* outBytes) {
  static const uint8_t poly1 = 0x19, poly2 = 0x17;
  int32_t pm[16];
  uint8_t history[248][16];
  for (int s = 0; s < 16; s++) pm[s] = (s == 0) ? 0 : 1000000;
  if (nPairs > 248) nPairs = 248;
  for (size_t t = 0; t < nPairs; t++) {
    int32_t nextPm[16];
    int16_t r0 = softBits[2 * t];
    int16_t r1 = softBits[2 * t + 1];
    for (int ns = 0; ns < 16; ns++) {
      uint8_t inBit = ns & 1;
      int32_t bestCost = 100000000;
      uint8_t bestPrev = 0;
      for (int b = 0; b < 2; b++) {
        uint8_t ps = (uint8_t)((b << 3) | (ns >> 1));
        uint8_t reg = (uint8_t)((ps << 1) | inBit);
        int16_t e0 = __builtin_parity(reg & poly1) ? 127 : -127;
        int16_t e1 = __builtin_parity(reg & poly2) ? 127 : -127;
        int32_t dist = abs((int32_t)r0 - e0) + abs((int32_t)r1 - e1);
        int32_t cost = pm[ps] + dist;
        if (cost < bestCost) {
          bestCost = cost;
          bestPrev = ps;
        }
      }
      nextPm[ns] = bestCost;
      history[t][ns] = bestPrev;
    }
    memcpy(pm, nextPm, sizeof(pm));
  }
  int used = 0;                 // the bits that were left out on the air are 0 and count 127 whatever was sent
  for (size_t i = 0; i < 2 * nPairs; i++) {
    if (softBits[i] != 0) used++;
  }
  m17FrameDist = used > 0 ? ((float)pm[0] - 127.0f * (float)(2 * (int)nPairs - used)) / (127.0f * (float)used) : 9.0f;
  uint8_t st = 0;
  size_t nDataBits = (nPairs >= 4) ? (nPairs - 4) : 0;
  memset(outBytes, 0, (nDataBits + 7) / 8);
  for (int t = (int)nPairs - 1; t >= 0; t--) {
    uint8_t bit = st & 1;
    if (t < (int)nDataBits && bit) {
      outBytes[t >> 3] |= (uint8_t)(1U << (7 - (t & 7)));
    }
    st = history[t][st];
  }
}
// Large buffers go to the PSRAM if it is switched on (Tools menu, PSRAM: "OPI PSRAM"), else to the internal memory.
// 'spare' is what must be left of the internal memory; 0 = needed in any case.
static void* bigAlloc(size_t bytes, size_t spare)
{
    void* p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    if (p == NULL && heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) > bytes + spare)
    {
        p = heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (p != NULL)
    {
        memset(p, 0, bytes);
    }
    return p;
}

extern uint8_t activeLsf28[28];
extern char lastHeardCall[12];
static bool lichLsfReady = false;
static uint8_t lichBuf30[30];
static uint8_t lichMask = 0;
// the code is linear: the word of 12 bits is the XOR of the words of its two halves
static uint32_t golayLo[64], golayHi[64];
static bool golayInited = false;
void m17_init_golay() {
  if (golayInited) return;
  for (uint16_t d = 0; d < 64; d++) {
    golayLo[d] = m17_golay24_encode(d);
    golayHi[d] = m17_golay24_encode((uint16_t)(d << 6));
  }
  golayInited = true;
}
static inline uint32_t m17_golay24_word(uint32_t d) { return golayLo[d & 63U] ^ golayHi[(d >> 6) & 63U]; }
// Syndrome -> error pattern (up to 3 bit errors) for the extended Golay(24,12) code.
// syndrome(word) = parity bits of the word XOR the parity bits re-computed from its data bits.
static uint32_t* golayErr = NULL;             // 4096 entries
static bool golayErrInited = false;

static void m17_init_golay_syndromes() {
  if (golayErrInited) return;
  if (golayErr == NULL) golayErr = (uint32_t*)bigAlloc(4096 * sizeof(uint32_t), 0);
  if (golayErr == NULL) return;
  if (!golayInited) m17_init_golay();
  memset(golayErr, 0, 4096 * sizeof(uint32_t));
  for (int a = -1; a < 24; a++) {
    for (int b = (a < 0 ? -1 : a + 1); b < 24; b++) {
      for (int c = (b < 0 ? -1 : b + 1); c < 24; c++) {
        uint32_t e = 0;
        if (a >= 0) e |= 1UL << a;
        if (b >= 0) e |= 1UL << b;
        if (c >= 0) e |= 1UL << c;
        uint16_t syn = (uint16_t)(((m17_golay24_word(e >> 12) ^ e) & 0xFFF));
        golayErr[syn] = e;
      }
    }
  }
  golayErrInited = true;
}

// Hard decode of a 24-bit word (bit 23 = first transmitted). Returns the 12 data bits and sets *ok
// to false when the word has more than 3 errors (the extended code detects 4).
static inline uint16_t m17_golay24_hard(uint32_t w, bool* ok) {
  uint16_t syn = (uint16_t)(((m17_golay24_word(w >> 12) ^ w) & 0xFFF));
  uint32_t e = golayErr[syn];
  *ok = (syn == 0) || (e != 0);
  return (uint16_t)(((w ^ e) >> 12) & 0xFFF);
}

// Soft-decision decoder: Chase-2 over the 4 least reliable bits (16 hard decodes instead of 4096
// correlations).  Same result as the full search except in rare heavily damaged words.
uint16_t m17_golay24_soft_decode_fast(const int16_t* soft24) {
  if (!golayErrInited) m17_init_golay_syndromes();
  if (golayErr == NULL) return 0;
  uint32_t hard = 0;
  int idx[4] = { 0, 1, 2, 3 };
  int mag[4];
  for (int b = 0; b < 24; b++) if (soft24[b] > 0) hard |= 1UL << (23 - b);
  // find the 4 smallest |soft|
  for (int k = 0; k < 4; k++) mag[k] = 1 << 30;
  for (int b = 0; b < 24; b++) {
    int m = soft24[b] < 0 ? -soft24[b] : soft24[b];
    int worst = 0;
    for (int k = 1; k < 4; k++) if (mag[k] > mag[worst]) worst = k;
    if (m < mag[worst]) { mag[worst] = m; idx[worst] = b; }
  }
  uint16_t bestData = (uint16_t)((hard >> 12) & 0xFFF);
  int32_t bestScore = -(1 << 30);
  for (int pat = 0; pat < 16; pat++) {
    uint32_t w = hard;
    for (int k = 0; k < 4; k++) if (pat & (1 << k)) w ^= 1UL << (23 - idx[k]);
    bool ok;
    uint16_t d = m17_golay24_hard(w, &ok);
    if (!ok) continue;
    uint32_t cw = m17_golay24_word(d);
    int32_t score = 0;
    for (int b = 0; b < 24; b++) score += ((cw >> (23 - b)) & 1U) ? soft24[b] : -soft24[b];
    if (score > bestScore) { bestScore = score; bestData = d; }
  }
  return bestData;
}

bool m17_lich_decode_chunk(const int16_t* deint96, uint8_t* outLsf28, char* outSrcCall) {
  uint16_t w0 = m17_golay24_soft_decode_fast(deint96);
  uint16_t w1 = m17_golay24_soft_decode_fast(deint96 + 24);
  uint16_t w2 = m17_golay24_soft_decode_fast(deint96 + 48);
  uint16_t w3 = m17_golay24_soft_decode_fast(deint96 + 72);
  uint8_t c[6];
  c[0] = (uint8_t)(w0 >> 4);
  c[1] = (uint8_t)(((w0 & 0x0F) << 4) | (w1 >> 8));
  c[2] = (uint8_t)(w1 & 0xFF);
  c[3] = (uint8_t)(w2 >> 4);
  c[4] = (uint8_t)(((w2 & 0x0F) << 4) | (w3 >> 8));
  c[5] = (uint8_t)(w3 & 0xFF);
  uint8_t chunkIdx = (c[5] >> 5) & 0x07U;
  if (chunkIdx < 6) {
    memcpy(lichBuf30 + chunkIdx * 5, c, 5);
    lichMask |= (1U << chunkIdx);
    if (lichMask == 0x3F) {
      uint16_t calcCrc = m17_crc(lichBuf30, 28);
      uint16_t rxCrc   = ((uint16_t)lichBuf30[28] << 8) | lichBuf30[29];
      m17_decode_callsign(lichBuf30 + 6, outSrcCall);
      if (calcCrc == rxCrc) {
        memcpy(outLsf28, lichBuf30, 28);
        return true;
      } else {
        lichMask = 0;
      }
    }
  }
  return false;
}
static void m17_slice_and_deinterleave(const float* syms184, float symScale, int16_t deint368[368]) {
  int16_t soft368[368];
  for (int i = 0; i < 184; i++) {
    float s = syms184[i] * symScale;
    soft368[2 * i]     = (int16_t)constrain(-s * 64.0f, -127.0f, 127.0f);
    soft368[2 * i + 1] = (int16_t)constrain((fabsf(s) - 2.0f) * 127.0f, -127.0f, 127.0f);
  }
  for (int i = 0; i < 368; i++) {
    int pi = (45 * i + 92 * i * i) % 368;
    uint8_t scr = (M17_SCRAMBLER[i >> 3] >> (7 - (i & 7))) & 1;
    deint368[pi] = scr ? -soft368[i] : soft368[i];
  }
}
bool m17_decode_stream_symbols(const float* syms184, float symScale, uint8_t* outPayload18) {
  int16_t deint[368];
  m17_slice_and_deinterleave(syms184, symScale, deint);
  char rxCall[10];
  if (m17_lich_decode_chunk(deint, activeLsf28, rxCall)) {
    lichLsfReady = true;
    if (strcmp(lastHeardCall, rxCall) != 0) {
      strlcpy(lastHeardCall, rxCall, sizeof(lastHeardCall));
      Serial.printf("[RF RX] LICH Callsign Decoded: %s (CRC OK)\n", rxCall);
    }
  }
  int16_t depunc[296];
  int srcIdx = 96;
  for (int i = 0; i < 296; i++) {
    depunc[i] = ((i % 12) == 11) ? 0 : ((srcIdx < 368) ? deint[srcIdx++] : 0);
  }
  m17_viterbi_decode(depunc, 148, outPayload18);
  return true;
}
bool m17_decode_packet_symbols(const float* syms184, float symScale, uint8_t outFrame26[26]) {
  int16_t deint[368], depunc[420];
  m17_slice_and_deinterleave(syms184, symScale, deint);
  int srcIdx = 0;
  for (int i = 0; i < 420; i++) {
    depunc[i] = m17_p3_keep(i) ? ((srcIdx < 368) ? deint[srcIdx++] : 0) : 0;
  }
  m17_viterbi_decode(depunc, 210, outFrame26);
  return true;
}
#pragma GCC pop_options
// ============================================================================
// 7. HOTSPOT CONFIGURATION, WIFI, WEB UI & UDP REFLECTOR STATE
// ============================================================================
Preferences prefs;
WebServer server(80);
WiFiUDP udp;

struct HotspotConfig {
  char     wifiSsid[32];
  char     wifiPass[64];
  char     callsign[10];
  char     refHost[64];
  uint16_t refPort;
  char     module;
  uint32_t rxFreqHz;
  uint32_t txFreqHz;
  int32_t  freqCorrHz;   // reference error of this board: added to the RX and TX frequency
  bool     hostAuto;     // the lists of reflectors are kept up to date
  bool     refLink;      // the M17 link is wanted (Link / Unlink on the web page, kept over a restart)
  bool     dsLink;       // the same for D-STAR
  int8_t   txPowerDb;    // transmit power against the usual setting, see txGainStep[]
  uint8_t  lnaGainDb;    // 12 x the SX1255 LNA code (12 = highest gain .. 72 = 48 dB less)
  bool     agcEn;
  bool     rxInvert;
  bool     txInvert;
  bool     dsEn;
  char     dsHost[64];
  uint16_t dsPort;
  char     dsName[9];
  char     dsRefMod;
  char     dsLocMod;
  uint8_t  dsProt;       // 0 = from the reflector name, else 1 + DslProto
  bool     dsRoute;      // callsign routing
  bool     m17En;
  uint8_t  hangSec;      // the hotspot stays on a mode for this long after a call from the radio
  DvConfig dv;           // YSF, NXDN, P25 and DMR (dv_modes.h)
  char     dsIrcHost[64];
};

static HotspotConfig hsCfg;
static HotspotConfig cfgNew;                   // what the preferences hold; becomes hsCfg when it is applied
static portMUX_TYPE cfgMux = portMUX_INITIALIZER_UNLOCKED;
// set by the loop, done by the DSP task between two blocks while the transmitter is off
static volatile bool applyRadio = false;       // frequency, correction, receive gain
static volatile bool applyCall = false;        // callsign used in M17 link setup frames
static volatile bool applyDstar = false;       // D-STAR was switched on or off

// ---- one mode at a time: the mode of the last call keeps the hotspot for a while, so that a call of another network does
//      not come in between while the radio is still on this mode
#define MODE_M17          DV_COUNT              // 0 .. DV_COUNT - 1 are the modes of dv_modes.h
#define MODE_DSTAR        (DV_COUNT + 1)
#define NET_HANG_MS       3000U
static portMUX_TYPE holdMux = portMUX_INITIALIZER_UNLOCKED;
static volatile int holdMode = -1;
static volatile uint32_t holdUntil = 0;

// rf: a call from the radio, which always wins.  False: another mode has the hotspot now.
static bool modeClaim(int mode, bool rf)
{
    const uint32_t now = millis();
    const uint32_t until = now + (rf ? hsCfg.hangSec * 1000U : NET_HANG_MS);
    bool ok;

    portENTER_CRITICAL(&holdMux);
    const bool held = holdMode >= 0 && (int32_t)(now - holdUntil) < 0;

    ok = rf || !held || holdMode == mode;
    if (ok)
    {
        if (!held || holdMode != mode || (int32_t)(until - holdUntil) > 0)
        {
            holdUntil = until;
        }
        holdMode = mode;
    }
    portEXIT_CRITICAL(&holdMux);
    return ok;
}

static IPAddress refIp;
static bool refResolved = false;
static bool refConnected = false;
static uint32_t lastPingMs = 0;
static uint32_t lastConnAttemptMs = 0;
static uint32_t refRetryMs = 5000;          // time to the next connect request
static unsigned int refTries = 0;           // requests since the last answer
static char refWhy[96] = "starting";        // why there is no link, for the web page

// Voice Stream RF <-> UDP Queues (54 bytes: "M17 " + 2B SID + 28B LSF + 18B Payload + 2B CRC)
#define M17_UDP_PKT_LEN 54
#define QUEUE_SLOTS     16

static uint8_t netToRfQueue[QUEUE_SLOTS][M17_UDP_PKT_LEN];
static volatile uint8_t netToRfHead = 0, netToRfTail = 0;

static uint8_t rfToNetQueue[QUEUE_SLOTS][M17_UDP_PKT_LEN];
static volatile uint8_t rfToNetHead = 0, rfToNetTail = 0;

// Packet Mode RF <-> UDP Buffers ("M17P" + 30B LSF+CRC + up to 825B Packet Payload+CRC = 859 bytes max)
#define M17P_MAX_PAYLOAD 825
#define M17P_MAX_UDP_LEN (4 + 30 + M17P_MAX_PAYLOAD)

static uint8_t rfPktUdpOut[M17P_MAX_UDP_LEN];
static volatile uint16_t rfPktUdpOutLen = 0;

static uint8_t netPktUdpIn[M17P_MAX_UDP_LEN];
static volatile uint16_t netPktUdpInLen = 0;

uint8_t activeLsf28[28];
uint16_t activeStreamId = 0;
uint16_t rxFrameNum = 0;
bool rfRxActive = false;
uint32_t lastRfSyncMs = 0;
char lastHeardCall[12] = "None";

// ============================================================================
// 8. SX1255 HARDWARE DRIVER & I2S SETUP
// ============================================================================
static i2s_chan_handle_t tx_chan = NULL;
static i2s_chan_handle_t rx_chan = NULL;
static volatile bool radioReady = false;
static volatile bool i2sRunning = false;
static volatile bool radioKeyed = false;
static volatile bool reconfigRequested = false;

static void sx_wr(uint8_t addr, uint8_t val) {
  digitalWrite(PIN_SPI_CS, LOW);
  delayMicroseconds(2);
  SPI.transfer(addr | 0x80U);
  SPI.transfer(val);
  delayMicroseconds(2);
  digitalWrite(PIN_SPI_CS, HIGH);
}

static uint8_t sx_rd(uint8_t addr) {
  digitalWrite(PIN_SPI_CS, LOW);
  delayMicroseconds(2);
  SPI.transfer(addr & 0x7FU);
  uint8_t val = SPI.transfer(0x00);
  delayMicroseconds(2);
  digitalWrite(PIN_SPI_CS, HIGH);
  return val;
}

static void sx_write_freq(uint8_t regMsb, uint32_t hz) {
  uint32_t v = (uint32_t)((double)hz * 1048576.0 / CLK_FREQ_HZ + 0.5);
  sx_wr(regMsb,     (uint8_t)(v >> 16));
  sx_wr(regMsb + 1, (uint8_t)(v >> 8));
  sx_wr(regMsb + 2, (uint8_t)v);
}

// ---- Transmit power
//
// Register 0x08: bits 4..6 the gain of the DAC (3 dB steps), bits 0..3 the gain of the mixer (2 dB steps).  The usual
// setting of this sketch is 0x0D; the chip itself starts with 0x2E.  Above that it comes close to its limit, about +5 dBm.
typedef struct
{
    int8_t  db;             // against the usual setting
    uint8_t reg;
} TxGainStep;

static const TxGainStep txGainStep[] = { { 11, 0x3E }, { 8, 0x2E }, { 6, 0x2D }, { 3, 0x1D }, { 0, 0x0D }, { -4, 0x0B },
                                         { -8, 0x09 }, { -12, 0x07 }, { -16, 0x05 }, { -20, 0x03 } };
#define TX_GAIN_STEPS     (sizeof(txGainStep) / sizeof(txGainStep[0]))

// Index of the step that is not above the wanted one
static size_t txGainFor(int db)
{
    size_t i = 0;

    while (i + 1 < TX_GAIN_STEPS && txGainStep[i].db > db)
    {
        i++;
    }
    return i;
}

static void sx_write_tx_power(void)
{
    const TxGainStep* g = &txGainStep[txGainFor(hsCfg.txPowerDb)];

    sx_wr(REG_TX_DAC_GAIN, g->reg);
    Serial.printf("[SX1255] TX power %+d dB (register 0x%02X)\n", g->db, sx_rd(REG_TX_DAC_GAIN));
}

static void sx_set_tx(bool txOn) {
  if (txOn == radioKeyed) return;
  if (txOn) {
    sx_write_freq(REG_TX_FREQ_MSB, hsCfg.txFreqHz + hsCfg.freqCorrHz);
    sx_wr(REG_CONTROL, MODE_REF_ENABLE | MODE_RX_ENABLE | MODE_TX_BITS);
    delay(15);
    sx_wr(REG_CONTROL, MODE_REF_ENABLE | MODE_RX_ENABLE);
    delay(15);
    sx_wr(REG_CONTROL, MODE_REF_ENABLE | MODE_RX_ENABLE | MODE_TX_BITS);
    delay(40);
    fwdsp_tx_reset();
    radioKeyed = true;
    heardKeyed(millis());
  } else {
    sx_wr(REG_CONTROL, MODE_REF_ENABLE | MODE_RX_ENABLE);
    fwdsp_tx_reset();
    radioKeyed = false;
    heardEnd(true, millis());
  }
}

// ---- Receive gain
//
// SX1255 LNA codes: 1 = highest gain, 2..6 = 6, 12, 24, 36, 48 dB less.  A radio next to the hotspot overloads the receiver at the
// normal setting: I and Q clip, which bends the phase four times per turn.  M17 survives that, a D-STAR header does not.
// The gain goes down a step at a time while the signal is strong or clipped, and back up when no carrier was heard for 10 s.
#define AGC_STRONG       0.01f      // power (full scale = 1) that is more than is needed: -20 dBFS
#define AGC_CLIP         0.08f      // 4th harmonic of the envelope, relative to the power, that means clipping
#define AGC_CARRIER      0.30f      // variance of the envelope squared: noise is 1, an FM carrier close to 0
#define AGC_HOLD_BLOCKS  2500U      // 10 s
#define AGC_MAX          64

static volatile uint8_t agcCode = 3;
static cf_t     agcBuf[AGC_MAX];
static int      agcCount = 0;
static float    agcClip = 0.0f;                 // smoothed clipping measure
static float    agcPeakPow = 0.0f, agcPeakClip = 0.0f;      // for the serial line
static uint32_t agcQuiet = 0, agcSettle = 0;

static uint8_t agcBaseCode(void)
{
    return (uint8_t)constrain(hsCfg.lnaGainDb / 12, 1, 6);
}

static int agcReductionDb(uint8_t code)
{
    static const uint8_t db[7] = { 0, 0, 6, 12, 24, 36, 48 };

    return db[code <= 6 ? code : 6];
}

static void agcSetCode(uint8_t code)
{
    agcCode = code;
    sx_wr(REG_RX_LNA_PGA, (uint8_t)((code << 5) | 0x01));
    agcClip = 0.0f;
    agcSettle = 2;
}

static inline void agcSample(cf_t d)
{
    if (agcCount < AGC_MAX)
    {
        agcBuf[agcCount++] = d;
    }
}

// Once per 4 ms block, in the DSP task
static void agcBlock(bool receiving)
{
    const int n = agcCount;
    float sum = 0.0f, sumSq = 0.0f, c4 = 0.0f, c4mean = 0.0f;

    agcCount = 0;
    if (!receiving || n < 16)
    {
        return;
    }
    if (agcSettle > 0)
    {
        agcSettle--;                            // the filters still hold samples from before the step
        return;
    }
    for (int i = 0; i < n; i++)
    {
        const float x = agcBuf[i].re * agcBuf[i].re, y = agcBuf[i].im * agcBuf[i].im;
        const float p = x + y;
        const float q = p > 1e-20f ? 1.0f - 8.0f * x * y / (p * p) : 0.0f;      // cos(4 * phase)

        sum += p;
        sumSq += p * p;
        c4 += p * q;
        c4mean += q;
    }

    const float mean = sum / (float)n;

    if (mean < 1e-14f)
    {
        return;
    }

    const float var = sumSq / ((float)n * mean * mean) - 1.0f;
    const bool carrier = var < AGC_CARRIER;

    if (!carrier)
    {
        agcClip = 0.0f;
        if (++agcQuiet >= AGC_HOLD_BLOCKS)
        {
            agcQuiet = AGC_HOLD_BLOCKS;
            if (agcCode != agcBaseCode())
            {
                agcSetCode(agcBaseCode());
            }
        }
        return;
    }
    agcQuiet = 0;

    // clipping makes the envelope longest in the corners, where cos(4 * phase) is -1
    const float clip = -(c4 - mean * c4mean) / sum;

    agcClip += (clip - agcClip) * 0.25f;
    if (mean > agcPeakPow)
    {
        agcPeakPow = mean;
    }
    if (agcClip > agcPeakClip)
    {
        agcPeakClip = agcClip;
    }
    if (hsCfg.agcEn && agcCode < 6 && (mean > AGC_STRONG || agcClip > AGC_CLIP))
    {
        agcSetCode((uint8_t)(agcCode + 1));
    }
}

bool sx_init_radio() {
  if (i2sRunning) {
    i2s_channel_disable(tx_chan);
    i2s_channel_disable(rx_chan);
    i2sRunning = false;
  }
  radioReady = false;
  radioKeyed = false;

  digitalWrite(PIN_SX_RST, HIGH);
  delay(100);
  digitalWrite(PIN_SX_RST, LOW);
  delay(250);

  sx_wr(REG_RX_BW_FILTER, (uint8_t)((0x01 << 5) | (0x05 << 2) | 0x03));
  sx_wr(REG_TX_DAC_TAPS, 5);

  uint8_t ver = sx_rd(REG_VERSION);
  Serial.printf("[SX1255] Chip version = 0x%02X\n", ver);
  if (ver != CHIP_VERSION) return false;

  sx_wr(REG_I2S_RATE1, 0x2C);
  sx_wr(REG_I2S_RATE0, 0x22);

  sx_write_freq(REG_RX_FREQ_MSB, hsCfg.rxFreqHz + hsCfg.freqCorrHz);
  sx_write_freq(REG_TX_FREQ_MSB, hsCfg.txFreqHz + hsCfg.freqCorrHz);

  agcSetCode(agcBaseCode());
  sx_write_tx_power();
  sx_wr(REG_RX_PLL_BW, 0x06);
  sx_wr(REG_TX_FILTER_BW, 0x65);

  sx_wr(REG_CONTROL, MODE_REF_ENABLE);
  delay(20);
  sx_wr(REG_CONTROL, MODE_REF_ENABLE | MODE_RX_ENABLE);

  uint32_t t0 = millis();
  while (millis() - t0 < 500) {
    if ((sx_rd(REG_PLL_STATUS) & 0x02U) != 0) break;
    delay(10);
  }
  delay(200);

  fwdsp_rx_reset();
  fwdsp_tx_reset();
  uint32_t guard = 0;
  while (digitalRead(PIN_I2S_WS) != 0 && guard++ < 100000UL) {}
  guard = 0;
  while (digitalRead(PIN_I2S_WS) == 0 && guard++ < 100000UL) {}
  i2s_channel_enable(tx_chan);
  i2s_channel_enable(rx_chan);
  i2sRunning = true;
  radioReady = true;
  Serial.printf("[SX1255] Ready! RX=%lu Hz TX=%lu Hz (correction %+ld Hz)\n", (unsigned long)hsCfg.rxFreqHz,
                (unsigned long)hsCfg.txFreqHz, (long)hsCfg.freqCorrHz);
  return true;
}

void init_i2s() {
  i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_SLAVE);
  chan_cfg.dma_desc_num = 6;
  chan_cfg.dma_frame_num = FWDSP_BLOCK_IQ;
  chan_cfg.auto_clear = true;
  ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &tx_chan, &rx_chan));

  i2s_std_config_t std_cfg = {
    .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(FWDSP_IQ_RATE_HZ),
    .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
    .gpio_cfg = {
      .mclk = I2S_GPIO_UNUSED,
      .bclk = (gpio_num_t)PIN_I2S_BCLK,
      .ws   = (gpio_num_t)PIN_I2S_WS,
      .dout = (gpio_num_t)PIN_I2S_DOUT,
      .din  = (gpio_num_t)PIN_I2S_DIN,
      .invert_flags = { false, false, false },
    },
  };
  ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx_chan, &std_cfg));
  ESP_ERROR_CHECK(i2s_channel_init_std_mode(rx_chan, &std_cfg));
}

void recordHeard(const char* call, const char* dir, const char* mode);
#define DS_RX_COUNTS      834.0f    // baseband units from the discriminator -> counts (1 count = 1.923 Hz, OpenMT SAMPLE scale)

#if HS_DSTAR
// ============================================================================
// 8b. D-STAR (GMSK 4800 bit/s): STATE SHARED BETWEEN THE DSP TASK AND THE NETWORK CODE
//     The modem itself (dstar_modem.c) is the OpenMT Radio D-STAR modem; this is only the glue.
// ============================================================================

// On the air a D-STAR one is the HIGH frequency (seen from an IC-92AD, with M17 the right way round).
// The OpenMT modem makes a one the low level, so the signal is turned round before the FM modulator.
#define DS_TX_ONE_IS_HIGH 1
#define DS_TX_DEV_HZ      1200.0f   // nominal D-STAR deviation
#define DS_TX_SYNC_MS     250U      // bit sync before the header
#define DS_JITTER_MS      60U       // jitter buffer for the frames from the reflector
#define DS_TX_IDLE_MS     2000U     // no voice from the reflector for this long ends the transmission
#define DS_TX_MAX_MS      300000UL  // a transmission longer than this is cut

#define DS_EV_HEADER      1
#define DS_EV_FRAME       2         // seq = 0..20, bit 6 set on the last frame of a call
#define DS_EV_END         3
#define DS_EVQ            64

static DstarModem dsModem;
static DJitter    dsJb;
static volatile bool     dsTxActive = false;
static volatile float dsPeak = 0.0f;           // largest |sample| (counts) since the last status line
static volatile uint32_t dsRfCalls = 0, dsNetCalls = 0, dsTxDropped = 0, dsTxConcealed = 0;

// RF -> network: the DSP task produces, the loop consumes
static DsEvent dsRfQ[DS_EVQ];
static volatile uint8_t dsRfHead = 0, dsRfTail = 0;

// network -> RF: the loop produces, the DSP task consumes
static DsEvent dsNetQ[DS_EVQ];
static volatile uint8_t dsNetHead = 0, dsNetTail = 0;
static DstarHeader dsNetHdr;
static volatile bool dsNetHdrPending = false;
static volatile bool dsNetAbort = false;       // the link was closed: end the call that is being sent
static volatile bool dsNetReject = false;      // the DSP task could not start the call (busy)

static bool dsEvPush(DsEvent* q, volatile uint8_t* head, volatile uint8_t* tail, const DsEvent* e)
{
    uint8_t next = (uint8_t)((*head + 1U) % DS_EVQ);

    if (next == *tail)
    {
        return false;
    }
    q[*head] = *e;
    __sync_synchronize();
    *head = next;
    return true;
}

static bool dsEvPop(DsEvent* q, volatile uint8_t* head, volatile uint8_t* tail, DsEvent* e)
{
    if (*tail == *head)
    {
        return false;
    }
    *e = q[*tail];
    __sync_synchronize();
    *tail = (uint8_t)((*tail + 1U) % DS_EVQ);
    return true;
}

// "KD0OSS B": the callsign padded to 7 characters and the module letter
static void dsCall8(char out[9], const char* call, char module)
{
    size_t i = 0;

    // only the callsign itself: a suffix such as -9 or /P is refused by the reflectors
    for (; i < 7 && isalnum((unsigned char)call[i]); i++)
    {
        out[i] = (char)toupper((unsigned char)call[i]);
    }
    for (; i < 7; i++)
    {
        out[i] = ' ';
    }
    out[7] = module;
    out[8] = '\0';
}

static void dsTrim(char* dst, const char* src, size_t width)
{
    size_t n = width;

    while (n > 0 && src[n - 1] == ' ')
    {
        n--;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

// ---- echo test ----
//
// A call with UR = seven blanks and "E" is recorded and sent back to the radio.  It does not go to the reflector and
// needs neither a link nor WiFi.
#define DS_ECHO_FRAMES    1500      // 30 s
#define DS_ECHO_WAIT_MS   1000U     // from the end of the call to the answer
#define DS_ECHO_GIVE_UP   30000U    // the transmitter was not free for this long
#define DS_ECHO_QUEUE     8U        // frames kept ready for the modulator

typedef enum
{
    DS_ECHO_OFF = 0,
    DS_ECHO_RECORD,
    DS_ECHO_WAIT,
    DS_ECHO_PLAY
} DsEchoState;

static uint8_t  (*dsEchoBuf)[12] = NULL;       // DS_ECHO_FRAMES frames, taken at the first echo test
static volatile int dsEchoCount = 0;       // recorded by the receive task, played by the DSP task
static int      dsEchoPos = 0;
static volatile uint32_t dsEchoMs = 0;
static volatile int dsEchoState = DS_ECHO_OFF;

static bool dsIsEcho(const char* ur)
{
    char t[9];
    size_t n = 0;

    for (size_t i = 0; i < 8 && ur[i] != '\0'; i++)
    {
        if (ur[i] != ' ')
        {
            t[n++] = ur[i];
        }
    }
    t[n] = '\0';
    return strcmp(t, "E") == 0 || strcmp(t, "ECHO") == 0;
}

// Starts and feeds the answer.  Called once per 4 ms block; returns true while it owns the transmitter.
static bool dsEchoService(bool idle)
{
    if (dsEchoState == DS_ECHO_WAIT)
    {
        const uint32_t waited = millis() - dsEchoMs;

        if (waited < DS_ECHO_WAIT_MS)
        {
            return false;
        }
        if (!idle || dsModem.rxActive)
        {
            if (waited > DS_ECHO_GIVE_UP)
            {
                dsEchoState = DS_ECHO_OFF;
                Serial.println("[ECHO] The transmitter was busy, the recording is dropped");
            }
            return false;
        }

        DstarHeader h;
        char rpt1[9], rpt2[9], my[9];

        dsCall8(rpt1, hsCfg.callsign, hsCfg.dsLocMod);
        dsCall8(rpt2, hsCfg.callsign, 'G');
        dsCall8(my, hsCfg.callsign, ' ');
        dstarHeaderSet(&h, rpt2, rpt1, "CQCQCQ", my, "ECHO");
        Serial.printf("[ECHO] Playing %d frames (%.1f s)\n", dsEchoCount, (double)dsEchoCount * 0.02);
        dstarTxBegin(&dsModem, &h, DS_TX_SYNC_MS);
        dsEchoPos = 0;
        sx_set_tx(true);                        // blocks about 70 ms
        dsTxActive = true;                      // calls from the reflector are ignored now
        dsEchoState = DS_ECHO_PLAY;
    }
    if (dsEchoState != DS_ECHO_PLAY)
    {
        return false;
    }

    while (dsEchoPos < dsEchoCount && dstarTxQueued(&dsModem) < DS_ECHO_QUEUE)
    {
        if (!dstarTxPushFrame(&dsModem, dsEchoBuf[dsEchoPos]))
        {
            break;
        }
        dsEchoPos++;
        if (dsEchoPos == dsEchoCount)
        {
            dstarTxEnd(&dsModem);
        }
    }
    if (!dstarTxBusy(&dsModem))
    {
        Serial.println("[ECHO] Done");
        sx_set_tx(false);
        dsTxActive = false;
        dsEchoState = DS_ECHO_OFF;
        return false;
    }
    return true;
}

// ---- receiver callbacks (run in the receive task) ----
static void dsRfHeaderCb(void* ctx, const DstarHeader* h)
{
    DsEvent e;
    char rpt1[9], rpt2[9], my[10], ur[10];

    (void)ctx;
    memset(&e, 0, sizeof(e));
    e.type = DS_EV_HEADER;
    dsCall8(rpt1, hsCfg.callsign, hsCfg.dsLocMod);
    dsCall8(rpt2, hsCfg.dsName, hsCfg.dsRefMod);
    memcpy(e.data, h->flags, 3);
    memcpy(e.data + 3, rpt2, 8);
    memcpy(e.data + 11, rpt1, 8);
    memcpy(e.data + 19, h->ur, 8);
    memcpy(e.data + 27, h->my, 8);
    memcpy(e.data + 35, h->suffix, 4);
    dstarHeaderCrc(e.data);

    bool echo = dsIsEcho(h->ur);

    if (echo && dsEchoBuf == NULL)
    {
        dsEchoBuf = (uint8_t (*)[12])bigAlloc(DS_ECHO_FRAMES * 12U, 30000U);
        if (dsEchoBuf == NULL)
        {
            Serial.println("[ECHO] Not enough memory");
            echo = false;
        }
    }

    dsEchoState = echo ? DS_ECHO_RECORD : DS_ECHO_OFF;      // any new call replaces a recording that waits
    dsEchoCount = 0;
    if (!echo)
    {
        dsEvPush(dsRfQ, &dsRfHead, &dsRfTail, &e);
    }

    dsTrim(my, h->my, 8);
    dsTrim(ur, h->ur, 8);
    dsRfCalls++;
    modeClaim(MODE_DSTAR, true);
    recordHeard(my, echo ? "Echo test" : "RF -> Net", "D-STAR");
    lastRfSyncMs = millis();
    Serial.printf("[D-STAR RX] Header: MY=%s UR=%s RPT1=%.8s RPT2=%.8s offset=%+d Hz\n", my, ur, h->rpt1, h->rpt2,
                  (int)(dsModem.lockOffset * 1.923f));
}

static void dsRfFrameCb(void* ctx, unsigned int index, const uint8_t* frame)
{
    DsEvent e;

    (void)ctx;
    lastRfSyncMs = millis();
    modeClaim(MODE_DSTAR, true);
    if (dsEchoState == DS_ECHO_RECORD)
    {
        if (dsEchoCount < DS_ECHO_FRAMES)
        {
            memcpy(dsEchoBuf[dsEchoCount], frame, 12);
            dsEchoCount = dsEchoCount + 1;
        }
        return;
    }
    memset(&e, 0, sizeof(e));
    e.type = DS_EV_FRAME;
    e.seq = (uint8_t)(index % 21U);
    memcpy(e.data, frame, 12);
    dsEvPush(dsRfQ, &dsRfHead, &dsRfTail, &e);
}

static void dsRfEndCb(void* ctx, DstarEnd how)
{
    DsEvent e;

    (void)ctx;
    heardEnd(false, millis());
    Serial.printf("[D-STAR RX] End (%s)\n", how == DSTAR_END_NORMAL ? "end pattern" : "signal lost");
    if (dsEchoState == DS_ECHO_RECORD)
    {
        Serial.printf("[ECHO] Recorded %d frames (%.1f s)\n", dsEchoCount, (double)dsEchoCount * 0.02);
        dsEchoMs = millis();
        dsEchoState = dsEchoCount > 0 ? DS_ECHO_WAIT : DS_ECHO_OFF;
        return;
    }
    memset(&e, 0, sizeof(e));
    e.type = DS_EV_END;
    e.seq = (uint8_t)how;
    dsEvPush(dsRfQ, &dsRfHead, &dsRfTail, &e);
}

// ---- reflector -> RF transmit (DSP task) ----
static void dsEmitFrame(void* ctx, const uint8_t* frame, bool concealed)
{
    (void)ctx;
    if (!dstarTxPushFrame(&dsModem, frame))
    {
        dsTxDropped++;
    }
    if (concealed)
    {
        dsTxConcealed++;
    }
}

// Called once per 4 ms block.  'idle' says the transmitter is free for a new call.  Returns true while D-STAR
// owns the transmitter (the caller then takes the baseband from dstarTxSamples()).
static bool dsTxService(bool idle)
{
    static uint32_t startMs = 0;
    static uint32_t frameMs = 0;                // the last voice packet
    static bool endSent = false;

    if (!hsCfg.dsEn)
    {
        if (dsTxActive)                         // switched off during a call: release the transmitter
        {
            dsModem.txState = DSTAR_TX_IDLE;
            sx_set_tx(false);
            dsTxActive = false;
        }
        dsEchoState = DS_ECHO_OFF;
        dsNetHdrPending = false;
        return false;
    }

    if (dsEchoState == DS_ECHO_PLAY || (dsEchoState == DS_ECHO_WAIT && !dsTxActive && !dsNetHdrPending))
    {
        if (dsEchoService(idle))
        {
            return true;
        }
    }

    if (!dsTxActive)
    {
        if (!dsNetHdrPending)
        {
            return false;
        }
        if (!idle)
        {
            dsNetHdrPending = false;
            dsNetReject = true;                 // busy with M17: this call is not transmitted
            return false;
        }
        char my[10];

        dsTrim(my, dsNetHdr.my, 8);
        Serial.printf("[D-STAR TX] Keying up for %s\n", my);
        dstarTxBegin(&dsModem, &dsNetHdr, DS_TX_SYNC_MS);
        jbReset(&dsJb, DS_JITTER_MS);
        endSent = false;
        dsNetHdrPending = false;
        dsNetCalls++;
        recordHeard(my, "Net -> RF", "D-STAR");
        sx_set_tx(true);                        // blocks about 70 ms; the frames wait in the queue
        startMs = millis();
        frameMs = startMs;
        dsNetAbort = false;
        dsTxActive = true;
    }

    DsEvent e;

    while (dsEvPop(dsNetQ, &dsNetHead, &dsNetTail, &e))
    {
        if (e.type == DS_EV_FRAME)
        {
            frameMs = millis();
            jbPut(&dsJb, (uint8_t)(e.seq & 0x1F), (e.seq & 0x40U) != 0, e.data, (uint64_t)millis());
        }
    }

    // the time is taken here and not at the start: keying up takes 70 ms, and a time before startMs would look like the end
    // of the longest transmission allowed
    const uint32_t now = millis();

    // the frames are released as the jitter buffer says; the modem keeps the bit sync going until the first one is queued
    if (!endSent)
    {
        JbResult r = jbService(&dsJb, (uint64_t)now, dsEmitFrame, NULL);

        if (r != JB_RUNNING)
        {
            dstarTxEnd(&dsModem);
            endSent = true;
        }
    }
    // a header without any voice never starts the jitter buffer, so it cannot end it either
    if (!endSent && (dsNetAbort || (uint32_t)(now - frameMs) > DS_TX_IDLE_MS))
    {
        dstarTxEnd(&dsModem);
        endSent = true;
    }
    if (!endSent && (uint32_t)(now - startMs) > DS_TX_MAX_MS)
    {
        Serial.println("[D-STAR TX] Maximum transmit time reached, ending the call");
        dstarTxEnd(&dsModem);
        endSent = true;
    }

    if (!dstarTxBusy(&dsModem))
    {
        Serial.printf("[D-STAR TX] Unkey (played %lu, concealed %lu, dropped %lu)\n", (unsigned long)dsJb.played,
                      (unsigned long)dsTxConcealed, (unsigned long)dsTxDropped);
        sx_set_tx(false);
        dsTxActive = false;
        return false;
    }
    return true;
}

#else
static struct { volatile bool rxActive; } dsModem;      // never a D-STAR call
#endif

static volatile float rfRssiDbm = -120.0f;

// ============================================================================
// 8c. RECEIVE TASK (core 0): all the receivers.  The DSP task on core 1 only makes the baseband samples.
// ============================================================================
#pragma GCC push_options
#pragma GCC optimize ("O3")

#define RFQ_SIZE          2048U                 // 85 ms of samples between the two tasks

static int16_t rfCv[RFQ_SIZE], rfOff[RFQ_SIZE]; // sample and frequency offset, in counts (1.923 Hz)
static volatile uint32_t rfHead = 0, rfTail = 0;
static volatile bool rfFlush = false;           // a transmission has ended: start again with empty receivers
static volatile uint32_t rfLostSamples = 0;
static TaskHandle_t rfTaskHandle = NULL;
static volatile bool m17RxSure = false;         // an M17 call, and not only something in the noise that looks like a frame

static bool rfReceiving(void)
{
#if HS_DV
    if (dvRxActive())
    {
        return true;
    }
#endif
    return dsModem.rxActive || m17RxSure;
}

// DSP task: hands over one block
static void rfPush(const float* bb, const float* off, int count)
{
    uint32_t h = rfHead;

    if (h - rfTail + (uint32_t)count > RFQ_SIZE)
    {
        rfLostSamples = rfLostSamples + (uint32_t)count;
        return;
    }
    for (int i = 0; i < count; i++)
    {
        rfCv[h % RFQ_SIZE] = (int16_t)constrain((bb[i] + off[i]) * DS_RX_COUNTS, -32767.0f, 32767.0f);
        rfOff[h % RFQ_SIZE] = (int16_t)constrain(off[i] * DS_RX_COUNTS, -32767.0f, 32767.0f);
        h++;
    }
    __sync_synchronize();
    rfHead = h;
    if (rfTaskHandle != NULL)
    {
        xTaskNotifyGive(rfTaskHandle);
    }
}

#if HS_M17
// ---- M17 receiver: RRC filter, syncword (LSF, stream, packet), eye-centre peak tracker, decoder
#define RX_SYM_N 961
// Limits for m17FrameDist.  Measured: real frames 0.14 (strong) to 0.38 (too weak to use), noise 0.29 and more, mostly 0.37
#define M17_DIST_NEW      0.30f     // a voice frame that is to begin a call without a header (late entry)
#define M17_DIST_CALL     0.40f     // a frame of a call whose header was received
#define M17_DIST_HEADER   0.24f     // a header that is taken at once; above it only if a frame follows 40 ms later
#define M17_DIST_REPORT   0.24f     // a damaged header that is worth a line on the serial monitor
static void m17RxBlock(const float* bb, int count) {
  // one frame and one sample more: the best sampling point is one sample back from the place where the peak is noticed,
  // and with 960 that sample had already been overwritten (it cost the first LSF and the last frame of a call)
  static float   rxSymBuf[RX_SYM_N];
  static int     rxSymPos = 0;
  static int     rxCooldown = 0;
  static float   peakCorr = 0.0f;
  static int     peakDelay = 0;

  // Packet RX reassembly buffer
  static uint8_t  rxPktReasm[M17P_MAX_PAYLOAD];
  static uint16_t rxPktBytes = 0;

  static uint8_t localLsf[28];
  static bool lsfValid = false;
  static uint32_t lastFrameMs = 0;      // the last frame of the call, for its duration
  // A header with a right CRC that decoded badly: noise does that every few hours, a weak station all the time
  static uint8_t  doubtLsf[30];
  static uint32_t doubtAt = 0;          // sample number, 0 = none
  static uint32_t sampleNo = 0;

  auto acceptLsf = [&](const uint8_t* lsf, float corr) {
    char srcCall[10], dstCall[10];
    m17_decode_callsign(lsf + 6, srcCall);
    m17_decode_callsign(lsf, dstCall);
    memcpy(localLsf, lsf, 28);
    lsfValid = true;
    modeClaim(MODE_M17, true);
    bool isPkt = ((lsf[13] & 0x01U) == 0);
    recordHeard(srcCall, "RF -> Net", isPkt ? "M17 Packet" : "M17 Voice");
    lastFrameMs = millis();
    rxPktBytes = 0; // Reset packet reassembly buffer for incoming packet
    strlcpy(lastHeardCall, srcCall, sizeof(lastHeardCall));
    Serial.printf("[RF RX] LSF OK! SRC=%s -> DST=%s TYPE=0x%02X%02X corr=%.1f\n",
                  srcCall, dstCall, lsf[12], lsf[13], corr);
  };
  static bool first = true;
  if (first || (applyCall && !lsfValid)) {
    first = false;
    applyCall = false;
    memset(localLsf, 0, sizeof(localLsf));
    memset(localLsf, 0xFF, 6);
    m17_encode_callsign(hsCfg.callsign, localLsf + 6);
    localLsf[13] = 0x05;
  }

  for (int s = 0; s < count; s++) {
    rxRrcHist[rxRrcPos] = bb[s];
    rxRrcHist[rxRrcPos + M17_RRC_TAPS] = bb[s];
    rxRrcPos = (rxRrcPos + 1) % M17_RRC_TAPS;
    if (++sampleNo == 0) sampleNo = 1;

    const float filt = hsDot(rxRrcHist + rxRrcPos, m17Rrc, M17_RRC_TAPS);

    rxSymBuf[rxSymPos] = filt;
    rxSymPos = (rxSymPos + 1) % RX_SYM_N;

    if (rxCooldown > 0) {
      rxCooldown--;
      continue;
    }

    float corrStr = 0.0f, corrLsf = 0.0f, corrPkt = 0.0f, energy = 0.0f;
    for (int sym = 0; sym < 8; sym++) {
      int idx = (rxSymPos + 1 + sym * 5) % RX_SYM_N;
      float v = rxSymBuf[idx];
      corrStr += v * (float)M17_SYNC_STR[sym];
      corrLsf += v * (float)M17_SYNC_LSF[sym];
      corrPkt += v * (float)M17_SYNC_PKT[sym];
      energy  += v * v;
    }
    float bestCorr = corrStr;
    if (corrLsf > bestCorr) bestCorr = corrLsf;
    if (corrPkt > bestCorr) bestCorr = corrPkt;
    if (energy > 0.15f && bestCorr > 45.0f && (bestCorr * bestCorr) > (0.86f * 72.0f * energy)) {
      if (bestCorr >= peakCorr) {
        peakCorr = bestCorr;
        peakDelay = 1;
        continue;
      }
    }
    if (peakDelay > 0) {
      peakDelay = 0;
      peakCorr = 0.0f;
      int centerPos = rxSymPos;
      float corrS = 0.0f, corrL = 0.0f, corrP = 0.0f;
      for (int sym = 0; sym < 8; sym++) {
        float v = rxSymBuf[(centerPos + sym * 5) % RX_SYM_N];
        corrS += v * (float)M17_SYNC_STR[sym];
        corrL += v * (float)M17_SYNC_LSF[sym];
        corrP += v * (float)M17_SYNC_PKT[sym];
      }
      // Sync Type: 0 = Stream, 1 = LSF, 2 = Packet
      uint8_t syncType = 0;
      float cMax = corrS;
      if (corrL > cMax) {
        cMax = corrL;
        syncType = 1;
      }
      if (corrP > cMax) {
        cMax = corrP;
        syncType = 2;
      }
      if (cMax < 55.0f) continue;
      float scale = 72.0f / cMax;
      float syms184[184];
      for (int sym = 0; sym < 184; sym++) {
        syms184[sym] = rxSymBuf[(centerPos + (8 + sym) * 5) % RX_SYM_N];
      }
      if (syncType != 1 && doubtAt != 0) {
        const uint32_t since = sampleNo - doubtAt;
        if (since >= 957 && since <= 963) {
          acceptLsf(doubtLsf, cMax);    // a frame in the right place: it was a header
          lastRfSyncMs = millis();
        }
        if (since >= 957) doubtAt = 0;
      }
      if (syncType == 1) {
        // --- LSF HEADER FRAME ---
        int16_t soft368[368], deint[368], depunc[488];
        for (int i = 0; i < 184; i++) {
          float sv = syms184[i] * scale;
          soft368[2 * i]     = (int16_t)constrain(-sv * 64.0f, -127.0f, 127.0f);
          soft368[2 * i + 1] = (int16_t)constrain((fabsf(sv) - 2.0f) * 127.0f, -127.0f, 127.0f);
        }
        for (int i = 0; i < 368; i++) {
          int pi = (45 * i + 92 * i * i) % 368;
          uint8_t scr = (M17_SCRAMBLER[i >> 3] >> (7 - (i & 7))) & 1;
          deint[pi] = scr ? -soft368[i] : soft368[i];
        }
        int srcIdx = 0;
        for (int i = 0; i < 488; i++) {
          depunc[i] = m17_p1_keep(i) ? ((srcIdx < 368) ? deint[srcIdx++] : 0) : 0;
        }
        uint8_t lsf30[30];
        m17_viterbi_decode(depunc, 244, lsf30);
        uint16_t calcCrc = m17_crc(lsf30, 28);
        uint16_t rxCrc = ((uint16_t)lsf30[28] << 8) | lsf30[29];
        if (calcCrc == rxCrc && m17FrameDist <= M17_DIST_HEADER) {
          doubtAt = 0;
          acceptLsf(lsf30, cMax);
        } else {
          if (calcCrc == rxCrc) {
            memcpy(doubtLsf, lsf30, sizeof(doubtLsf));
            doubtAt = sampleNo;
          } else if (m17FrameDist < M17_DIST_REPORT) {
            char srcCall[10];
            m17_decode_callsign(lsf30 + 6, srcCall);
            Serial.printf("[RF RX] LSF CRC err: SRC=%s CRC=%04X/%04X corr=%.1f\n",
                          srcCall, calcCrc, rxCrc, cMax);
          }
          continue;       // mostly noise: go on looking at once, a real header may be next
        }
        lastRfSyncMs = millis();
      } else if (syncType == 0) {
        // --- VOICE STREAM FRAME ---
        uint8_t payload18[18];
        m17_decode_stream_symbols(syms184, scale, payload18);
        if (!lsfValid && m17FrameDist > M17_DIST_NEW) continue;           // noise
        if (m17FrameDist <= M17_DIST_CALL) {
          uint16_t fn = ((uint16_t)payload18[0] << 8) | payload18[1];
          if (!rfRxActive) {
            if ((fn & 0x7FFFU) > 15U) continue;
            activeStreamId = (uint16_t)esp_random();
            rfRxActive = true;
            lichMask = 0;
          }
          Serial.printf("[RF RX] Stream FN=0x%04X [%02X %02X %02X %02X] corr=%.1f\n",
                        fn, payload18[2], payload18[3], payload18[4], payload18[5], cMax);
          if (!lsfValid && lichLsfReady) {
            char rxCall[10];
            m17_decode_callsign(activeLsf28 + 6, rxCall);
            recordHeard(rxCall, "RF -> Net", "M17 Voice");
            memcpy(localLsf, activeLsf28, 28);
            lsfValid = true;
          }
          if (lsfValid) modeClaim(MODE_M17, true);
          uint8_t nextHead = (rfToNetHead + 1) % QUEUE_SLOTS;
          if (lsfValid && nextHead != rfToNetTail) {
            uint8_t* pkt = rfToNetQueue[rfToNetHead];
            memcpy(pkt, "M17 ", 4);
            pkt[4] = (uint8_t)(activeStreamId >> 8);
            pkt[5] = (uint8_t)(activeStreamId & 0xFF);
            memcpy(pkt + 6, localLsf, 28);
            memcpy(pkt + 34, payload18, 18);
            uint16_t crc = m17_crc(pkt, 52);
            pkt[52] = (uint8_t)(crc >> 8);
            pkt[53] = (uint8_t)(crc & 0xFF);
            rfToNetHead = nextHead;
          }
          lastRfSyncMs = millis();
          lastFrameMs = lastRfSyncMs;
          if (fn & 0x8000U) lastRfSyncMs = millis() - 1000U;     // the last frame: the call ends here, not in the noise behind it
        }
      } else if (syncType == 2) {
        // --- PACKET DATA FRAME ---
        uint8_t frame26[26];
        if (!lsfValid) continue;                                          // no header: noise, or a packet of an unknown station
        m17_decode_packet_symbols(syms184, scale, frame26);
        if (m17FrameDist <= M17_DIST_CALL) {
          bool isEof = (frame26[25] & 0x80U) != 0;
          uint8_t meta = (frame26[25] >> 2) & 0x1FU;
          uint8_t chunkBytes = isEof ? (meta > 25 ? 25 : meta) : 25;
          if (rxPktBytes + chunkBytes <= M17P_MAX_PAYLOAD) {
            memcpy(rxPktReasm + rxPktBytes, frame26, chunkBytes);
            rxPktBytes += chunkBytes;
          }
          Serial.printf("[RF RX] Packet Chunk: %u B (EOF=%d, total=%u B) corr=%.1f\n",
                        chunkBytes, isEof ? 1 : 0, rxPktBytes, cMax);
          if (isEof && rxPktBytes >= 3) {
            // Verify trailing 16-bit M17 CRC over packet payload
            uint16_t calcCrc = m17_crc(rxPktReasm, rxPktBytes - 2);
            uint16_t rxCrc = ((uint16_t)rxPktReasm[rxPktBytes - 2] << 8) | rxPktReasm[rxPktBytes - 1];
            if (calcCrc == rxCrc && rfPktUdpOutLen == 0) {
              // Format "M17P" UDP packet: "M17P" (4B) + LSF (28B) + LSF_CRC (2B) + Packet+CRC
              localLsf[12] = 0x00;
              localLsf[13] = 0x00; // Packet mode type
              memcpy(rfPktUdpOut, "M17P", 4);
              memcpy(rfPktUdpOut + 4, localLsf, 28);
              uint16_t lCrc = m17_crc(localLsf, 28);
              rfPktUdpOut[32] = (uint8_t)(lCrc >> 8);
              rfPktUdpOut[33] = (uint8_t)(lCrc & 0xFF);
              memcpy(rfPktUdpOut + 34, rxPktReasm, rxPktBytes);
              rfPktUdpOutLen = 34 + rxPktBytes;
              Serial.printf("[RF RX] Packet Complete & Queued for Reflector (%u B, CRC OK)\n", rxPktBytes);
            } else {
              Serial.printf("[RF RX] Packet CRC err: %04X/%04X (%u B)\n", calcCrc, rxCrc, rxPktBytes);
            }
            rxPktBytes = 0;
          }
          lastRfSyncMs = millis();
          lastFrameMs = lastRfSyncMs;
        }
      }
      rxCooldown = 952;
    }
  }
  m17RxSure = rfRxActive && lsfValid;
  if ((rfRxActive || rxPktBytes > 0 || lsfValid) && (millis() - lastRfSyncMs > 300)) {
    m17RxSure = false;
    if (rfRxActive) Serial.println("[RF RX] Stream End");
    if (lsfValid) heardEnd(false, lastFrameMs);
    rfRxActive = false;
    lsfValid = false;
    lichLsfReady = false;
    rxPktBytes = 0;
    memset(localLsf, 0, sizeof(localLsf));
    memset(localLsf, 0xFF, 6);
    m17_encode_callsign(hsCfg.callsign, localLsf + 6);
    localLsf[13] = 0x05;
  }
}
#endif

// Processor time of the receivers, printed every 5 s: this is what tells how much room is left on core 0
#define RXT_M17           0
#define RXT_DSTAR         1
#define RXT_DV            2
static uint32_t rxUs[3];

static void rxMeter(uint32_t us, uint32_t fill)
{
    static uint32_t sum = 0, most = 0, fillMax = 0, since = 0;
    const uint32_t now = millis();

    sum += us;
    most = us > most ? us : most;
    fillMax = fill > fillMax ? fill : fillMax;
    if (now - since < 5000U)
    {
        return;
    }
    if (since != 0U)
    {
        const float pc = 100.0f / ((float)(now - since) * 1000.0f);

        Serial.printf("[RX] load %.0f%% of core 0 (M17 %.0f, D-STAR %.0f, YSF+NXDN+P25+DMR %.0f), longest %lu us, queue %lu of %u, lost %lu\n",
                      sum * pc, rxUs[RXT_M17] * pc, rxUs[RXT_DSTAR] * pc, rxUs[RXT_DV] * pc, (unsigned long)most, (unsigned long)fillMax,
                      (unsigned)RFQ_SIZE, (unsigned long)rfLostSamples);
    }
    since = now;
    sum = 0;
    most = 0;
    fillMax = 0;
    memset(rxUs, 0, sizeof(rxUs));
}

// ---- the last 30 seconds of what the receivers were given, for /capture (needs PSRAM) ----
#define CAP_SAMPLES       (30U * 24000U)

static int16_t* capBuf = NULL;
static volatile uint32_t capCount = 0;          // samples stored since the start
static volatile bool capHold = false;           // being sent: nothing new is stored

static void capStart(void)
{
    capBuf = (int16_t*)heap_caps_malloc(CAP_SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM);
}

static void capStore(const int16_t* cv, unsigned int count)
{
    if (capBuf == NULL || capHold)
    {
        return;
    }
    for (unsigned int i = 0; i < count; i++)
    {
        capBuf[(capCount + i) % CAP_SAMPLES] = cv[i];
    }
    capCount = capCount + count;
}

// One block of samples through the receivers.  While a call is received only its own receiver runs.
static void rfReceive(const int16_t* cv, const int16_t* off, unsigned int count)
{
    static int was = -1;
    int now = -1;
    int64_t t0 = esp_timer_get_time(), t1;

    (void)off;
    (void)t0;
    (void)t1;
#if HS_DV
    now = dvRxActive() ? 0 : now;
#endif
#if HS_DSTAR
    now = dsModem.rxActive ? MODE_DSTAR : now;
#endif
#if HS_M17
    now = m17RxSure ? MODE_M17 : now;
#endif
    if (now != was)
    {
        // what the others had begun with is not theirs, and they have a gap in their samples afterwards
#if HS_DV
        if (now != 0)
        {
            dvRxReset();
        }
#endif
#if HS_DSTAR
        if (now != MODE_DSTAR)
        {
            dstarRxReset(&dsModem);
        }
#endif
        was = now;
    }

#if HS_DSTAR
    if (hsCfg.dsEn && (now < 0 || now == MODE_DSTAR))
    {
        for (unsigned int i = 0; i < count; i++)
        {
            const float a = fabsf((float)cv[i]);

            if (a > dsPeak)
            {
                dsPeak = a;
            }
            // the DC filter drifts for 0.3 s after a radio keys up; the D-STAR receiver measures the offset by itself
            dstarRxSample(&dsModem, cv[i]);
        }
    }
    t1 = esp_timer_get_time();
    rxUs[RXT_DSTAR] += (uint32_t)(t1 - t0);
    t0 = t1;
#endif
#if HS_M17
    if (hsCfg.m17En && (now < 0 || now == MODE_M17))
    {
        static float bb[96];

        for (unsigned int i = 0; i < count; i++)
        {
            bb[i] = (float)(cv[i] - off[i]) * (1.0f / DS_RX_COUNTS);
        }
        m17RxBlock(bb, (int)count);
    }
    t1 = esp_timer_get_time();
    rxUs[RXT_M17] += (uint32_t)(t1 - t0);
    t0 = t1;
#endif
#if HS_DV
    if (now < 0 || now == 0)
    {
        static int16_t s[96];

        for (unsigned int i = 0; i < count; i++)
        {
            s[i] = (int16_t)-cv[i];             // OpenMT: a negative sample is a frequency above the channel
        }
        dvRx(s, count);
    }
    t1 = esp_timer_get_time();
    rxUs[RXT_DV] += (uint32_t)(t1 - t0);
#endif
}

static void rfRxTask(void*)
{
    static int16_t cv[96], off[96];

    for (;;)
    {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
        if (rfFlush)
        {
            rfFlush = false;
            rfTail = rfHead;
#if HS_DV
            dvRxReset();
#endif
#if HS_DSTAR
            dstarRxReset(&dsModem);
#endif
        }
#if HS_DSTAR
        if (applyDstar && !dsTxActive)
        {
            applyDstar = false;
            dstarRxReset(&dsModem);
            dsModem.rxActive = false;
            dsEchoState = DS_ECHO_OFF;
        }
#endif
        while (!radioKeyed && rfHead - rfTail >= 96U)
        {
            const uint32_t fill = rfHead - rfTail;
            const int64_t t = esp_timer_get_time();

            __sync_synchronize();
            for (unsigned int i = 0; i < 96U; i++)
            {
                cv[i] = rfCv[(rfTail + i) % RFQ_SIZE];
                off[i] = rfOff[(rfTail + i) % RFQ_SIZE];
            }
            __sync_synchronize();
            rfTail = rfTail + 96U;
            capStore(cv, 96U);
            rfReceive(cv, off, 96U);
            rxMeter((uint32_t)(esp_timer_get_time() - t), fill);
            if (rfFlush)
            {
                break;
            }
        }
    }
}

#if HS_DV
// ---- YSF, NXDN, P25, DMR: the transmitter side (DSP task)
static bool dvKeyed = false;

static void dvUnkey(void)
{
    Serial.println("[DV] Unkey");
    sx_set_tx(false);
    dvKeyed = false;
}

// Called once per 4 ms block; true while one of these modes has the transmitter
static bool dvTxService(bool idle)
{
    if (dvKeyed)
    {
        return true;
    }
    if (!dvTxReady())
    {
        return false;
    }
    if (rfReceiving())
    {
        dvTxDrop();                             // the radio talks: the call from the network is not kept for later
        return false;
    }
    if (!idle)
    {
        return false;
    }
    Serial.printf("[DV] Keying up, %s\n", dvModeName(dvTxStart()));
    sx_set_tx(true);                            // blocks about 70 ms
    dvKeyed = true;
    return true;
}

// 96 values of deviation in Hz -> one block of I and Q
static void modulateHz(const float* hz, int32_t* iq)
{
    const float scale = 2.0f * (float)M_PI / NOMINAL_RATE;
    int n = 0;
    float ci, cq;

    for (int k = 0; k < FWDSP_BLOCK_AUDIO; k++)
    {
        float res[8];
        const int nres = poly_resampler_process(&txRes, hsCfg.txInvert ? -hz[k] : hz[k], res, 8);

        for (int r = 0; r < nres && n < FWDSP_BLOCK_IQ; r++)
        {
            txPhase += res[r] * scale;
            if (txPhase > (float)M_PI)
            {
                txPhase -= 2.0f * (float)M_PI;
            }
            else if (txPhase < -(float)M_PI)
            {
                txPhase += 2.0f * (float)M_PI;
            }
            fast_sincos(txPhase, &cq, &ci);
            iq[2 * n] = (int32_t)(ci * 2147483520.0f);
            iq[2 * n + 1] = (int32_t)(cq * 2147483520.0f);
            n++;
        }
    }
    fast_sincos(txPhase, &cq, &ci);
    for (; n < FWDSP_BLOCK_IQ; n++)
    {
        iq[2 * n] = (int32_t)(ci * 2147483520.0f);
        iq[2 * n + 1] = (int32_t)(cq * 2147483520.0f);
    }
}
#endif

// ============================================================================
// 9. CORE 1 REAL-TIME RF DSP TASK (I/Q in and out, transmit)
// ============================================================================
// DSP load meter: processing time of one 4 ms I/Q block (budget 4000 us), refreshed every 5 s
static volatile uint32_t dspAvgUs = 0, dspMaxUs = 0, dspOverBlocks = 0;

void m17DspTask(void* param) {
  static int32_t iqRxBuf[FWDSP_BLOCK_IQ * 2];
  static int32_t iqTxBuf[FWDSP_BLOCK_IQ * 2];
  static float   bb24k[FWDSP_BLOCK_AUDIO + 8];
  static float   bbOff24k[FWDSP_BLOCK_AUDIO + 8];   // the offset the DC filter took out of bb24k (D-STAR puts it back)
  static float   txSamples24k[960];
  static int     txSamplePos = 960;

  while (true) {
    if (!i2sRunning || !radioReady) {
      vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }

    size_t bytesRead = 0;
    if (i2s_channel_read(rx_chan, iqRxBuf, sizeof(iqRxBuf), &bytesRead, pdMS_TO_TICKS(20)) == ESP_OK &&
        bytesRead == sizeof(iqRxBuf)) {
      const int64_t tBlk0 = esp_timer_get_time();

      // changes saved on the web page
      if (applyRadio && !radioKeyed) {
        applyRadio = false;
        sx_write_freq(REG_RX_FREQ_MSB, hsCfg.rxFreqHz + hsCfg.freqCorrHz);
        sx_write_freq(REG_TX_FREQ_MSB, hsCfg.txFreqHz + hsCfg.freqCorrHz);
        sx_write_tx_power();
        agcSetCode(agcBaseCode());
      }

      // 1. Demodulate 500 IQ frames -> 96 baseband samples @ 24 kHz
      int nAudio = 0;
      float powSum = 0.0f;
      int powCount = 0;
      const float invScale = 1.0f / 2147483648.0f;
      for (int k = 0; k < FWDSP_BLOCK_IQ; k++) {
        float i = (float)iqRxBuf[2 * k] * invScale;
        float q = (float)iqRxBuf[2 * k + 1] * invScale;
        dcAvgI = dcAlpha * dcAvgI + (1.0f - dcAlpha) * i;
        dcAvgQ = dcAlpha * dcAvgQ + (1.0f - dcAlpha) * q;
        cf_t dc = { i - dcAvgI, q - dcAvgQ }, dec;
        if (!decim_process(dc, &dec)) continue;

        agcSample(dec);
        powSum += dec.re * dec.re + dec.im * dec.im;
        powCount++;

        float prodRe = dec.re * fmPrev.re - dec.im * -fmPrev.im;
        float prodIm = dec.re * -fmPrev.im + dec.im * fmPrev.re;
        fmPrev = dec;
        float demod = atan2f(prodIm, prodRe);
        float ret = demod - bbDc.movingAvg;
        bbDc.movingAvg = (bbDc.movingAvg * (bbDc.avgCnt - 1.0f) + demod) / bbDc.avgCnt;

        float res[8];
        int nres = poly_resampler_process(&rxRes, ret, res, 8);
        for (int r = 0; r < nres && nAudio < FWDSP_BLOCK_AUDIO + 8; r++) {
          float v = res[r] * FWDSP_RX_SCALING;
          float off = bbDc.movingAvg * FWDSP_RX_SCALING;
          bbOff24k[nAudio] = hsCfg.rxInvert ? -off : off;
          bb24k[nAudio++] = hsCfg.rxInvert ? -v : v;
        }
      }

      agcBlock(!radioKeyed);
      if (powCount > 0 && !radioKeyed) {
        float avgPow = powSum / (float)powCount;
        // Convert full-scale IQ power to approximate dBm (0 dBFS ~= -10 dBm at 0 dB LNA)
        float dbfs = (avgPow < 1e-12f) ? -120.0f : (10.0f * log10f(avgPow));
        float estDbm = constrain(dbfs - 10.0f - (float)hsCfg.lnaGainDb + (float)(agcReductionDb(agcCode) - agcReductionDb(agcBaseCode())), -135.0f, 0.0f);
        rfRssiDbm = 0.8f * rfRssiDbm + 0.2f * estDbm; // Smooth meter response
      }

      // 2. RX Path: the samples go to the receive task on the other core, which looks for all the modes in them
      {
        static bool wasKeyed = false;
        if (radioKeyed) {
          wasKeyed = true;
        } else {
          if (wasKeyed) {
            wasKeyed = false;
            rfFlush = true;                 // the samples before the transmission are of no use now
          }
          rfPush(bb24k, bbOff24k, nAudio);
        }
      }
      // 3. TX Path: Reflector Voice ("M17 ") or Packet ("M17P") -> Preamble + LSF + Frames + EOT -> RRC -> FM -> IQ
      // txLeadStage: 0 = idle/stream, 1 = preamble, 2 = LSF, 3 = EOT marker, 4 = flush tail, 5 = unkey, 6 = packet chunks
      static uint8_t  txLeadStage = 0;
      static int      txLen = 960;
      static uint32_t lastTxFrameMs = 0;
      static uint8_t  cachedTxPkt[M17_UDP_PKT_LEN];
      // Active TX Packet state
      static uint8_t  txPktBuf[M17P_MAX_UDP_LEN];
      static uint16_t txPktTotalLen = 0;
      static uint16_t txPktOffset = 0;
      static uint8_t  txPktFrameIdx = 0;
      // D-STAR call from the reflector: takes the transmitter only when M17 is idle
      const bool m17Idle = !radioKeyed && txLeadStage == 0 && txSamplePos >= txLen &&
                           netToRfHead == netToRfTail && netPktUdpInLen == 0;
#if HS_DSTAR
      const bool dsActive = dsTxService(m17Idle);
#else
      const bool dsActive = false;
#endif
#if HS_DV
      // YSF, NXDN, P25 or DMR call from the network
      const bool dvActive = !dsActive && dvTxService(m17Idle || dvKeyed);
#else
      const bool dvActive = false;
#endif
      if (HS_M17 && !dsActive && !dvActive && txSamplePos >= txLen) {
        int8_t syms192[192];
        bool haveFrame = false;
        txLen = 960;
        if (!radioKeyed && txLeadStage == 0) {
          if (netToRfHead != netToRfTail) {
            // Start Voice Stream TX
            memcpy(cachedTxPkt, netToRfQueue[netToRfTail], M17_UDP_PKT_LEN);
            m17_decode_callsign(cachedTxPkt + 12, lastHeardCall);
            recordHeard(lastHeardCall, "Net -> RF", "M17 Voice");
            Serial.printf("[RF TX] Keying up Voice Stream for %s\n", lastHeardCall);
            sx_set_tx(true);
            lastTxFrameMs = millis();
            txPktTotalLen = 0;
            txLeadStage = 1;
          } else if (netPktUdpInLen >= 36) {
            // Start Packet Mode TX
            txPktTotalLen = netPktUdpInLen;
            memcpy(txPktBuf, netPktUdpIn, txPktTotalLen);
            netPktUdpInLen = 0;
            txPktOffset = 34; // Payload starts after "M17P" (4B) + LSF+CRC (30B)
            txPktFrameIdx = 0;
            m17_decode_callsign(txPktBuf + 10, lastHeardCall);
            recordHeard(lastHeardCall, "Net -> RF", "M17 Packet");
            Serial.printf("[RF TX] Keying up Packet (%u B) for %s\n", txPktTotalLen - 34, lastHeardCall);
            sx_set_tx(true);
            lastTxFrameMs = millis();
            txLeadStage = 1;
          }
        }
        if (txLeadStage == 1) {
          for (int sym = 0; sym < 192; sym++) syms192[sym] = (sym & 1) ? -3 : +3;
          haveFrame = true;
          txLeadStage = 2;
        } else if (txLeadStage == 2) {
          uint8_t lsf30[30];
          if (txPktTotalLen > 0) {
            memcpy(lsf30, txPktBuf + 4, 28);
          } else {
            memcpy(lsf30, cachedTxPkt + 6, 28);
          }
          uint16_t lsfCrc = m17_crc(lsf30, 28);
          lsf30[28] = (uint8_t)(lsfCrc >> 8);
          lsf30[29] = (uint8_t)(lsfCrc & 0xFF);
          m17_build_rf_symbols(nullptr, lsf30, true, syms192);
          haveFrame = true;
          txLeadStage = (txPktTotalLen > 0) ? 6 : 0;
        } else if (txLeadStage == 6) {
          // Transmit next 25-byte Packet chunk
          uint16_t rem = (txPktTotalLen > txPktOffset) ? (txPktTotalLen - txPktOffset) : 0;
          uint8_t chunk25[25];
          memset(chunk25, 0, sizeof(chunk25));
          bool isLast = (rem <= 25);
          uint8_t copyLen = isLast ? (uint8_t)rem : 25;
          if (copyLen > 0) memcpy(chunk25, txPktBuf + txPktOffset, copyLen);
          txPktOffset += copyLen;
          uint8_t meta = isLast ? copyLen : (txPktFrameIdx & 0x1FU);
          txPktFrameIdx++;
          m17_build_packet_symbols(chunk25, isLast, meta, syms192);
          haveFrame = true;
          lastTxFrameMs = millis();
          if (isLast) {
            txPktTotalLen = 0;
            txLeadStage = 3; // EOT next
          }
        } else if (txLeadStage == 3) {
          static const int8_t eot[8] = { +3, +3, +3, +3, +3, +3, -3, +3 };
          for (int sym = 0; sym < 192; sym++) syms192[sym] = eot[sym & 7];
          haveFrame = true;
          txLeadStage = 4;
        } else if (txLeadStage == 4) {
          for (int sym = 0; sym < 192; sym++) syms192[sym] = 0;
          haveFrame = true;
          txLen = 200;
          txLeadStage = 5;
        } else if (txLeadStage == 5) {
          Serial.println("[RF TX] Unkey");
          sx_set_tx(false);
          txLeadStage = 0;
        } else if (radioKeyed && netToRfHead != netToRfTail) {
          const uint8_t* pkt = netToRfQueue[netToRfTail];
          uint16_t fn = ((uint16_t)pkt[34] << 8) | pkt[35];
          uint8_t chunkIdx = (uint8_t)((fn & 0x7FFFU) % 6U);
          uint8_t lsfWithCrc[30];
          memcpy(lsfWithCrc, pkt + 6, 28);
          uint16_t lsfCrc = m17_crc(pkt + 6, 28);
          lsfWithCrc[28] = (uint8_t)(lsfCrc >> 8);
          lsfWithCrc[29] = (uint8_t)(lsfCrc & 0xFF);
          uint8_t lich6[6];
          memcpy(lich6, lsfWithCrc + chunkIdx * 5, 5);
          lich6[5] = (uint8_t)(chunkIdx << 5);
          m17_build_rf_symbols(lich6, pkt + 34, false, syms192);
          haveFrame = true;
          lastTxFrameMs = millis();
          if (fn & 0x8000U) txLeadStage = 3;
          netToRfTail = (netToRfTail + 1) % QUEUE_SLOTS;
        } else if (radioKeyed && (millis() - lastTxFrameMs) > 400) {
          txLeadStage = 3;
        }
        if (haveFrame) {
          for (int sym = 0; sym < 192; sym++) {
            for (int k = 0; k < 5; k++) {
              float imp = (k == 0) ? ((float)syms192[sym] * 5.0f) : 0.0f;
              txRrcHist[txRrcPos] = imp;
              txRrcHist[txRrcPos + M17_RRC_TAPS] = imp;
              txRrcPos = (txRrcPos + 1) % M17_RRC_TAPS;
              float acc = 0.0f;
              const float* h = txRrcHist + txRrcPos;
              for (int t = 0; t < M17_RRC_TAPS; t++) acc += h[t] * m17Rrc[t];
              txSamples24k[sym * 5 + k] = acc;
            }
          }
          txSamplePos = 0;
        }
      }
#if HS_DV
      if (dvActive) {
        static float dvHz[FWDSP_BLOCK_AUDIO];
        if (!dvTxSamples(dvHz, FWDSP_BLOCK_AUDIO)) {
          memset(dvHz, 0, sizeof(dvHz));
          dvUnkey();
        }
        modulateHz(dvHz, iqTxBuf);
      } else
#endif
#if HS_DSTAR
      if (dsActive) {
        // D-STAR: GMSK baseband from the OpenMT modem, FM modulated like the M17 signal
        static float dsBb[FWDSP_BLOCK_AUDIO];
        const float dsPhaseScale = 2.0f * (float)M_PI * (DS_TX_DEV_HZ / DSTAR_TX_MEAN_GAIN) / NOMINAL_RATE;
        int nOut = 0;
        dstarTxSamples(&dsModem, dsBb, FWDSP_BLOCK_AUDIO);
        for (int k = 0; k < FWDSP_BLOCK_AUDIO; k++) {
          float s = DS_TX_ONE_IS_HIGH ? -dsBb[k] : dsBb[k];
          if (hsCfg.txInvert) s = -s;
          float res[8];
          int nres = poly_resampler_process(&txRes, s, res, 8);
          for (int r = 0; r < nres && nOut < FWDSP_BLOCK_IQ; r++) {
            txPhase += res[r] * dsPhaseScale;
            if (txPhase > (float)M_PI) txPhase -= 2.0f * (float)M_PI;
            else if (txPhase < -(float)M_PI) txPhase += 2.0f * (float)M_PI;
            float ci, cq;
            fast_sincos(txPhase, &cq, &ci);
            iqTxBuf[2 * nOut]     = (int32_t)(ci * 2147483520.0f);
            iqTxBuf[2 * nOut + 1] = (int32_t)(cq * 2147483520.0f);
            nOut++;
          }
        }
        float ci, cq;
        fast_sincos(txPhase, &cq, &ci);
        for (; nOut < FWDSP_BLOCK_IQ; nOut++) {
          iqTxBuf[2 * nOut]     = (int32_t)(ci * 2147483520.0f);
          iqTxBuf[2 * nOut + 1] = (int32_t)(cq * 2147483520.0f);
        }
      } else
#endif
      if (txSamplePos < txLen) {
        float phaseScale = 2.0f * (float)M_PI * m17TxDevHz / NOMINAL_RATE;
        int nOut = 0;
        for (int k = 0; k < FWDSP_BLOCK_AUDIO; k++) {
          float s = (txSamplePos < txLen) ? txSamples24k[txSamplePos++] : 0.0f;
          if (hsCfg.txInvert) s = -s;
          float res[8];
          int nres = poly_resampler_process(&txRes, s, res, 8);
          for (int r = 0; r < nres && nOut < FWDSP_BLOCK_IQ; r++) {
            txPhase += res[r] * phaseScale;
            if (txPhase > (float)M_PI) txPhase -= 2.0f * (float)M_PI;
            else if (txPhase < -(float)M_PI) txPhase += 2.0f * (float)M_PI;
            float ci, cq;
            fast_sincos(txPhase, &cq, &ci);
            iqTxBuf[2 * nOut]     = (int32_t)(ci * 2147483520.0f);
            iqTxBuf[2 * nOut + 1] = (int32_t)(cq * 2147483520.0f);
            nOut++;
          }
        }
        float ci, cq;
        fast_sincos(txPhase, &cq, &ci);
        for (; nOut < FWDSP_BLOCK_IQ; nOut++) {
          iqTxBuf[2 * nOut]     = (int32_t)(ci * 2147483520.0f);
          iqTxBuf[2 * nOut + 1] = (int32_t)(cq * 2147483520.0f);
        }
      } else if (radioKeyed) {
        float ci, cq;
        fast_sincos(txPhase, &cq, &ci);
        for (int n = 0; n < FWDSP_BLOCK_IQ; n++) {
          iqTxBuf[2 * n]     = (int32_t)(ci * 2147483520.0f);
          iqTxBuf[2 * n + 1] = (int32_t)(cq * 2147483520.0f);
        }
      } else {
        memset(iqTxBuf, 0, sizeof(iqTxBuf));
      }
      {
        // load meter: time spent on this block before the (blocking) I2S write
        static uint64_t sumUs = 0;
        static uint32_t cnt = 0, maxUs = 0, overUs = 0;
        static int64_t lastRep = 0;
        uint32_t us = (uint32_t)(esp_timer_get_time() - tBlk0);
        sumUs += us;
        cnt++;
        if (us > maxUs) maxUs = us;
        if (us > 4000U) overUs++;
        if (tBlk0 - lastRep > 5000000LL) {
          if (lastRep != 0 && cnt > 0) {
            dspAvgUs = (uint32_t)(sumUs / cnt);
            dspMaxUs = maxUs;
            dspOverBlocks += overUs;
            Serial.printf("[DSP] load avg=%lu us (%.0f%% of 4000) max=%lu us over-budget blocks=%lu keyed=%d\n",
                          (unsigned long)dspAvgUs, 100.0f * dspAvgUs / 4000.0f, (unsigned long)maxUs,
                          (unsigned long)dspOverBlocks, radioKeyed ? 1 : 0);
          }
          sumUs = 0; cnt = 0; maxUs = 0; overUs = 0;
          lastRep = tBlk0;
        }
      }
      size_t bytesWritten = 0;
      i2s_channel_write(tx_chan, iqTxBuf, sizeof(iqTxBuf), &bytesWritten, pdMS_TO_TICKS(10));
    }
    taskYIELD();
  }
}
#pragma GCC pop_options
// ============================================================================
// 10. M17 UDP REFLECTOR CLIENT & WEB CONFIGURATION UI (Core 0)
// ============================================================================
static String refStatusText(void)
{
    if (!hsCfg.m17En)
    {
        return String("Off");
    }
    if (!HS_M17_REFLECTOR)
    {
        return String("Built without its reflector");
    }
    if (refConnected)
    {
        return String("Linked to ") + hsCfg.refHost + " module " + String((char)toupper((unsigned char)hsCfg.module));
    }
    if (!hsCfg.refLink)
    {
        return String("Unlinked");
    }
    return String("Not linked: ") + refWhy;
}

void sendReflectorConn() {
  lastConnAttemptMs = millis();
  refRetryMs = 5000;
  if (hsCfg.refHost[0] == '\0') {
    snprintf(refWhy, sizeof(refWhy), "no reflector host is set");
    refRetryMs = 60000;
    Serial.println("[M17] No reflector host is set: enter one on the web page");
    return;
  }
  if (!refResolved) {
    if (!WiFi.hostByName(hsCfg.refHost, refIp)) {
      snprintf(refWhy, sizeof(refWhy), "host %.40s was not found", hsCfg.refHost);
      refRetryMs = 15000;
      Serial.printf("[M17] Host '%s' was not found (DNS)\n", hsCfg.refHost);
      return;
    }
    refResolved = true;
  }
  uint8_t pkt[11];
  memcpy(pkt, "CONN", 4);
  m17_encode_callsign(hsCfg.callsign, pkt + 4);
  pkt[10] = (uint8_t)toupper((unsigned char)hsCfg.module);
  udp.beginPacket(refIp, hsCfg.refPort);
  udp.write(pkt, sizeof(pkt));
  udp.endPacket();
  refTries++;
  if (refTries <= 3 || refTries % 12 == 0) {
    Serial.printf("[M17] Connect request %u to %s (%s) port %u: %s -> module %c\n", refTries, hsCfg.refHost,
                  refIp.toString().c_str(), (unsigned)hsCfg.refPort, hsCfg.callsign, (char)pkt[10]);
  }
  if (refTries % 12 == 0) refResolved = false;   // look the address up again: it can change
  snprintf(refWhy, sizeof(refWhy), refTries > 1 ? "no answer from %.40s port %u" : "asking %.40s port %u", hsCfg.refHost, (unsigned)hsCfg.refPort);
}
void sendReflectorPong() {
  uint8_t pkt[10];
  memcpy(pkt, "PONG", 4);
  m17_encode_callsign(hsCfg.callsign, pkt + 4);
  udp.beginPacket(refIp, hsCfg.refPort);
  udp.write(pkt, sizeof(pkt));
  udp.endPacket();
}
void pollReflectorUdp() {
  if (WiFi.status() != WL_CONNECTED || !hsCfg.m17En) {
    refConnected = false;
    return;
  }
  // 1. Send queued RF -> Reflector Voice Stream packets
  while (rfToNetTail != rfToNetHead) {
    if (refConnected) {
      udp.beginPacket(refIp, hsCfg.refPort);
      udp.write(rfToNetQueue[rfToNetTail], M17_UDP_PKT_LEN);
      udp.endPacket();
    }
    rfToNetTail = (rfToNetTail + 1) % QUEUE_SLOTS;
  }
  // 2. Send completed RF -> Reflector Packet datagram ("M17P")
  if (rfPktUdpOutLen > 0) {
    if (refConnected) {
      udp.beginPacket(refIp, hsCfg.refPort);
      udp.write(rfPktUdpOut, rfPktUdpOutLen);
      udp.endPacket();
    }
    rfPktUdpOutLen = 0;
  }
  // 3. Read incoming UDP packets from Reflector
  int pktSize = udp.parsePacket();
  if (pktSize > 0) {
    static uint8_t buf[M17P_MAX_UDP_LEN + 8];
    int len = udp.read(buf, sizeof(buf));
    if (!hsCfg.refLink) {
      // unlinked: what still arrives is not for us any more
    } else if (len >= 4 && memcmp(buf, "ACKN", 4) == 0) {
      refConnected = true;
      refTries = 0;
      lastPingMs = millis();
      Serial.printf("[M17] Connected to %s module %c!\n", hsCfg.refHost, hsCfg.module);
    } else if (len >= 4 && memcmp(buf, "NACK", 4) == 0) {
      refConnected = false;
      lastConnAttemptMs = millis();
      refRetryMs = 120000;                       // reflectors block an address that keeps asking
      snprintf(refWhy, sizeof(refWhy), "refused by the reflector (callsign or module), next try in 2 minutes");
      Serial.printf("[M17] Reflector refused the link: callsign %s, module %c. Next try in 2 minutes\n", hsCfg.callsign, hsCfg.module);
    } else if (len >= 4 && memcmp(buf, "PING", 4) == 0 && refResolved && udp.remoteIP() == refIp) {
      refConnected = true;
      lastPingMs = millis();
      sendReflectorPong();
    } else if (len >= M17_UDP_PKT_LEN && memcmp(buf, "M17 ", 4) == 0) {
      uint8_t nextHead = (netToRfHead + 1) % QUEUE_SLOTS;
      if (nextHead != netToRfTail && modeClaim(MODE_M17, false)) {
        memcpy(netToRfQueue[netToRfHead], buf, M17_UDP_PKT_LEN);
        netToRfHead = nextHead;
      }
    } else if (len >= 36 && len <= M17P_MAX_UDP_LEN && memcmp(buf, "M17P", 4) == 0) {
      if (netPktUdpInLen == 0 && modeClaim(MODE_M17, false)) {
        memcpy(netPktUdpIn, buf, len);
        netPktUdpInLen = (uint16_t)len;
      }
    }
  }
  uint32_t now = millis();
  if (refConnected && (now - lastPingMs > 30000)) {
    refConnected = false;
    refRetryMs = 5000;
    snprintf(refWhy, sizeof(refWhy), "the reflector stopped answering");
    Serial.println("[M17] Reflector timeout, reconnecting...");
  }
  if (!refConnected && hsCfg.refLink && (now - lastConnAttemptMs > refRetryMs)) {
    sendReflectorConn();
  }
}
#if HS_DSTAR
// ============================================================================
// 10b. D-STAR NETWORK: REFLECTOR LINK (DExtra, D-Plus, DCS) AND CALLSIGN ROUTING (ircDDB + G2)
//      The packets are built in dstar_proto.c, the ircDDB client is ircddb.c; this part moves them over WiFi.
//      Everything here runs in the loop, except dsNetTask (TCP: ircDDB and the REF registration).
// ============================================================================
#define DS_ROUTING_ON     (HS_DSTAR_ROUTING && hsCfg.dsRoute)
#ifndef DS_AUTH_HOST
#define DS_AUTH_HOST      "auth.dstargateway.org"   // registration for the REF reflectors
#define DS_AUTH_PORT      20001
#endif
#ifndef DS_IRC_PORT
#define DS_IRC_PORT       9007
#endif
#define DS_AUTH_AGAIN_MS  21600000UL    // the registration is repeated every 6 hours
#define DS_AUTH_RETRY_MS  600000UL
#define DS_HOLD_FRAMES    42U           // voice kept while the called station is looked up
#define DS_LOOKUP_MS      6000U

WiFiUDP udpDs;                              // reflector
WiFiUDP udpG2;                              // routed calls, port 40000
static IPAddress dsIp;
static bool dsResolved = false;
static bool dsConnected = false;
static uint32_t dsLastRxMs = 0, dsLastPollMs = 0, dsLastConnMs = 0;
static uint32_t dsRetryMs = 5000;           // time to the next connect request
static unsigned int dsTries = 0;            // requests since the last answer
static char dsWhy[112] = "starting";        // why there is no link, for the web page

// the call from the radio
#define DS_TO_NONE        0
#define DS_TO_REF         1
#define DS_TO_G2          2
#define DS_TO_LOOKUP      3                 // the called station is being looked up
static int      dsRfDest = DS_TO_NONE;
static uint8_t  dsRfHdr[DSL_HDR_BYTES];
static char     dsRfUr[8];                  // UR as the radio sent it
static uint16_t dsRfStreamId = 0;
static uint8_t  dsRfLastSeq = 0;
static uint32_t dsRfCount = 0;              // frames sent
static bool     dsRfEnded = false;          // the radio stopped while the lookup was running
static struct { uint8_t seq; uint8_t data[12]; } dsHold[DS_HOLD_FRAMES];
static unsigned int dsHoldCount = 0;        // all frames since the start; the last DS_HOLD_FRAMES are kept
static uint32_t dsLookupMs = 0;
static bool     dsLookupAsked = false;      // the address was asked for as well
static char     dsLookupRptr[9] = "";       // the repeater, when it is known
static IPAddress dsG2Ip;

// the call from the network
static uint16_t dsNetStreamId = 0;
static bool dsNetStreamOpen = false;
static bool dsNetFromG2 = false;
static uint32_t dsNetLastMs = 0;

// shared with dsNetTask
static IrcDdb dsIrc;                                // use it only between dsIrcLock() and dsIrcUnlock()
static SemaphoreHandle_t dsIrcMutex = NULL;
static volatile bool dsIrcRestart = false;          // settings changed: sign in again
static volatile int  dsAuthState = 0;               // 0 = not done, 1 = wanted, 2 = done, 3 = failed
static volatile uint32_t dsAuthMs = 0;
static char dsAuthIp[17] = "";                      // address of the reflector, from the registration server
static char dsAuthRef[9] = "";                      // the reflector it was asked for
static char dsRouteLast[80] = "";                   // the last routed call, for the web page

static void dsIrcLock(void)
{
    xSemaphoreTake(dsIrcMutex, portMAX_DELAY);
}

static void dsIrcUnlock(void)
{
    xSemaphoreGive(dsIrcMutex);
}

// ---- what is linked ----

static DslProto dsProto(void)
{
    if (hsCfg.dsProt >= 1 && hsCfg.dsProt <= 3)
    {
        return (DslProto)(hsCfg.dsProt - 1);
    }
    if (strncasecmp(hsCfg.dsName, "REF", 3) == 0)
    {
        return DSL_DPLUS;
    }
    return strncasecmp(hsCfg.dsName, "DCS", 3) == 0 ? DSL_DCS : DSL_DEXTRA;
}

static const char* dsProtoName(void)
{
    const DslProto p = dsProto();

    return p == DSL_DPLUS ? "D-Plus" : (p == DSL_DCS ? "DCS" : "DExtra");
}

// 0 or the usual port of any of the protocols: the port follows the protocol
static bool dsPortUsual(uint16_t port)
{
    return port == 0 || port == dslPort(DSL_DEXTRA) || port == dslPort(DSL_DPLUS) || port == dslPort(DSL_DCS);
}

static uint16_t dsPort(void)
{
    return dsPortUsual(hsCfg.dsPort) ? dslPort(dsProto()) : hsCfg.dsPort;
}

// The registration is for the REF reflectors themselves, not for an XLX that speaks D-Plus
static bool dsNeedsAuth(void)
{
    return HS_DSTAR_REF && hsCfg.dsEn && hsCfg.dsLink && dsProto() == DSL_DPLUS && strncasecmp(hsCfg.dsName, "REF", 3) == 0;
}

static void dsMyCall(uint8_t out[8])
{
    char c[9];

    dsCall8(c, hsCfg.callsign, ' ');
    memcpy(out, c, 8);
}

static void dsRefCall(uint8_t out[8])
{
    char c[9];

    dsCall8(c, hsCfg.dsName, ' ');
    memcpy(out, c, 8);
}

static void dsUdpOpen(void)
{
    static uint16_t open = 0;
    static bool openG2 = false;
    const uint16_t want = hsCfg.dsEn ? dsPort() : 0;
    const bool wantG2 = hsCfg.dsEn && DS_ROUTING_ON;

    if (want != open)
    {
        if (open != 0)
        {
            udpDs.stop();
        }
        if (want != 0)
        {
            udpDs.begin(want);
        }
        open = want;
    }
    if (wantG2 != openG2)
    {
        if (wantG2)
        {
            udpG2.begin(dslPort(DSL_G2));
        }
        else
        {
            udpG2.stop();
        }
        openG2 = wantG2;
    }
}

static void dsUdpSend(const uint8_t* data, size_t len)
{
    udpDs.beginPacket(dsIp, dsPort());
    udpDs.write(data, len);
    udpDs.endPacket();
}

static String dsStatusText(void)
{
    if (!hsCfg.dsEn)
    {
        return String("Off");
    }
    if (dsConnected)
    {
        return String("Linked to ") + hsCfg.dsName + " module " + String(hsCfg.dsRefMod) + " (" + dsProtoName() + ")";
    }
    if (!hsCfg.dsLink)
    {
        return String("Unlinked");
    }
    return String("Not linked: ") + dsWhy;
}

static String dsRouteStatusText(void)
{
    if (!hsCfg.dsEn || !DS_ROUTING_ON)
    {
        return String("Off");
    }
    if (dsIrcMutex == NULL)
    {
        return String("Starting");
    }

    String s;

    dsIrcLock();
    if (ircddbReady(&dsIrc))
    {
        s = String("Signed in as ") + dsIrc.nick + ", " + String((unsigned int)(dsIrc.count + dsIrc.dropped)) + " gateways on line";
    }
    else if (dsIrc.state != IRCDDB_OFF)
    {
        s = dsIrc.state == IRCDDB_USERS ? "Signing in: reading the list of gateways" : "Signing in";
    }
    else
    {
        s = String("Not signed in: ") + (dsIrc.why[0] != '\0' ? dsIrc.why : "connecting");
    }
    dsIrcUnlock();
    if (dsRouteLast[0] != '\0')
    {
        s += String(". ") + dsRouteLast;
    }
    return s;
}

// ---- TCP: the registration for REF reflectors, and ircDDB ----

static void dsAuthRun(void)
{
    WiFiClient c;
    uint8_t buf[256];
    uint8_t call[8];
    char want[9];
    DslAuthReader rd;
    uint32_t last = millis();

    portENTER_CRITICAL(&cfgMux);
    dsMyCall(call);
    dsTrim(want, hsCfg.dsName, strlen(hsCfg.dsName));
    portEXIT_CRITICAL(&cfgMux);
    dslAuthStart(&rd, want);
    Serial.printf("[D-STAR] Registering %.8s with %s\n", (const char*)call, DS_AUTH_HOST);
    if (c.connect(DS_AUTH_HOST, DS_AUTH_PORT, 10000))
    {
        c.write(buf, dslAuthRequest(call, buf));
        while (!rd.bad)
        {
            const int n = c.available() > 0 ? c.read(buf, sizeof(buf)) : 0;

            if (n > 0)
            {
                dslAuthFeed(&rd, buf, (size_t)n);
                last = millis();
                vTaskDelay(pdMS_TO_TICKS(2));           // as below: the core has to be idle now and then
            }
            else if (!c.connected() || millis() - last > (rd.records > 0 ? 2000U : 10000U))
            {
                break;
            }
            else
            {
                vTaskDelay(pdMS_TO_TICKS(10));
            }
        }
        c.stop();
    }
    strlcpy(dsAuthRef, want, sizeof(dsAuthRef));
    strlcpy(dsAuthIp, rd.found ? rd.ip : "", sizeof(dsAuthIp));
    Serial.printf("[D-STAR] Registration: %s, %u entries, %s %s\n", rd.records > 0 ? "answered" : "no answer", rd.records, want,
                  rd.found ? rd.ip : "is not in the list");
    dsAuthMs = millis();
    __sync_synchronize();
    dsAuthState = rd.records > 0 ? 2 : 3;
}

static void dsNetTask(void*)
{
    static WiFiClient irc;
    static char buf[512];
    bool open = false;
    uint32_t nextTry = millis();
    unsigned int fails = 0;

    for (;;)
    {
        const bool net = WiFi.status() == WL_CONNECTED;
        const bool want = net && hsCfg.dsEn && DS_ROUTING_ON;
        size_t n = 0;

        if (HS_DSTAR_REF && net && dsAuthState == 1)
        {
            dsAuthRun();
        }
        if (open && (!want || dsIrcRestart))
        {
            irc.print("QUIT :off\r\n");
            irc.stop();
            open = false;
            dsIrcLock();
            ircddbClosed(&dsIrc, "off");
            dsIrcUnlock();
            nextTry = millis();
        }
        if (!open)
        {
            if (dsIrcRestart)
            {
                dsIrcRestart = false;
                nextTry = millis();
                fails = 0;
            }
            if (!want || (int32_t)(millis() - nextTry) < 0)
            {
                vTaskDelay(pdMS_TO_TICKS(200));
                continue;
            }

            char host[64], call[10];

            portENTER_CRITICAL(&cfgMux);
            memcpy(host, hsCfg.dsIrcHost, sizeof(host));
            memcpy(call, hsCfg.callsign, sizeof(call));
            portEXIT_CRITICAL(&cfgMux);
            Serial.printf("[ircDDB] Connecting to %s\n", host);
            open = irc.connect(host, DS_IRC_PORT, 10000);
            dsIrcLock();
            ircddbInit(&dsIrc, call, "1.2.4 OpenMT_ESP32_2.5", esp_random());
            if (open)
            {
                irc.setNoDelay(true);
                ircddbConnected(&dsIrc, millis());
            }
            else
            {
                ircddbClosed(&dsIrc, "the ircDDB server cannot be reached");
            }
            dsIrcUnlock();
            if (!open)
            {
                fails++;
                nextTry = millis() + (fails < 4 ? 30000UL : 180000UL);
                Serial.println("[ircDDB] No connection");
                continue;
            }
        }

        const int got = irc.available() > 0 ? irc.read((uint8_t*)buf, sizeof(buf)) : 0;
        const bool lost = got <= 0 && !irc.connected();

        dsIrcLock();
        const bool before = ircddbReady(&dsIrc);
        if (got > 0)
        {
            ircddbFeed(&dsIrc, buf, (size_t)got, millis());
        }
        const bool alive = !lost && ircddbTick(&dsIrc, millis());
        const bool ready = ircddbReady(&dsIrc);
        if (ready && !before)
        {
            char me[9];

            dsCall8(me, hsCfg.callsign, hsCfg.dsLocMod);
            ircddbSoftware(&dsIrc, me, "OpenMT_ESP32");
            fails = 0;
        }
        if (!alive)
        {
            ircddbClosed(&dsIrc, "the connection was closed");
        }
        else
        {
            n = ircddbOutput(&dsIrc, buf, sizeof(buf));
        }
        const unsigned int count = (unsigned int)dsIrc.count;
        dsIrcUnlock();

        if (ready && !before)
        {
            Serial.printf("[ircDDB] Signed in, %u gateways on line, free memory %u\n", count, (unsigned int)ESP.getFreeHeap());
        }
        if (n > 0)
        {
            irc.write((const uint8_t*)buf, n);
        }
        if (!alive)
        {
            irc.stop();
            open = false;
            fails++;
            nextTry = millis() + (fails < 4 ? 30000UL : 180000UL);
            Serial.printf("[ircDDB] Closed: %s\n", dsIrc.why);
        }
        else
        {
            // Always a pause, also while the user list comes in: with the receivers on the same core the list takes
            // seconds, and a core that is never idle for 5 s is restarted by the watchdog
            vTaskDelay(pdMS_TO_TICKS(got > 0 ? 2 : 10));
        }
    }
}

// Started when it is needed for the first time: its stack is memory that others can use until then
static void dsNetTaskStart(void)
{
    static bool started = false;

    if (started || !(hsCfg.dsEn && (DS_ROUTING_ON || dsAuthState == 1)))
    {
        return;
    }
    if (!HS_DSTAR_TCP)
    {
        return;
    }
    started = true;
    dsIrcMutex = xSemaphoreCreateMutex();
    xTaskCreatePinnedToCore(dsNetTask, "DS_NET", 8192, NULL, 1, NULL, 0);
}

// ---- reflector link ----

static void dsSendConn(void)
{
    char host[64];
    size_t n = 0;

    dsLastConnMs = millis();
    dsRetryMs = 5000;
    if (!(dsProto() == DSL_DPLUS ? HS_DSTAR_REF : (dsProto() == DSL_DCS ? HS_DSTAR_DCS : HS_DSTAR_REFLECTOR)))
    {
        snprintf(dsWhy, sizeof(dsWhy), "this sketch was built without %s", dsProtoName());
        dsRetryMs = 60000;
        return;
    }

    // only what a host name can have: blanks are easily pasted along with it
    for (const char* c = hsCfg.dsHost; *c != '\0' && n < sizeof(host) - 1; c++)
    {
        if (isalnum((unsigned char)*c) || *c == '.' || *c == '-')
        {
            host[n++] = *c;
        }
    }
    host[n] = '\0';

    if (dsNeedsAuth())
    {
        const bool asked = strcasecmp(dsAuthRef, hsCfg.dsName) == 0;

        if (dsAuthState == 0 || (dsAuthState >= 2 && !asked))
        {
            dsAuthState = 1;
        }
        if (dsAuthState == 1)
        {
            snprintf(dsWhy, sizeof(dsWhy), "registering the callsign for the REF reflectors");
            dsRetryMs = 500;
            return;
        }
        if (n == 0 && dsAuthIp[0] != '\0')
        {
            strlcpy(host, dsAuthIp, sizeof(host));
            n = strlen(host);
        }
    }
    if (n == 0 && strlen(hsCfg.dsName) == 6 && (strncasecmp(hsCfg.dsName, "REF", 3) == 0 || strncasecmp(hsCfg.dsName, "DCS", 3) == 0))
    {
        snprintf(host, sizeof(host), "%s.%s", hsCfg.dsName, toupper((unsigned char)hsCfg.dsName[0]) == 'R' ? "dstargateway.org" : "xreflector.net");
        for (char* c = host; *c != '\0'; c++)
        {
            *c = (char)tolower((unsigned char)*c);
        }
        n = strlen(host);
    }
    if (n == 0)
    {
        snprintf(dsWhy, sizeof(dsWhy), "no reflector host is set");
        dsRetryMs = 60000;
        Serial.println("[D-STAR] No reflector host is set: enter one on the web page");
        return;
    }
    if (!dsResolved || dsTries % 12 == 0)   // looked up again now and then: the address can change
    {
        dsResolved = WiFi.hostByName(host, dsIp);
        if (!dsResolved)
        {
            snprintf(dsWhy, sizeof(dsWhy), "host %.40s was not found", host);
            dsRetryMs = 15000;
            Serial.printf("[D-STAR] Host '%s' was not found (DNS)\n", host);
            return;
        }
    }

    static uint8_t p[DSL_MAX_PACKET];
    uint8_t me[8], ref[8];

    dsMyCall(me);
    dsRefCall(ref);
    dsUdpSend(p, dslConnect(dsProto(), me, hsCfg.dsLocMod, ref, hsCfg.dsRefMod, p));
    dsTries++;
    if (dsTries <= 3 || dsTries % 12 == 0)
    {
        Serial.printf("[D-STAR] %s connect request %u to %s (%s) port %u: %.7s%c -> %.7s%c\n", dsProtoName(), dsTries, host,
                      dsIp.toString().c_str(), (unsigned)dsPort(), (const char*)me, hsCfg.dsLocMod, (const char*)ref, hsCfg.dsRefMod);
    }
    if (dsTries == 4)
    {
        Serial.printf("[D-STAR] No answer: does the reflector speak %s on this port, and is it on the air?\n", dsProtoName());
    }
    snprintf(dsWhy, sizeof(dsWhy), dsTries > 1 ? "no %s answer from %.40s port %u" : "%s request sent to %.40s port %u", dsProtoName(), host,
             (unsigned)dsPort());
}

static void dsSendUnlink(void)
{
    uint8_t p[DSL_MAX_PACKET];
    uint8_t me[8], ref[8];

    dsMyCall(me);
    dsRefCall(ref);

    const size_t n = dslUnlink(dsProto(), me, hsCfg.dsLocMod, ref, p);

    dsUdpSend(p, n);
    dsUdpSend(p, n);                            // a lost one would leave the link open for a while
}

static void dsSendPoll(void)
{
    uint8_t p[32];
    uint8_t me[8], ref[8];

    dsMyCall(me);
    dsRefCall(ref);
    dsUdpSend(p, dslPoll(dsProto(), me, hsCfg.dsLocMod, ref, hsCfg.dsRefMod, p));
    dsLastPollMs = millis();
}

// ---- a call from the radio ----

static void dsCallSend(const uint8_t* p, size_t n)
{
    if (dsRfDest == DS_TO_G2)
    {
        udpG2.beginPacket(dsG2Ip, dslPort(DSL_G2));
        udpG2.write(p, n);
        udpG2.endPacket();
    }
    else if (n > 0)
    {
        dsUdpSend(p, n);
    }
}

static void dsCallStart(void)
{
    uint8_t p[64];
    const size_t n = dslHeader(dsRfDest == DS_TO_G2 ? DSL_G2 : dsProto(), dsRfHdr, dsRfStreamId, p);

    dsRfCount = 0;
    for (int i = 0; n > 0 && i < 5; i++)        // the header is repeated: a lost one would lose the whole call
    {
        dsCallSend(p, n);
    }
}

static void dsCallVoice(const uint8_t* frame12, uint8_t seq, bool last)
{
    uint8_t p[100];

    dsCallSend(p, dslVoice(dsRfDest == DS_TO_G2 ? DSL_G2 : dsProto(), dsRfHdr, frame12, seq, last, dsRfStreamId, dsRfCount, p));
    dsRfCount++;
    dsRfLastSeq = seq;
}

static void dsCallEnd(void)
{
    dsCallVoice(NULL, (uint8_t)((dsRfLastSeq + 1U) % 21U), true);
    dsRfDest = DS_TO_NONE;
}

// Tells the network who was heard here: this is how others find a station of this hotspot
static void dsAnnounce(const char* dest)
{
    char when[24], me[9], gw[9], to[9];
    static const uint8_t flags[3] = { 0, 0, 0 };
    const time_t t = time(NULL);
    struct tm u;

    if (!DS_ROUTING_ON || dsIrcMutex == NULL)
    {
        return;
    }
    gmtime_r(&t, &u);
    if (u.tm_year < 124)                        // no network time yet
    {
        return;
    }
    strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &u);
    dsCall8(me, hsCfg.callsign, hsCfg.dsLocMod);
    dsCall8(gw, hsCfg.callsign, 'G');
    snprintf(to, sizeof(to), "%-8.8s", dest);
    dsIrcLock();
    ircddbHeard(&dsIrc, when, (const char*)dsRfHdr + 27, (const char*)dsRfHdr + 35, dsRfUr, me, gw, flags, to);
    dsIrcUnlock();
}

// Where a call goes.  0 = reflector, 1 = station or group (key: its callsign), 2 = repeater (key: its callsign and module)
static int dsRouteKind(const char* ur, char key[9])
{
    memcpy(key, ur, 8);
    key[8] = '\0';
    if (strncmp(key, "CQCQCQ", 6) == 0 || strncmp(key, "       ", 7) == 0)
    {
        return 0;                               // a call to all, or a command for a repeater (seven blanks and a letter)
    }
    if (key[0] == '/')                          // "/N0CALLB": repeater N0CALL, module B
    {
        memmove(key, key + 1, 6);
        key[6] = ' ';
        return key[7] == ' ' ? 0 : 2;
    }
    if (key[7] == 'L' || key[7] == 'U')
    {
        return 0;                               // link and unlink commands for a repeater
    }
    if (strncmp(key, "REF", 3) == 0 || strncmp(key, "XRF", 3) == 0 || strncmp(key, "DCS", 3) == 0 || strncmp(key, "XLX", 3) == 0)
    {
        return 0;
    }
    return 1;
}

static void dsRouteFail(const char* why)
{
    char ur[10];

    dsTrim(ur, dsRfUr, 8);
    dsRfDest = DS_TO_NONE;
    snprintf(dsRouteLast, sizeof(dsRouteLast), "Last call to %s: %s", ur, why);
    Serial.printf("[ROUTE] %s: %s\n", ur, why);
    dsAnnounce("");
}

// The lookup has a repeater: find its gateway and send what was kept
static void dsRouteTry(void)
{
    char gw[9], me[9], ur[10];
    uint8_t ip[4];
    bool ok, wait = false;

    dsCall8(me, hsCfg.callsign, hsCfg.dsLocMod);
    if (memcmp(dsLookupRptr, me, 8) == 0)
    {
        dsRouteFail("last heard on this hotspot");
        return;
    }
    dsIrcLock();
    ok = ircddbRoute(&dsIrc, dsLookupRptr, gw, ip);
    if (!ok && !dsLookupAsked)
    {
        dsLookupAsked = true;
        ircddbAsk(&dsIrc, dsLookupRptr);
    }
    if (!ok)
    {
        wait = ircddbAsking(&dsIrc);
    }
    dsIrcUnlock();
    if (wait)
    {
        return;
    }
    if (!ok)
    {
        char why[40];

        snprintf(why, sizeof(why), "%s is not on line", dsLookupRptr);
        dsRouteFail(why);
        return;
    }

    dsG2Ip = IPAddress(ip[0], ip[1], ip[2], ip[3]);
    memcpy(dsRfHdr + 3, dsLookupRptr, 8);       // RPT2 = the repeater, RPT1 = its gateway
    memcpy(dsRfHdr + 11, gw, 8);
    dstarHeaderCrc(dsRfHdr);
    dsRfDest = DS_TO_G2;
    dsTrim(ur, dsRfUr, 8);
    snprintf(dsRouteLast, sizeof(dsRouteLast), "Last call to %s: sent to %s", ur, dsLookupRptr);
    Serial.printf("[ROUTE] %s -> %s at %s\n", ur, dsLookupRptr, dsG2Ip.toString().c_str());
    dsAnnounce(dsLookupRptr);
    dsCallStart();

    // from a frame with sync data on, so the other side is in step at once
    unsigned int i = dsHoldCount > DS_HOLD_FRAMES ? dsHoldCount - DS_HOLD_FRAMES : 0;

    for (unsigned int k = i; k < dsHoldCount; k++)
    {
        if (dsHold[k % DS_HOLD_FRAMES].seq == 0)
        {
            i = k;
            break;
        }
    }
    for (; i < dsHoldCount; i++)
    {
        dsCallVoice(dsHold[i % DS_HOLD_FRAMES].data, dsHold[i % DS_HOLD_FRAMES].seq, false);
    }
    if (dsRfEnded)
    {
        dsCallEnd();
    }
}

static void dsRouteService(void)
{
    if (dsRfDest != DS_TO_LOOKUP)
    {
        return;
    }
    if (dsLookupRptr[0] == '\0')
    {
        bool done, ok;

        dsIrcLock();
        done = dsIrc.findDone;
        ok = dsIrc.findOk;
        if (done && ok)
        {
            memcpy(dsLookupRptr, dsIrc.findRptr, sizeof(dsLookupRptr));
        }
        dsIrcUnlock();
        if (done && !ok)
        {
            dsRouteFail("not known on the network");
            return;
        }
    }
    if (dsLookupRptr[0] != '\0')
    {
        dsRouteTry();
    }
    if (dsRfDest == DS_TO_LOOKUP && millis() - dsLookupMs > DS_LOOKUP_MS)
    {
        dsRouteFail("no answer from the network");
    }
}

static void dsRfStart(const DsEvent* e)
{
    char key[9];
    int kind;

    if (dsRfDest == DS_TO_REF || dsRfDest == DS_TO_G2)
    {
        dsCallEnd();                            // the end of the call before was lost
    }
    memcpy(dsRfHdr, e->data, DSL_HDR_BYTES);
    memcpy(dsRfUr, dsRfHdr + 19, 8);
    memset(dsRfHdr, 0x00, 3);
    dsRfStreamId = (uint16_t)esp_random();
    if (dsRfStreamId == 0)
    {
        dsRfStreamId = 1;
    }
    dsRfLastSeq = 20;
    dsRfEnded = false;
    dsHoldCount = 0;
    dsRfDest = DS_TO_NONE;

    kind = DS_ROUTING_ON ? dsRouteKind(dsRfUr, key) : 0;
    if (kind == 0)
    {
        char dest[9];

        dsCall8(dest, dsConnected ? hsCfg.dsName : "", dsConnected ? hsCfg.dsRefMod : ' ');
        dsAnnounce(dest);
        if (dsConnected)
        {
            memcpy(dsRfHdr + 19, "CQCQCQ  ", 8);
            dstarHeaderCrc(dsRfHdr);
            dsRfDest = DS_TO_REF;
            dsCallStart();
        }
        return;
    }

    bool ok = false;

    dsRfDest = DS_TO_LOOKUP;
    dsLookupMs = millis();
    dsLookupAsked = false;
    dsLookupRptr[0] = '\0';
    if (dsIrcMutex != NULL)
    {
        dsIrcLock();
        ok = kind == 2 ? ircddbReady(&dsIrc) : ircddbFind(&dsIrc, key);
        dsIrcUnlock();
    }
    if (!ok)
    {
        dsRouteFail("not signed in");
        return;
    }
    if (kind == 2)
    {
        memcpy(dsLookupRptr, key, sizeof(dsLookupRptr));
        memcpy(dsRfHdr + 19, "CQCQCQ  ", 8);
        dsRouteTry();
    }
}

// radio -> network: everything the DSP task has decoded since the last call
static void dsDrainRfEvents(void)
{
    DsEvent e;

    while (dsEvPop(dsRfQ, &dsRfHead, &dsRfTail, &e))
    {
        if (e.type == DS_EV_HEADER)
        {
            dsRfStart(&e);
        }
        else if (dsRfDest == DS_TO_LOOKUP)
        {
            if (e.type == DS_EV_FRAME && !dsRfEnded)
            {
                dsHold[dsHoldCount % DS_HOLD_FRAMES].seq = e.seq;
                memcpy(dsHold[dsHoldCount % DS_HOLD_FRAMES].data, e.data, 12);
                dsHoldCount++;
            }
            else if (e.type == DS_EV_END)
            {
                dsRfEnded = true;
            }
        }
        else if (dsRfDest != DS_TO_NONE)
        {
            if (e.type == DS_EV_FRAME)
            {
                dsCallVoice(e.data, e.seq, false);
            }
            else if (e.type == DS_EV_END)
            {
                dsCallEnd();
            }
        }
    }
}

// ---- a call from the network ----

static bool dsNetStart(const DslPacket* k, bool g2)
{
    if (dsNetStreamOpen && (millis() - dsNetLastMs) < 2000U)
    {
        return false;                       // repeated header of the call that is running, or a second call
    }
    if (dsTxActive || rfReceiving() || !modeClaim(MODE_DSTAR, false))
    {
        return false;                       // the radio is busy: RF has priority
    }

    const uint8_t* h = k->hdr;              // flags 3, RPT2 8, RPT1 8, UR 8, MY 8, suffix 4, CRC 2
    char rpt1[9], rpt2[9], ur[9], my[9], sfx[5];

    dsCall8(rpt1, hsCfg.callsign, hsCfg.dsLocMod);
    dsCall8(rpt2, hsCfg.callsign, 'G');
    memcpy(ur, h + 19, 8);
    ur[8] = '\0';
    memcpy(my, h + 27, 8);
    my[8] = '\0';
    memcpy(sfx, h + 35, 4);
    sfx[4] = '\0';
    dstarHeaderSet(&dsNetHdr, rpt2, rpt1, ur, my, sfx);
    memcpy(dsNetHdr.flags, h, 3);
    dsNetStreamId = k->sid;
    dsNetStreamOpen = true;
    dsNetFromG2 = g2;
    dsNetLastMs = millis();
    dsNetReject = false;
    dsNetHead = dsNetTail = 0;              // nothing of an earlier call is left
    __sync_synchronize();
    dsNetHdrPending = true;
    return true;
}

static void dsNetVoice(const DslPacket* k, bool g2)
{
    if (!dsNetStreamOpen || k->sid != dsNetStreamId || g2 != dsNetFromG2)
    {
        return;
    }
    if (dsNetReject)
    {
        dsNetStreamOpen = false;
        return;
    }
    DsEvent e;

    memset(&e, 0, sizeof(e));
    e.type = DS_EV_FRAME;
    e.seq = (uint8_t)(k->seq | (k->last ? 0x40U : 0x00U));
    memcpy(e.data, k->frame, 12);
    dsEvPush(dsNetQ, &dsNetHead, &dsNetTail, &e);
    dsNetLastMs = millis();
    modeClaim(MODE_DSTAR, false);
    if (k->last)
    {
        dsNetStreamOpen = false;
    }
}

static void dsHandleReflector(const uint8_t* buf, size_t len)
{
    const DslProto proto = dsProto();
    DslPacket k;

    switch (dslParse(proto, buf, len, &k))
    {
        case DSL_ACK:
            dsConnected = true;
            dsTries = 0;
            dsLastRxMs = millis();
            dsLastPollMs = millis();
            Serial.printf("[D-STAR] Linked to %s module %c (%s)\n", hsCfg.dsName, hsCfg.dsRefMod, dsProtoName());
            break;

        case DSL_NAK:
            dsConnected = false;
            dsLastConnMs = millis();
            dsRetryMs = 120000;             // reflectors block an address that keeps asking
            snprintf(dsWhy, sizeof(dsWhy), "refused by the reflector (%s), next try in 2 minutes",
                     dsNeedsAuth() ? "is the callsign registered for D-STAR gateways?" : "callsign or module");
            Serial.printf("[D-STAR] Reflector refused the link: callsign %s, module %c. Next try in 2 minutes\n", hsCfg.callsign, hsCfg.dsRefMod);
            if (proto == DSL_DPLUS)
            {
                dsSendUnlink();
            }
            break;

        case DSL_LOGIN:                     // D-Plus: now the callsign
            if (!dsConnected)
            {
                uint8_t p[32], me[8];

                dsMyCall(me);
                dsUdpSend(p, dslLogin(me, p));
            }
            break;

        case DSL_POLL:
            dsLastRxMs = millis();
            break;

        case DSL_UNLINKED:
            if (dsConnected)
            {
                dsConnected = false;
                dsLastConnMs = millis();
                dsRetryMs = 15000;
                snprintf(dsWhy, sizeof(dsWhy), "the reflector ended the link");
            }
            Serial.println("[D-STAR] Unlinked");
            break;

        case DSL_HEADER:
            dsLastRxMs = millis();
            if (proto == DSL_DPLUS)         // a REF reflector sends the calls of all its modules
            {
                char ref[9];

                dsCall8(ref, hsCfg.dsName, hsCfg.dsRefMod);
                // number and module only: an XLX calls itself REF or XRF here
                if (memcmp(k.hdr + 6, ref + 3, 5) != 0 && memcmp(k.hdr + 14, ref + 3, 5) != 0)
                {
                    break;
                }
            }
            dsNetStart(&k, false);
            break;

        case DSL_VOICE:
            dsLastRxMs = millis();
            if (k.hasHdr && k.seq == 0 && !k.last && !(dsNetStreamOpen && k.sid == dsNetStreamId))
            {
                dsNetStart(&k, false);      // DCS: the header comes with every frame
            }
            dsNetVoice(&k, false);
            break;

        default:
            if (!dsConnected)
            {
                Serial.printf("[D-STAR] Answer of %u bytes that is not a %s reply (first byte %02X)\n", (unsigned int)len, dsProtoName(), buf[0]);
            }
            break;
    }
}

static void dsHandleG2(const uint8_t* buf, size_t len)
{
    DslPacket k;
    const DslType t = dslParse(DSL_G2, buf, len, &k);

    if (t == DSL_VOICE)
    {
        dsNetVoice(&k, true);
    }
    else if (t == DSL_HEADER && k.hdr[0] != 0x01)       // 0x01: the called repeater says it is busy
    {
        char me[9];

        dsCall8(me, hsCfg.callsign, hsCfg.dsLocMod);
        if (memcmp(k.hdr + 3, me, 8) == 0 && dsNetStart(&k, true))
        {
            snprintf(dsRouteLast, sizeof(dsRouteLast), "Last call from %.8s", (const char*)k.hdr + 27);
            Serial.printf("[ROUTE] Call from %.8s at %s\n", (const char*)k.hdr + 27, udpG2.remoteIP().toString().c_str());
        }
    }
}

void pollDstarUdp(void)
{
    static uint8_t buf[128];

    if (!hsCfg.dsEn || WiFi.status() != WL_CONNECTED)
    {
        dsConnected = false;
        dsRfDest = DS_TO_NONE;
        return;
    }
    dsNetTaskStart();
    dsDrainRfEvents();
    if (HS_DSTAR_ROUTING)
    {
        dsRouteService();
    }
    if (dsNetStreamOpen && dsNetReject)
    {
        dsNetStreamOpen = false;
    }

    int size = udpDs.parsePacket();

    if (size > 0)
    {
        memset(buf, 0, sizeof(buf));
        if (udpDs.read(buf, sizeof(buf)) > 0 && hsCfg.dsLink)       // unlinked: what still arrives is not for us any more
        {
            dsHandleReflector(buf, (size_t)size);
        }
    }
    if (DS_ROUTING_ON)
    {
        size = udpG2.parsePacket();
        if (size > 0)
        {
            memset(buf, 0, sizeof(buf));
            if (udpG2.read(buf, sizeof(buf)) > 0)
            {
                dsHandleG2(buf, (size_t)size);
            }
        }
    }

    uint32_t now = millis();

    if (dsNetStreamOpen && (now - dsNetLastMs) > 2000U)
    {
        dsNetStreamOpen = false;
    }
    if (dsConnected && (now - dsLastRxMs) > 30000U)
    {
        dsConnected = false;
        dsRetryMs = 5000;
        snprintf(dsWhy, sizeof(dsWhy), "the reflector stopped answering");
        Serial.println("[D-STAR] Reflector timeout, reconnecting...");
    }
    if (dsConnected && (now - dsLastPollMs) > (dsProto() == DSL_DPLUS ? 1000U : (dsProto() == DSL_DCS ? 5000U : 3000U)))
    {
        dsSendPoll();
    }
    if (dsAuthState >= 2 && dsNeedsAuth() && now - dsAuthMs > (dsAuthState == 2 ? DS_AUTH_AGAIN_MS : DS_AUTH_RETRY_MS))
    {
        dsAuthState = 1;
    }
    if (!dsConnected && hsCfg.dsLink && (now - dsLastConnMs) > dsRetryMs)
    {
        dsSendConn();
    }
}
#else
static bool dsConnected = false;
static volatile bool dsIrcRestart = false;
static volatile int dsAuthState = 0;

static bool dsPortUsual(uint16_t)
{
    return true;
}

static String dsStatusText(void)
{
    return String("Off");
}

static String dsRouteStatusText(void)
{
    return String("Off");
}

static void dsUdpOpen(void)
{
}

static void dsLeave(void)
{
}

static void dsStart(void)
{
}
#endif

// ============================================================================
// 10c. YSF, NXDN, P25, DMR: THE SKETCH'S SIDE OF dv_modes.c (memory, WiFi, settings)
// ============================================================================
static const char* const dvKey[DV_COUNT] = { "ysf", "nxdn", "p25", "dmr" };     // names of the settings and on the web page

static const uint16_t dvUsualPort[DV_COUNT] = { 42000, 41400, 41000, 62031 };

#if HS_DV
static const uint16_t dvLocalPort[DV_COUNT] = { 42010, 41410, 41010, 62032 };
static WiFiUDP udpDv[DV_COUNT];
static bool dvOpen[DV_COUNT];
static IPAddress dvIp[DV_COUNT];
static SemaphoreHandle_t dvMutex = NULL;

static uint32_t dvPortMs(void)
{
    return millis();
}

static uint32_t dvPortRandom(void)
{
    return esp_random();
}

static void dvPortLock(void)
{
    xSemaphoreTake(dvMutex, portMAX_DELAY);
}

static void dvPortUnlock(void)
{
    xSemaphoreGive(dvMutex);
}

// Without PSRAM: only as long as WiFi and the web page have enough left
static void* dvPortAlloc(size_t bytes)
{
    return bigAlloc(bytes, WiFi.status() == WL_CONNECTED ? 45000U : 100000U);
}

static void dvPortLog(const char* text)
{
    Serial.println(text);
}

static void dvPortHeard(DvMode m, const char* who, bool net)
{
    if (who == NULL)
    {
        heardEnd(net, millis());
        return;
    }
    recordHeard(who, net ? "Net -> RF" : "RF -> Net", dvModeName(m));
}

static bool dvPortClaim(DvMode m, bool rf)
{
    return modeClaim((int)m, rf);
}

static bool dvPortResolve(DvMode m, const char* host)
{
    char h[64];
    size_t n = 0;

    for (const char* c = host; *c != '\0' && n < sizeof(h) - 1; c++)
    {
        if (isalnum((unsigned char)*c) || *c == '.' || *c == '-')
        {
            h[n++] = *c;
        }
    }
    h[n] = '\0';
    return WiFi.hostByName(h, dvIp[m]);
}

static void dvPortSend(DvMode m, const uint8_t* data, size_t len)
{
    const uint16_t port = hsCfg.dv.mode[m].port;

    if (!dvOpen[m])
    {
        return;
    }
    udpDv[m].beginPacket(dvIp[m], port != 0 ? port : dvUsualPort[m]);
    udpDv[m].write(data, len);
    udpDv[m].endPacket();
}
#endif

static void dvSetup(void)
{
#if HS_DV
    static const DvPort port = { dvPortMs, dvPortRandom, dvPortLock, dvPortUnlock, dvPortAlloc, dvPortLog, dvPortHeard,
                                 dvPortClaim, dvPortResolve, dvPortSend };

    dvMutex = xSemaphoreCreateMutex();
    dvBegin(&port, &hsCfg.dv);
    Serial.printf("[DV] PSRAM: %u bytes free, internal memory: %u\n", (unsigned int)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                  (unsigned int)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
#endif
#if HS_DV || HS_DSTAR_ROUTING
    if (heap_caps_get_total_size(MALLOC_CAP_SPIRAM) == 0)
    {
        Serial.println("**** PSRAM IS OFF: the web page may not come up.  Tools menu, PSRAM: \"OPI PSRAM\", then upload again. ****");
    }
#endif
}

static void pollDv(void)
{
#if HS_DV
    static uint8_t buf[320];

    if (WiFi.status() != WL_CONNECTED)
    {
        return;
    }
    for (int m = 0; m < DV_COUNT; m++)
    {
        const bool want = dvNetOn((DvMode)m);

        if (want != dvOpen[m])
        {
            if (want)
            {
                udpDv[m].begin(dvLocalPort[m]);
            }
            else
            {
                udpDv[m].stop();
            }
            dvOpen[m] = want;
        }
        for (int k = 0; want && k < 10; k++)        // P25 sends nine packets at once
        {
            if (udpDv[m].parsePacket() <= 0)
            {
                break;
            }

            const int len = udpDv[m].read(buf, sizeof(buf));

            if (len > 0 && udpDv[m].remoteIP() == dvIp[m])
            {
                dvReceive((DvMode)m, buf, (size_t)len);
            }
        }
    }
    dvLoop();
#endif
}

static bool dvSame(const DvConfig& a, const DvConfig& b)
{
    for (int m = 0; m < DV_COUNT; m++)
    {
        if (a.mode[m].on != b.mode[m].on || a.mode[m].port != b.mode[m].port || strcmp(a.mode[m].host, b.mode[m].host) != 0)
        {
            return false;
        }
    }
    return strcmp(a.callsign, b.callsign) == 0 && a.nxdnRan == b.nxdnRan && a.nxdnTg == b.nxdnTg && a.p25Nac == b.p25Nac &&
           a.p25Tg == b.p25Tg && a.dmrId == b.dmrId && a.dmrCc == b.dmrCc && strcmp(a.dmrPass, b.dmrPass) == 0 &&
           a.dmrRoute == b.dmrRoute && a.dmrTg == b.dmrTg && a.dmrYsfId == b.dmrYsfId && a.nxdnId == b.nxdnId &&
           a.rxHz == b.rxHz && a.txHz == b.txHz;
}

static void dvApply(void)
{
#if HS_DV
    dvConfigure(&hsCfg.dv);
#endif
}

// The settings of these modes; the preferences are open
static void loadDvConfig(void)
{
    DvConfig* d = &cfgNew.dv;
    size_t n = 0;

    memset(d, 0, sizeof(*d));
    for (; n < 9 && isalnum((unsigned char)cfgNew.callsign[n]); n++)
    {
        d->callsign[n] = (char)toupper((unsigned char)cfgNew.callsign[n]);
    }
    for (int m = 0; m < DV_COUNT; m++)
    {
        const String k = dvKey[m];

        d->mode[m].on = prefs.getBool((k + "en").c_str(), false) && dvModeBuilt((DvMode)m);
        d->mode[m].link = prefs.getBool((k + "lnk").c_str(), true);
        d->mode[m].port = prefs.getUShort((k + "port").c_str(), 0);
        strlcpy(d->mode[m].host, prefs.getString((k + "host").c_str(), "").c_str(), sizeof(d->mode[m].host));
    }
    d->nxdnRan = prefs.getUChar("nxdnran", 1);
    d->nxdnTg = prefs.getUShort("nxdntg", 0);
    d->p25Nac = prefs.getUShort("p25nac", 0x293);
    d->p25Tg = prefs.getUShort("p25tg", 0);
    d->dmrId = prefs.getULong("dmrid", 0);
    d->dmrCc = prefs.getUChar("dmrcc", 1);
    strlcpy(d->dmrPass, prefs.getString("dmrpass", "").c_str(), sizeof(d->dmrPass));
    d->dmrRoute = prefs.getUChar("dmrroute", DMR_TO_DMR);
    if ((d->dmrRoute == DMR_TO_YSF && !HS_CROSS_YSF) || (d->dmrRoute == DMR_TO_NXDN && !HS_CROSS_NXDN) || d->dmrRoute > DMR_TO_NXDN)
    {
        d->dmrRoute = DMR_TO_DMR;
    }
    d->dmrTg = prefs.getULong("dmrxtg", 9);
    d->dmrYsfId = prefs.getULong("dmrysfid", 1);
    d->nxdnId = prefs.getUShort("nxdnid", 0);
    d->rxHz = cfgNew.rxFreqHz;
    d->txHz = cfgNew.txFreqHz;
}

// The same from the web page
static void saveDvConfig(void)
{
    for (int m = 0; m < DV_COUNT; m++)
    {
        const String k = dvKey[m];

        if (!dvModeBuilt((DvMode)m))
        {
            continue;                       // not on the page: keep what is stored
        }
        prefs.putBool((k + "en").c_str(), server.hasArg((k + "en").c_str()));
        if (server.hasArg((k + "host").c_str()))
        {
            prefs.putString((k + "host").c_str(), server.arg((k + "host").c_str()));
        }
        if (server.hasArg((k + "port").c_str()))
        {
            const long port = server.arg((k + "port").c_str()).toInt();

            prefs.putUShort((k + "port").c_str(), port == (long)dvUsualPort[m] ? 0 : (uint16_t)constrain(port, 0, 65535));
        }
    }
    if (server.hasArg("nxdnran")) prefs.putUChar("nxdnran", (uint8_t)constrain(server.arg("nxdnran").toInt(), 0, 63));
    if (server.hasArg("nxdntg")) prefs.putUShort("nxdntg", (uint16_t)constrain(server.arg("nxdntg").toInt(), 0, 65535));
    if (server.hasArg("p25nac")) prefs.putUShort("p25nac", (uint16_t)(strtoul(server.arg("p25nac").c_str(), NULL, 16) & 0xFFFU));
    if (server.hasArg("p25tg")) prefs.putUShort("p25tg", (uint16_t)constrain(server.arg("p25tg").toInt(), 0, 65535));
    if (server.hasArg("dmrid")) prefs.putULong("dmrid", strtoul(server.arg("dmrid").c_str(), NULL, 10));
    if (server.hasArg("dmrcc")) prefs.putUChar("dmrcc", (uint8_t)constrain(server.arg("dmrcc").toInt(), 0, 15));
    if (server.hasArg("dmrpass")) prefs.putString("dmrpass", server.arg("dmrpass"));
    if (server.hasArg("dmrroute")) prefs.putUChar("dmrroute", (uint8_t)constrain(server.arg("dmrroute").toInt(), 0, 2));
    if (server.hasArg("dmrxtg")) prefs.putULong("dmrxtg", (uint32_t)constrain(server.arg("dmrxtg").toInt(), 1, 16777215));
    if (server.hasArg("dmrysfid")) prefs.putULong("dmrysfid", (uint32_t)constrain(server.arg("dmrysfid").toInt(), 1, 16777215));
    if (server.hasArg("nxdnid")) prefs.putUShort("nxdnid", (uint16_t)constrain(server.arg("nxdnid").toInt(), 0, 65535));
}

void loadConfig() {
  prefs.begin("m17hotspot", true);
  strlcpy(cfgNew.wifiSsid, prefs.getString("ssid", DEFAULT_WIFI_SSID).c_str(), sizeof(cfgNew.wifiSsid));
  strlcpy(cfgNew.wifiPass, prefs.getString("pass", DEFAULT_WIFI_PASS).c_str(), sizeof(cfgNew.wifiPass));
  strlcpy(cfgNew.callsign, prefs.getString("call", DEFAULT_CALLSIGN).c_str(), sizeof(cfgNew.callsign));
  strlcpy(cfgNew.refHost,  prefs.getString("host", DEFAULT_REFLECTOR_HOST).c_str(), sizeof(cfgNew.refHost));
  cfgNew.refPort   = prefs.getUShort("port", DEFAULT_REFLECTOR_PORT);
  cfgNew.module    = (char)prefs.getUChar("mod", DEFAULT_MODULE);
  cfgNew.rxFreqHz  = prefs.getULong("rxf", DEFAULT_RX_FREQ);
  cfgNew.txFreqHz  = prefs.getULong("txf", DEFAULT_TX_FREQ);
  if (cfgNew.rxFreqHz < 400000000UL || cfgNew.rxFreqHz > 510000000UL) cfgNew.rxFreqHz = DEFAULT_RX_FREQ;
  if (cfgNew.txFreqHz < 400000000UL || cfgNew.txFreqHz > 510000000UL) cfgNew.txFreqHz = DEFAULT_TX_FREQ;
  cfgNew.freqCorrHz = (int32_t)prefs.getString("fcorr", "0").toInt();
  cfgNew.lnaGainDb = prefs.getUChar("lna", 36);
  cfgNew.hostAuto = prefs.getBool("hlauto", true);
  cfgNew.txPowerDb = txGainStep[txGainFor(prefs.getChar("txpwr", 0))].db;
  cfgNew.refLink   = prefs.getBool("reflnk", true);
  cfgNew.dsLink    = prefs.getBool("dslnk", true);
  cfgNew.agcEn     = prefs.getBool("agc", true);
  cfgNew.rxInvert  = prefs.getBool("rxinv", false);
  cfgNew.txInvert  = prefs.getBool("txinv", false);
  cfgNew.dsEn      = prefs.getBool("dsen", DEFAULT_DSTAR_ENABLE) && HS_DSTAR;
  strlcpy(cfgNew.dsHost, prefs.getString("dshost", DEFAULT_DSTAR_HOST).c_str(), sizeof(cfgNew.dsHost));
  cfgNew.dsPort    = prefs.getUShort("dsport", DEFAULT_DSTAR_PORT);
  if (dsPortUsual(cfgNew.dsPort)) cfgNew.dsPort = 0;       // the usual port: it follows the protocol
  strlcpy(cfgNew.dsName, prefs.getString("dsname", DEFAULT_DSTAR_NAME).c_str(), sizeof(cfgNew.dsName));
  cfgNew.dsRefMod  = (char)toupper(prefs.getUChar("dsrmod", DEFAULT_DSTAR_REFMOD));
  cfgNew.dsLocMod  = (char)toupper(prefs.getUChar("dslmod", DEFAULT_DSTAR_LOCMOD));
  cfgNew.dsProt    = prefs.getUChar("dsprot", 0);
  if (cfgNew.dsProt > 3) cfgNew.dsProt = 0;
  cfgNew.dsRoute   = prefs.getBool("dsroute", false) && HS_DSTAR_ROUTING;
  cfgNew.m17En     = prefs.getBool("m17en", true);
  cfgNew.hangSec   = prefs.getUChar("hang", 10);
  strlcpy(cfgNew.dsIrcHost, prefs.getString("dsirc", DEFAULT_IRCDDB_HOST).c_str(), sizeof(cfgNew.dsIrcHost));
  loadDvConfig();
  prefs.end();
}

static String el(const String& t, const String& attrs = "") {
  return String('<') + t + (attrs.length() ? " " + attrs : "") + String('>');
}

void recordHeard(const char* call, const char* dir, const char* mode) {
  if (!call || call[0] == '\0' || strcmp(call, "None") == 0) return;
  strlcpy(lastHeardCall, call, sizeof(lastHeardCall));

  char ts[12];
  struct tm ti;
  if (getLocalTime(&ti, 0)) {
    snprintf(ts, sizeof(ts), "%02d:%02d:%02d", ti.tm_hour, ti.tm_min, ti.tm_sec);
  } else {
    uint32_t sec = millis() / 1000UL;
    snprintf(ts, sizeof(ts), "+%02lu:%02lu", (sec / 60UL) % 100UL, sec % 60UL);
  }

  portENTER_CRITICAL(&holdMux);
  // The same call again (it is still going on, or it never got on the air): no new line
  if (heardCount > 0 && heardLog[0].open && strcmp(heardLog[0].call, call) == 0 &&
      strcmp(heardLog[0].dir, dir) == 0 && strcmp(heardLog[0].mode, mode) == 0) {
    portEXIT_CRITICAL(&holdMux);
    return;
  }

  // Shift entries down
  uint8_t maxMove = (heardCount < HEARD_LOG_SIZE) ? heardCount : (HEARD_LOG_SIZE - 1);
  for (int i = maxMove; i > 0; i--) {
    heardLog[i] = heardLog[i - 1];
  }
  strlcpy(heardLog[0].call, call, sizeof(heardLog[0].call));
  strlcpy(heardLog[0].dir, dir, sizeof(heardLog[0].dir));
  strlcpy(heardLog[0].mode, mode, sizeof(heardLog[0].mode));
  strlcpy(heardLog[0].timeStr, ts, sizeof(heardLog[0].timeStr));
  heardLog[0].startMs = millis();
  heardLog[0].durMs = 0;
  heardLog[0].open = true;
  if (heardCount < HEARD_LOG_SIZE) heardCount++;
  portEXIT_CRITICAL(&holdMux);
}

static bool heardIsNet(const HeardEntry* e)
{
    return e->dir[0] == 'N';
}

// Calls from the network last from key-up to unkey: what was collected before that does not count
void heardKeyed(uint32_t atMs)
{
    portENTER_CRITICAL(&holdMux);
    if (heardCount > 0 && heardLog[0].open && heardIsNet(&heardLog[0]))
    {
        heardLog[0].startMs = atMs;
    }
    portEXIT_CRITICAL(&holdMux);
}

void heardEnd(bool net, uint32_t atMs)
{
    portENTER_CRITICAL(&holdMux);
    for (uint8_t i = 0; i < heardCount; i++)
    {
        HeardEntry* e = &heardLog[i];

        if (e->open && heardIsNet(e) == net)
        {
            const uint32_t ms = atMs - e->startMs;

            e->durMs = ms > 100U && ms < 0x80000000UL ? ms : 100U;
            e->open = false;
            break;
        }
    }
    portEXIT_CRITICAL(&holdMux);
}

// "7.2 s", from a minute on "1:05"; a call that goes on counts up; "-" = it never got on the air
static String heardDuration(const HeardEntry& e)
{
    uint32_t ms = e.durMs;
    char t[16];

    if (e.open && (heardIsNet(&e) ? radioKeyed : rfReceiving()))
    {
        const int32_t t = (int32_t)(millis() - e.startMs);

        ms = t > 0 ? (uint32_t)t : 0U;
    }
    if (ms == 0U)
    {
        return "-";
    }
    if (ms < 60000U)
    {
        snprintf(t, sizeof(t), "%.1f s", (double)ms / 1000.0);
    }
    else
    {
        snprintf(t, sizeof(t), "%lu:%02lu", (unsigned long)(ms / 60000U), (unsigned long)(ms / 1000U % 60U));
    }
    return t;
}

// text for a JSON string: a quote or backslash typed into a setting must not break it
static String jsonText(const String& t)
{
    String out;

    for (size_t i = 0; i < t.length(); i++)
    {
        const char c = t[i];

        if (c == '"' || c == '\\')
        {
            out += '\\';
        }
        if ((unsigned char)c >= 0x20)
        {
            out += c;
        }
    }
    return out;
}

// which buttons can be pressed
static int linkBits(bool can, bool linked, bool wanted)
{
    // 1 = Link, 2 = Unlink, 3 = it is trying: "Link" asks again at once, and the other button is "Stop"
    return !can ? 0 : (linked ? 2 : (wanted ? 3 : 1));
}

static int linkButtons(bool dstar)
{
    if (!dstar)
    {
        return linkBits(HS_M17_REFLECTOR && hsCfg.m17En && hsCfg.refHost[0] != '\0', refConnected, hsCfg.refLink);
    }

    // REF and DCS reflectors are found by their name
    const bool byName = strlen(hsCfg.dsName) == 6 && (strncasecmp(hsCfg.dsName, "REF", 3) == 0 || strncasecmp(hsCfg.dsName, "DCS", 3) == 0);

    return linkBits(HS_DSTAR_LINK && hsCfg.dsEn && (byName || hsCfg.dsHost[0] != '\0'), dsConnected, hsCfg.dsLink);
}

static String dvJson(void);

#if HS_HOSTLISTS
static String hlText(void);
static String hlStatus(void)
{
    return hlText();
}
#else
static String hlStatus(void)
{
    return "";
}
#endif

void handleWebStatus() {
  String rssiStr = radioKeyed ? "TX Active" : (String(rfRssiDbm, 1) + " dBm");
  int pct = radioKeyed ? 0 : constrain((int)((rfRssiDbm + 130.0f) * (100.0f / 90.0f)), 0, 100);

  String rows = "[";
  for (uint8_t i = 0; i < heardCount; i++) {
    if (i > 0) rows += ",";
    rows += "{\"c\":\"" + jsonText(heardLog[i].call) +
            "\",\"d\":\"" + String(heardLog[i].dir) +
            "\",\"m\":\"" + String(heardLog[i].mode) +
            "\",\"s\":\"" + heardDuration(heardLog[i]) +
            "\",\"t\":\"" + String(heardLog[i].timeStr) + "\"}";
  }
  rows += "]";

  String json = "{\"ref\":\"" + jsonText(refStatusText()) +
                "\",\"rad\":\"" + String(radioKeyed ? "TX" : (rfReceiving() ? "RX (Active)" : "RX")) +
                "\",\"lh\":\"" + jsonText(lastHeardCall) +
                "\",\"rssi\":\"" + rssiStr +
                "\",\"pct\":" + String(pct) +
                ",\"ds\":\"" + jsonText(dsStatusText()) + "\"" +
                ",\"rt\":\"" + jsonText(dsRouteStatusText()) + "\"" +
                ",\"lm\":" + String(linkButtons(false)) + ",\"ld\":" + String(linkButtons(true)) +
                ",\"dsp\":\"" + String(dspAvgUs) + " / " + String(dspMaxUs) + " us\"" +
                ",\"hl\":\"" + jsonText(hlStatus()) + "\"" +
                ",\"dv\":" + dvJson() + ",\"logs\":" + rows + "}";
  server.send(200, "application/json", json);
}

// text inside HTML: a quote typed into a setting must not end the attribute it stands in
static String htmlText(const String& t)
{
    String out;

    for (size_t i = 0; i < t.length(); i++)
    {
        const char c = t[i];

        if ((unsigned char)c < 0x20)
        {
            continue;
        }
        if (c == '&' || c == '<' || c == '>' || c == '"' || c == '\'')
        {
            out += String("&#") + (int)c + ";";
        }
        else
        {
            out += c;
        }
    }
    return out;
}

static String protOption(int v, const char* text)
{
    return el("option", String("value='") + String(v) + "'" + (hsCfg.dsProt == v ? " selected" : "")) + text + el("/option");
}

// One setting: a label and its input
static String field(const char* label, const char* attrs, const char* name, const String& value)
{
    return el("label") + label + el("/label") + el("input", String(attrs) + " name='" + name + "' value='" + htmlText(value) + "'");
}

static String checkField(const char* label, const char* name, bool on)
{
    return el("label") + el("input", String("type='checkbox' style='width:auto' name='") + name + "'" + (on ? " checked" : "")) + " " + label + el("/label");
}

static String statusText(const char* key, const String& status)
{
    return el("span", String("data-s='") + key + "'") + htmlText(status) + el("/span");
}

// A line of the Status tab
static String statusRow(const char* title, const char* key, const String& status)
{
    return el("div") + el("b") + title + ":" + el("/b") + " " + statusText(key, status) + el("/div");
}

// The state of the link and its buttons, on the tab of the mode
static String linkRow(const char* key, const String& status)
{
    return el("div", "class='box'") + el("b") + "Link:" + el("/b") + " " + statusText(key, status) + el("div", "class='lk'") +
           el("button", String("type='button' data-m='") + key + "' data-on='1'") + "Link" + el("/button") +
           el("button", String("type='button' data-m='") + key + "' data-on='0'") + "Unlink" + el("/button") + el("/div") +
           el("small") + "Link first saves what you changed on these pages." + el("/small") + el("/div");
}

static String tabButton(const char* key, const char* title, bool on)
{
    return el("button", String("type='button' data-t='") + key + "'" + (on ? " class='on'" : "")) + title + el("/button");
}

static String tabOpen(const char* key, const char* title)
{
    return el("div", String("id='t-") + key + "' class='off'") + el("h3") + title + el("/h3");
}

static String dvStatusText(int m)
{
    char t[160] = "Off";

#if HS_DV
    dvStatus((DvMode)m, t, sizeof(t));
#endif
    (void)m;
    return String(t);
}

// {"ysf":["Linked to ...",2], ...}: the status line and the buttons of each mode that is built in
static String dvJson(void)
{
    String s = "{";

#if HS_DV
    for (int m = 0; m < DV_COUNT; m++)
    {
        if (dvModeBuilt((DvMode)m))
        {
            const DvModeCfg* c = &hsCfg.dv.mode[m];
            const int b = linkBits(dvCanLink((DvMode)m), dvLinked((DvMode)m), c->link);

            s += String(s.length() > 1 ? ",\"" : "\"") + dvKey[m] + "\":[\"" + jsonText(dvStatusText(m)) + "\"," + String(b) + "]";
        }
    }

    char t[40];

    dvEchoStatus(t, sizeof(t));
    s += String(s.length() > 1 ? "," : "") + "\"echo\":[\"" + t + "\"," + String(dvEchoOn() ? 2 : 1) + "]";
#endif
    return s + "}";
}

// ============================================================================
// 9b. LISTS OF REFLECTORS
// ============================================================================
//
// hostfiles.nz0p.com gives the reflectors of the DVRef registry (CC-BY-4.0) as host files, over HTTPS.  A task of its own
// gets one file at a time and keeps a short line for each reflector (hostlist.c).  The main loop writes the result to the
// flash while the radio is quiet, so the lists are there after a restart, and the last good one stays if a download fails.
// The rules of the site: a file at most once an hour (here once a day), only if it changed, and with a name.
#if HS_HOSTLISTS
#define HL_COUNT        4
#define HL_SPACE        (256U * 1024U)          // for the lines of one list
#define HL_DAY          86400UL
#define HL_HOUR         3600UL

enum { HL_IDLE, HL_LOADING, HL_LOADED, HL_WRITING };

static const char* const hlKey[HL_COUNT] = { "m17", "ysf", "nxdn", "p25" };
static const char* const hlTitle[HL_COUNT] = { "M17", "YSF", "NXDN", "P25" };
static const char* const hlUrl[HL_COUNT] = { "https://hostfiles.nz0p.com/M17Hosts.txt", "https://hostfiles.nz0p.com/YSFHosts.json",
                                             "https://hostfiles.nz0p.com/NXDNHosts.json", "https://hostfiles.nz0p.com/P25Hosts.json" };
static const bool hlBuilt[HL_COUNT] = { HS_M17 && HS_M17_REFLECTOR, HS_YSF && HS_YSF_REFLECTOR, HS_NXDN && HS_NXDN_REFLECTOR,
                                        HS_P25 && HS_P25_REFLECTOR };

static bool         hlFs = false;               // the file system is there
static uint32_t     hlTried[HL_COUNT];          // time of the last request (seconds since 1970), kept over a restart
static uint32_t     hlTime[HL_COUNT];           // time of the list that is in the flash
static unsigned int hlEntries[HL_COUNT];
static bool         hlFailed[HL_COUNT];
static char         hlTag[HL_COUNT][80];        // the ETag: the server answers 304 if the file is still the same
static bool         hlAsked[HL_COUNT];          // by the button on the web page

static volatile int hlState = HL_IDLE;
static int          hlNow = 0;                  // the list the task works on
static int          hlCode = 0;                 // the answer: 200, 304, or what went wrong
static char*        hlBuf = NULL;
static size_t       hlLen = 0;
static char         hlNewTag[80];
static unsigned int hlNewCount = 0;
static uint32_t     hlQuiet = 0;                // the radio is quiet since
static File         hlFile;
static size_t       hlDone = 0;

static String hlPath(int i, bool temp)
{
    return String("/") + hlKey[i] + (temp ? ".new" : ".txt");
}

// The HTTPS library asks for its memory (45 KB) in the internal RAM, which is short here.  The PSRAM does as well.
static void* hlCalloc(size_t n, size_t size)
{
    void* p = heap_caps_calloc(n, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    return p != NULL ? p : heap_caps_calloc(n, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

class HostSink : public Stream
{
public:
    HostReader reader;
    size_t     total = 0;

    size_t write(uint8_t c) override
    {
        return write(&c, 1);
    }
    size_t write(const uint8_t* data, size_t len) override
    {
        hostRead(&reader, (const char*)data, len);
        total += len;
        return len;
    }
    int available() override
    {
        return 0;
    }
    int read() override
    {
        return -1;
    }
    int peek() override
    {
        return -1;
    }
};

static void hlFetch(void)
{
    static HostSink sink;
    static const char* want[] = { "ETag" };
    NetworkClientSecure tls;
    HTTPClient http;

    hostReadBegin(&sink.reader, strstr(hlUrl[hlNow], ".json") != NULL, hlBuf, HL_SPACE);
    sink.total = 0;
#if ESP_ARDUINO_VERSION_MAJOR >= 4
    tls.useBuiltinCACertBundle();
#else
    tls.setInsecure();                          // this version of the ESP32 core has no list of certificates to use
#endif
    tls.setHandshakeTimeout(20);
    http.setTimeout(10000);
    http.setConnectTimeout(10000);
    http.useHTTP10(true);
    http.setUserAgent(String("OpenMT-Hotspot/2.5 (") + hsCfg.callsign + ")");
    if (!http.begin(tls, hlUrl[hlNow]))
    {
        hlCode = -1;
        return;
    }
    http.collectHeaders(want, 1);
    if (hlTag[hlNow][0] != '\0' && hlEntries[hlNow] > 0)
    {
        http.addHeader("If-None-Match", hlTag[hlNow]);
    }
    hlCode = http.GET();
    if (hlCode == 200)
    {
        const int size = http.getSize();
        const int got = http.writeToStream(&sink);
        const String tag = http.header("ETag");

        if (got < 0 || (size > 0 && (size_t)size != sink.total) || !hostReadEnd(&sink.reader))
        {
            hlCode = got < 0 ? got : -100;      // not complete, or not a host file
        }
        hlLen = sink.reader.used;
        hlNewCount = sink.reader.count;
        strlcpy(hlNewTag, tag.length() < sizeof(hlNewTag) ? tag.c_str() : "", sizeof(hlNewTag));
    }
    http.end();
}

static void hlTask(void*)
{
    hlFetch();
    __sync_synchronize();
    hlState = HL_LOADED;
    vTaskDelete(NULL);
}

static void hlSetup(void)
{
    hlFs = heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0 && LittleFS.begin(true);
    if (!hlFs)
    {
        Serial.println("[LISTS] No lists of reflectors: they need PSRAM and a partition scheme with SPIFFS");
        return;
    }
    prefs.begin("m17hotspot", true);
    for (int i = 0; i < HL_COUNT; i++)
    {
        File f = LittleFS.open(hlPath(i, false), "r");

        hlTried[i] = prefs.getULong((String("hl") + hlKey[i]).c_str(), 0);
        if (f)
        {
            // the first line: # tag <tab> time <tab> number of reflectors
            String line = f.readStringUntil('\n');
            const int a = line.indexOf('\t');
            const int b = line.lastIndexOf('\t');

            if (line.startsWith("#") && a > 0 && b > a)
            {
                strlcpy(hlTag[i], line.substring(1, a).c_str(), sizeof(hlTag[i]));
                hlTime[i] = strtoul(line.substring(a + 1, b).c_str(), NULL, 10);
                hlEntries[i] = (unsigned int)line.substring(b + 1).toInt();
            }
            f.close();
        }
    }
    prefs.end();
}

static void hlFinish(bool ok)
{
    if (hlFile)
    {
        hlFile.close();
    }
    if (hlBuf != NULL)
    {
        heap_caps_free(hlBuf);
        hlBuf = NULL;
    }
    hlFailed[hlNow] = !ok;
    hlState = HL_IDLE;
}

// Starts a download that is due.  now: seconds since 1970
static void hlStart(uint32_t now)
{
    for (int i = 0; i < HL_COUNT; i++)
    {
        const uint32_t age = now - hlTried[i];          // a clock that was wrong gives a large one
        const bool due = hsCfg.hostAuto && age >= (hlFailed[i] || hlEntries[i] == 0 ? 2UL * HL_HOUR : HL_DAY);

        if (!hlBuilt[i] || !(due || hlAsked[i]))
        {
            continue;
        }
        hlAsked[i] = false;
        if (age < HL_HOUR)
        {
            continue;                                   // the rule of the site
        }
        if (heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < 20000)
        {
            continue;
        }
        hlBuf = (char*)heap_caps_malloc(HL_SPACE, MALLOC_CAP_SPIRAM);
        if (hlBuf == NULL)
        {
            return;
        }
        hlNow = i;
        hlTried[i] = now;
        prefs.begin("m17hotspot", false);
        prefs.putULong((String("hl") + hlKey[i]).c_str(), now);
        prefs.end();
        mbedtls_platform_set_calloc_free(hlCalloc, heap_caps_free);
        hlState = HL_LOADING;
        // on core 1, which has no watchdog on its idle time: the sign-in to the server is a long calculation
        if (xTaskCreatePinnedToCore(hlTask, "LISTS", 10240, NULL, 1, NULL, 1) != pdPASS)
        {
            hlFinish(false);
        }
        return;
    }
}

static void pollLists(void)
{
    const uint32_t ms = millis();

    if (!hlFs)
    {
        return;
    }
    if (radioKeyed || rfReceiving())
    {
        hlQuiet = ms;
        return;
    }
    if (ms - hlQuiet < 3000U)
    {
        return;
    }
    if (hlState == HL_IDLE)
    {
        const time_t now = time(NULL);

        // not in the first minute, when everything else signs in
        if (ms > 60000U && now > 1700000000 && WiFi.status() == WL_CONNECTED)
        {
            hlStart((uint32_t)now);
        }
    }
    else if (hlState == HL_LOADED)
    {
        __sync_synchronize();
        if (hlCode == 200)
        {
            hlFile = LittleFS.open(hlPath(hlNow, true), "w");
            hlDone = 0;
            if (!hlFile)
            {
                hlFinish(false);
                return;
            }
            hlFile.printf("#%s\t%lu\t%u\n", hlNewTag, (unsigned long)hlTried[hlNow], hlNewCount);
            hlState = HL_WRITING;
        }
        else
        {
            Serial.printf("[LISTS] %s: %s (%d)\n", hlTitle[hlNow], hlCode == 304 ? "no change" : "no list, the old one stays", hlCode);
            hlFinish(hlCode == 304);
        }
    }
    else if (hlState == HL_WRITING)
    {
        // in small pieces: writing to the flash holds up both cores
        const size_t n = hlLen - hlDone < 2048U ? hlLen - hlDone : 2048U;
        const bool ok = n == 0U || hlFile.write((const uint8_t*)hlBuf + hlDone, n) == n;

        hlDone += n;
        if (ok && hlDone < hlLen)
        {
            return;
        }
        hlFile.close();
        if (ok && LittleFS.rename(hlPath(hlNow, true), hlPath(hlNow, false)))
        {
            strlcpy(hlTag[hlNow], hlNewTag, sizeof(hlTag[hlNow]));
            hlTime[hlNow] = hlTried[hlNow];
            hlEntries[hlNow] = hlNewCount;
            Serial.printf("[LISTS] %s: %u reflectors, %u bytes\n", hlTitle[hlNow], hlNewCount, (unsigned int)hlLen);
            hlFinish(true);
        }
        else
        {
            Serial.printf("[LISTS] %s: could not be written to the flash\n", hlTitle[hlNow]);
            LittleFS.remove(hlPath(hlNow, true));
            hlFinish(false);
        }
    }
}

// For the web page: "YSF 1788, NXDN 495 ..."
static String hlText(void)
{
    String t;
    uint32_t newest = 0;

    if (!hlFs)
    {
        return "Not available (needs PSRAM and a partition scheme with SPIFFS)";
    }
    for (int i = 0; i < HL_COUNT; i++)
    {
        if (hlBuilt[i])
        {
            t += String(t.length() > 0 ? ", " : "") + hlTitle[i] + " " + (hlEntries[i] > 0 ? String(hlEntries[i]) : String("none")) +
                 (hlFailed[i] ? " (last download failed)" : "");
            newest = hlTried[i] > newest && hlEntries[i] > 0 && !hlFailed[i] ? hlTried[i] : newest;
        }
    }
    if (newest > 0)
    {
        const time_t at = (time_t)newest;
        struct tm tm;
        char when[32];

        localtime_r(&at, &tm);
        strftime(when, sizeof(when), "%d %b %H:%M", &tm);
        t += String("; checked ") + when;
    }
    if (hlState != HL_IDLE)
    {
        t += String("; getting ") + hlTitle[hlNow];
    }
    return t;
}

// GET /hosts?m=ysf: the list as it is in the flash
void handleWebHosts(void)
{
    for (int i = 0; hlFs && i < HL_COUNT; i++)
    {
        if (server.arg("m") == hlKey[i] && hlEntries[i] > 0)
        {
            static uint8_t part[1400];
            File f = LittleFS.open(hlPath(i, false), "r");
            size_t n;

            if (!f)
            {
                break;
            }
            server.sendHeader("Cache-Control", "no-store");
            server.setContentLength(f.size());
            server.send(200, "text/plain; charset=utf-8", "");
            while ((n = f.read(part, sizeof(part))) > 0 && server.client().write(part, n) == n)
            {
                // a call from a reflector goes on meanwhile
#if HS_M17 && HS_M17_REFLECTOR
                pollReflectorUdp();
#endif
#if HS_DSTAR
                pollDstarUdp();
#endif
                pollDv();
            }
            f.close();
            return;
        }
    }
    server.send(404, "text/plain", "no list");
}

// POST /hosts: get the lists now
void handleWebHostsNow(void)
{
    const time_t now = time(NULL);
    bool any = false;

    if (!hlFs)
    {
        server.send(200, "text/plain", hlText());
        return;
    }
    if (now < 1700000000)
    {
        server.send(200, "text/plain", "The clock is not set yet (no internet?).");
        return;
    }
    for (int i = 0; i < HL_COUNT; i++)
    {
        hlAsked[i] = hlBuilt[i] && (uint32_t)now - hlTried[i] >= HL_HOUR;
        any = any || hlAsked[i];
    }
    server.send(200, "text/plain", any ? "The lists are fetched while the radio is quiet. This takes about a minute."
                                       : "The site allows one download an hour. Try again later.");
}

// The list to choose from, on the tab of a mode
static String hostPicker(const char* key)
{
    return el("div", String("class='hl off' data-l='") + key + "'") + el("label") + "Choose from the list:" + el("/label") +
           el("input", "type='search' placeholder='Search by name, number or country'") + el("select") + el("/select") + el("small") +
           "Data: DVRef (CC BY 4.0), reformatted by hostfiles.nz0p.com" + el("/small") + el("/div");
}
#else
static String hostPicker(const char*)
{
    return "";
}
#endif

// The page goes out in pieces: as one text it would need more memory in one block than there may be
static void web(const String& piece)
{
    if (piece.length() > 0)
    {
        server.sendContent(piece);
    }
}

// GET /capture: the received signal as a WAV file (24 kHz, 16 bit; 1 count = 1.923 Hz, up = higher frequency)
void handleWebCapture(void)
{
    if (capBuf == NULL)
    {
        server.send(503, "text/plain", "Needs PSRAM: Tools menu, PSRAM: OPI PSRAM");
        return;
    }
    capHold = true;
    delay(10);                                  // a block that was being stored is finished

    const uint32_t end = capCount;
    const uint32_t n = end < CAP_SAMPLES ? end : CAP_SAMPLES;
    const uint32_t bytes = n * 2U;
    const uint32_t head[11] = { 0x46464952U, 36U + bytes, 0x45564157U, 0x20746D66U, 16U, 0x00010001U, 24000U, 48000U,
                                0x00100002U, 0x61746164U, bytes };      // RIFF ... WAVE fmt ... data

    server.sendHeader("Content-Disposition", "attachment; filename=hotspot_rx.wav");
    server.setContentLength(sizeof(head) + bytes);
    server.send(200, "audio/wav", "");

    bool ok = server.client().write((const uint8_t*)head, sizeof(head)) == sizeof(head);

    for (uint32_t i = 0; ok && i < n;)
    {
        const uint32_t at = (end - n + i) % CAP_SAMPLES;
        uint32_t k = n - i < 1024U ? n - i : 1024U;

        k = k < CAP_SAMPLES - at ? k : CAP_SAMPLES - at;
        ok = server.client().write((const uint8_t*)(capBuf + at), k * 2U) == k * 2U;
        i += k;
    }
    capHold = false;
    Serial.printf("[CAPTURE] %.1f s of signal %s\n", (double)n / 24000.0, ok ? "sent" : "not sent completely");
}

static String txPowerOptions(void)
{
    String o;

    for (size_t i = 0; i < TX_GAIN_STEPS; i++)
    {
        const int db = txGainStep[i].db;

        o += el("option", String("value='") + db + (hsCfg.txPowerDb == db ? "' selected" : "'")) + (db > 0 ? "+" : "") + String(db) +
             " dB" + (i == 0 ? " (most)" : (db == 0 ? " (usual)" : (i + 1 == TX_GAIN_STEPS ? " (least)" : ""))) + el("/option");
    }
    return o;
}

#if HS_CROSS
static String routeOption(int v, const char* text)
{
    return el("option", String("value='") + v + (hsCfg.dv.dmrRoute == v ? "' selected" : "'")) + text + el("/option");
}
#endif

void handleWebRoot() {
  const int initPct = constrain((int)((rfRssiDbm + 130.0f) * (100.0f / 90.0f)), 0, 100);
  server.sendHeader("Cache-Control", "no-store");      // never an old page after an update
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/html", "");
  web(el("!DOCTYPE html") + el("html") + el("head") +
      el("meta", "name='viewport' content='width=device-width,initial-scale=1'") +
      el("title") + "OpenMT XIAO ESP32S3 Hotspot" + el("/title") +
      el("style") +
      "body{font-family:sans-serif;max-width:480px;margin:20px auto;padding:12px;line-height:1.5}"
      ".box{background:#f4f4f4;padding:10px;border-radius:6px;margin-bottom:16px}"
      ".bar-bg{width:100%;height:10px;background:#ddd;border-radius:5px;overflow:hidden;margin:6px 0}"
      ".bar-fg{height:100%;background:#2e7d32;transition:width 0.3s}"
      "table{width:100%;border-collapse:collapse;margin-top:16px;font-size:13px}"
      "th,td{border-bottom:1px solid #ddd;padding:6px 3px;text-align:left;white-space:nowrap}"
      "th{background:#f4f4f4}"
      "label{font-weight:bold;display:block;margin-top:8px}"
      "input,select{width:100%;padding:8px;margin-top:4px;box-sizing:border-box}"
      "button{margin-top:16px;padding:10px 18px;font-size:16px;cursor:pointer}"
      ".tabs{display:flex;flex-wrap:wrap;border-bottom:2px solid #2e7d32;margin-bottom:14px}"
      ".tabs button{flex:1 0 22%;margin:0;padding:10px 4px;font-size:15px;border:0;background:none;border-radius:6px 6px 0 0}"
      ".tabs button.on{background:#2e7d32;color:#fff}"
      ".lk{margin:2px 0 10px}.lk button{margin:0 8px 0 0;padding:6px 16px;font-size:14px}"
      ".off{display:none}" +
      el("/style") + el("/head") + el("body"));
  web(el("h2") + "OpenMT XIAO ESP32S3 Hotspot" + el("/h2") + el("div", "class='tabs'") + tabButton("status", "Status", true));
#if HS_M17
  web(tabButton("m17", "M17", false));
#endif
#if HS_DSTAR
  web(tabButton("dstar", "D-STAR", false));
#endif
  for (int m = 0; m < DV_COUNT; m++) {
    if (dvModeBuilt((DvMode)m)) web(tabButton(dvKey[m], dvModeName((DvMode)m), false));
  }
  web(tabButton("general", "General", false) + el("/div"));

  // ---- Status
  web(el("div", "id='t-status'") + el("div", "class='box'"));
#if HS_M17
  web(statusRow("M17 reflector", "m17", refStatusText()));
#endif
#if HS_DSTAR
  web(statusRow("D-STAR reflector", "dstar", dsStatusText()));
#if HS_DSTAR_ROUTING
  web(el("b") + "D-STAR callsign routing:" + el("/b") + " " + el("span", "id='rt'") + htmlText(dsRouteStatusText()) + el("/span") + el("br"));
#endif
#endif
  for (int m = 0; m < DV_COUNT; m++) {
    if (dvModeBuilt((DvMode)m)) web(statusRow(m == DV_DMR ? "DMR network" : (String(dvModeName((DvMode)m)) + " reflector").c_str(), dvKey[m], dvStatusText(m)));
  }
#if HS_DV
  web(el("b") + "Echo test (YSF, NXDN, P25, DMR):" + el("/b") + " " + el("span", "data-s='echo'") + "Off" + el("/span") +
      el("div", "class='lk'") + el("button", "type='button' data-m='echo' data-on='1'") + "On" + el("/button") +
      el("button", "type='button' data-m='echo' data-on='0'") + "Off" + el("/button") + el("/div"));
#endif
  web(el("b") + "Radio:" + el("/b") + " " + el("span", "id='rad'") + String(radioKeyed ? "TX" : "RX") + el("/span") + el("br") +
      el("b") + "RF Level:" + el("/b") + " " + el("span", "id='rssi'") + String(rfRssiDbm, 1) + " dBm" + el("/span") +
      el("div", "class='bar-bg'") + el("div", "id='rbar' class='bar-fg' style='width:" + String(initPct) + "%'") + el("/div") + el("/div") +
      el("b") + "DSP load (avg / max per 4 ms block):" + el("/b") + " " + el("span", "id='dsp'") + String(dspAvgUs) + " / " + String(dspMaxUs) + " us" + el("/span") + el("br") +
      el("b") + "Last Heard:" + el("/b") + " " + el("span", "id='lh'") + htmlText(lastHeardCall) + el("/span") +
      el("/div") +
      el("h3") + "Recent Heard" + el("/h3") +
      el("table") +
      el("thead") + el("tr") + el("th") + "Time" + el("/th") + el("th") + "Callsign" + el("/th") + el("th") + "Path" + el("/th") + el("th") + "Mode" + el("/th") + el("th") + "Duration" + el("/th") + el("/tr") + el("/thead") +
      el("tbody", "id='logbody'") + el("tr") + el("td", "colspan='5'") + "Waiting for activity..." + el("/td") + el("/tr") + el("/tbody") +
      el("/table") + el("p") + el("a", "href='/capture'") + "Save the last 30 seconds of received signal" + el("/a") + " (for fault finding)" + el("/p") +
      el("/div"));

  // ---- Settings
  web(el("form", "method='POST' action='/save' id='cfg' class='off' autocomplete='off' novalidate"));
#if HS_M17
  web(tabOpen("m17", "M17") + linkRow("m17", refStatusText()) + checkField("Enable M17", "m17en", hsCfg.m17En) + hostPicker("m17") +
      field("Reflector Host:", "", "host", hsCfg.refHost) +
      field("Reflector Port:", "type='number' min='1' max='65535'", "port", String(hsCfg.refPort)) +
      field("Module (A-Z):", "maxlength='1'", "mod", String(hsCfg.module)) + el("/div"));
#endif
#if HS_DSTAR
  web(tabOpen("dstar", "D-STAR reflector") + linkRow("dstar", dsStatusText()) + checkField("Enable D-STAR", "dsen", hsCfg.dsEn) +
      field("Reflector name (e.g. XRF757, XLX123, REF001, DCS001):", "maxlength='6'", "dsname", hsCfg.dsName) +
      field("Reflector host (may be empty for REF and DCS):", "", "dshost", hsCfg.dsHost) +
      el("label") + "Protocol:" + el("/label") + el("select", "name='dsprot'") + protOption(0, "From the name (REF = D-Plus, DCS = DCS, others DExtra)") +
      protOption(1, "DExtra") + protOption(2, "D-Plus") + protOption(3, "DCS") + el("/select") +
      field("Reflector port (0 = the usual one of the protocol):", "type='number' min='0' max='65535'", "dsport", String(dsPortUsual(hsCfg.dsPort) ? 0 : hsCfg.dsPort)) +
      field("Reflector module (A-Z):", "maxlength='1'", "dsrmod", String(hsCfg.dsRefMod)) +
      field("Hotspot module (A-Z):", "maxlength='1'", "dslmod", String(hsCfg.dsLocMod)));
#if HS_DSTAR_ROUTING
  web(el("h3") + "D-STAR callsign routing" + el("/h3") +
      checkField("Sign in to ircDDB and route calls by UR", "dsroute", hsCfg.dsRoute) +
      field("ircDDB server:", "", "dsirc", hsCfg.dsIrcHost));
#endif
  web(el("/div"));
#endif
  for (int m = 0; m < DV_COUNT; m++) {
    if (!dvModeBuilt((DvMode)m)) continue;
    const String k = dvKey[m];
    const DvModeCfg* c = &hsCfg.dv.mode[m];
    web(tabOpen(dvKey[m], dvModeName((DvMode)m)) + linkRow(dvKey[m], dvStatusText(m)) +
        checkField((String("Enable ") + dvModeName((DvMode)m)).c_str(), (k + "en").c_str(), c->on) + (m == DV_DMR ? String() : hostPicker(dvKey[m])) +
        field(m == DV_DMR ? "Network host:" : "Reflector host:", "", (k + "host").c_str(), c->host) +
        field((String("Port (0 = ") + String((int)dvUsualPort[m]) + "):").c_str(), "type='number' min='0' max='65535'", (k + "port").c_str(), String(c->port)));
    if (m == DV_NXDN) {
      web(field("Talk group of the reflector:", "type='number' min='0' max='65535'", "nxdntg", String(hsCfg.dv.nxdnTg)) +
          field("RAN (0-63, as in the radio):", "type='number' min='0' max='63'", "nxdnran", String((int)hsCfg.dv.nxdnRan)));
    } else if (m == DV_P25) {
      char nac[8];
      snprintf(nac, sizeof(nac), "%03X", (unsigned)hsCfg.dv.p25Nac);
      web(field("Talk group of the reflector (0 = as sent by the radio):", "type='number' min='0' max='65535'", "p25tg", String(hsCfg.dv.p25Tg)) +
          field("NAC (hexadecimal, as in the radio):", "maxlength='3'", "p25nac", nac));
    } else if (m == DV_DMR) {
      web(field("DMR ID of this hotspot:", "type='number' min='0' max='4294967295'", "dmrid", String((unsigned long)hsCfg.dv.dmrId)) +
          field("Password of the network:", "type='password' autocomplete='new-password' maxlength='31'", "dmrpass", hsCfg.dv.dmrPass) +
          field("Colour code (0-15, as in the radio):", "type='number' min='0' max='15'", "dmrcc", String((int)hsCfg.dv.dmrCc)) +
          el("p") + "Simplex, one call at a time. Calls go to the network on time slot 2." + el("/p"));
#if HS_CROSS
      web(el("h3") + "DMR radio on other reflectors" + el("/h3") +
          el("label") + "Send DMR calls to:" + el("/label") + el("select", "name='dmrroute'") + routeOption(DMR_TO_DMR, "DMR network") +
#if HS_CROSS_YSF
          routeOption(DMR_TO_YSF, "YSF reflector (as set on the YSF tab)") +
#endif
#if HS_CROSS_NXDN
          routeOption(DMR_TO_NXDN, "NXDN reflector (as set on the NXDN tab)") +
#endif
          el("/select") +
          field("Talk group of your radio (follows the last call it made):", "type='number' min='1' max='16777215'", "dmrxtg", String((unsigned long)hsCfg.dv.dmrTg)) +
#if HS_CROSS_NXDN
          field("Your NXDN ID (1-65535, for the NXDN reflector):", "type='number' min='0' max='65535'", "nxdnid", String((int)hsCfg.dv.nxdnId)) +
#endif
#if HS_CROSS_YSF
          field("DMR ID your radio shows for YSF callers:", "type='number' min='1' max='16777215'", "dmrysfid", String((unsigned long)hsCfg.dv.dmrYsfId)) +
#endif
          el("p") + "The YSF or NXDN mode itself may be off. YSF stations in the wide mode (VW) cannot be heard on DMR." + el("/p"));
#endif
    }
    web(el("/div"));
  }
  web(tabOpen("general", "Station and radio (all modes)") +
      field("Callsign:", "", "call", hsCfg.callsign) +
      field("RX Freq (Hz):", "type='number' min='400000000' max='510000000'", "rxf", String(hsCfg.rxFreqHz)) +
      field("TX Freq (Hz):", "type='number' min='400000000' max='510000000'", "txf", String(hsCfg.txFreqHz)) +
      field("Frequency correction (Hz, RX and TX):", "type='number' min='-20000' max='20000'", "fcorr", String((int)hsCfg.freqCorrHz)) +
      el("label") + "TX power:" + el("/label") + el("select", "name='txpwr'") + txPowerOptions() + el("/select") +
      field("RX gain step (12 = most gain, 24, 36, 48, 60, 72 = least):", "type='number' min='12' max='72' step='12'", "lna", String((int)hsCfg.lnaGainDb)) +
      field("Stay on a mode after a call from the radio (seconds):", "type='number' min='0' max='120'", "hang", String((int)hsCfg.hangSec)) +
      checkField("Automatic gain reduction for strong signals", "agc", hsCfg.agcEn) +
      checkField("RX Invert", "rxinv", hsCfg.rxInvert) + checkField("TX Invert", "txinv", hsCfg.txInvert) +
#if HS_HOSTLISTS
      el("h3") + "Lists of reflectors" + el("/h3") + el("div", "class='box'") + el("span", "id='hlt'") + htmlText(hlText()) + el("/span") +
      el("div", "class='lk'") + el("button", "type='button' id='hlb'") + "Update now" + el("/button") + el("/div") +
      el("small", "id='hlm'") + el("/small") + el("/div") + checkField("Update the lists once a day", "hlauto", hsCfg.hostAuto) +
#endif
      el("h3") + "WiFi (a change restarts the hotspot)" + el("/h3") +
      field("WiFi SSID:", "", "ssid", hsCfg.wifiSsid) +
      field("WiFi Password:", "type='password' autocomplete='new-password'", "pass", hsCfg.wifiPass) +
      el("/div") +
      el("button", "type='submit' id='sbtn'") + "Save" + el("/button") + " " + el("span", "id='smsg'") + el("/span") +
      el("/form"));
  web(el("script") +
      "const G=i=>document.getElementById(i),B=[...document.querySelectorAll('.tabs button')],T=B.map(b=>b.dataset.t);"
      "function tab(n){if(!T.includes(n))n='status';"
      "T.forEach(t=>G('t-'+t).classList.toggle('off',t!==n));"
      "G('cfg').classList.toggle('off',n==='status');"
      "B.forEach(b=>b.classList.toggle('on',b.dataset.t===n));"
      "G('smsg').textContent='';history.replaceState(null,'','#'+n)}"
      "B.forEach(b=>b.addEventListener('click',()=>tab(b.dataset.t)));"
      "tab(location.hash.slice(1));"
      "const F=G('cfg'),N=n=>F.elements[n],ser=()=>new URLSearchParams(new FormData(F)).toString();let old=ser();"
      "function save(){const m=G('smsg'),b=G('sbtn'),now=ser();m.textContent='Saving...';b.disabled=true;"
      "return fetch('/save',{method:'POST',body:new URLSearchParams(now)})"
      ".then(r=>r.text()).then(t=>{m.textContent=t;old=now;return true}).catch(()=>{m.textContent='No answer from the hotspot';return false})"
      ".finally(()=>{b.disabled=false})}"
      "F.addEventListener('submit',e=>{e.preventDefault();save()});"
      // Link can be used at once for a reflector that was just filled in
      "function ready(m){if(m==='echo'||ser()===old)return false;"
      "const v=n=>N(n)?N(n).value.trim():'',c=n=>N(n)&&N(n).checked;"
      "if(m==='m17')return c('m17en')&&v('host')!=='';if(m==='dstar')return c('dsen')&&(v('dshost')!==''||v('dsname')!=='');"
      "const x={ysf:'1',nxdn:'2'}[m];return v(m+'host')!==''&&(c(m+'en')||(x&&c('dmren')&&v('dmrroute')===x))}"
      "const lkb=(m,s,v)=>{document.querySelectorAll(`[data-s=${m}]`).forEach(e=>{e.textContent=s});"
      "document.querySelectorAll(`.lk [data-m=${m}]`).forEach(b=>{b.disabled=!((v&(b.dataset.on==='1'?1:2))||(b.dataset.on==='1'&&ready(m)));"
      "if(m!=='echo'&&b.dataset.on==='0')b.textContent=v===3?'Stop':'Unlink'})};"
      "document.querySelectorAll('.lk [data-m]').forEach(b=>b.addEventListener('click',async()=>{b.disabled=true;"
      "if(b.dataset.on==='1'&&b.dataset.m!=='echo'&&ser()!==old&&!await save())return;"
      "fetch('/link',{method:'POST',body:new URLSearchParams({m:b.dataset.m,on:b.dataset.on})}).then(upd).catch(()=>{})}));"
#if HS_HOSTLISTS
      // the lists: got when the tab of the mode is opened
      "const LF={m17:['host','port'],ysf:['ysfhost','ysfport'],nxdn:['nxdnhost','nxdnport','nxdntg'],p25:['p25host','p25port','p25tg']};"
      "function list(k){const d=document.querySelector(`[data-l=${k}]`);if(!d||d.dataset.ok)return;d.dataset.ok=1;"
      "const q=d.querySelector('input'),s=d.querySelector('select');let L=[];"
      "const show=()=>{const w=q.value.toLowerCase().split(/\\s+/).filter(x=>x),h=LF[k].map(n=>N(n).value);"
      "const R=L.filter(r=>w.every(x=>r.t.includes(x)));"
      "s.replaceChildren(new Option(R.length+(w.length?' found':' reflectors'),''),...R.map(r=>{const o=new Option(r.n,r.i);"
      "o.selected=r.f[0]===h[0]&&r.f[1]===h[1]&&(h.length<3||r.f[2]===h[2]);return o}))};"
      "fetch('/hosts?m='+k).then(r=>r.ok?r.text():Promise.reject()).then(t=>{"
      "L=t.split('\\n').filter(x=>x&&x[0]!=='#').map((x,i)=>{const f=x.split('\\t');"
      "const n=[f[2],f[3],f[4]].filter(y=>y).join(' - ')||f[0];return{f,i,n,t:(n+' '+f[0]).toLowerCase()}});"
      "show();d.classList.remove('off')}).catch(()=>{delete d.dataset.ok});"
      "q.oninput=show;q.onkeydown=e=>{if(e.key==='Enter')e.preventDefault()};"
      "s.onchange=()=>{const r=L[s.value];if(s.value===''||!r)return;LF[k].forEach((n,i)=>{N(n).value=r.f[i]});upd()}}"
      "const open=()=>{const t=location.hash.slice(1);if(LF[t])list(t)};B.forEach(b=>b.addEventListener('click',open));open();"
      "G('hlb').onclick=()=>fetch('/hosts',{method:'POST'}).then(r=>r.text()).then(t=>{G('hlm').textContent=t}).catch(()=>{});"
#endif
      "function upd(){return fetch('/status').then(r=>r.json()).then(d=>{"
      "lkb('m17',d.ref,d.lm);lkb('dstar',d.ds,d.ld);if(G('rt'))G('rt').textContent=d.rt;"
      "for(const m in d.dv)lkb(m,d.dv[m][0],d.dv[m][1]);"
      "if(G('hlt'))G('hlt').textContent=d.hl;G('rad').textContent=d.rad;G('lh').textContent=d.lh;G('rssi').textContent=d.rssi;G('dsp').textContent=d.dsp;"
      "G('rbar').style.width=d.pct+'%';"
      "if(d.logs&&d.logs.length)"
      "G('logbody').replaceChildren(...d.logs.map(x=>{const r=document.createElement('tr');"
      "[x.t,x.c,x.d,x.m,x.s].forEach(v=>{r.insertCell().textContent=v});r.cells[1].style.fontWeight='bold';return r}));"
      "}).catch(()=>{})}upd();setInterval(upd,1000);" +
      el("/script") +
      el("h4") + "Version: 2.5 by Rick KD0OSS (c)2026" + el("/h4") + el("/body") + el("/html"));
  server.sendContent("");                               // the end of the page
}

// ---- leaving and starting a link (the buttons on the tab of each mode, and changed settings)
static void refLeave(void)
{
    if (refConnected || (refResolved && refTries > 0))      // a request may still be on its way
    {
        uint8_t pkt[10];

        memcpy(pkt, "DISC", 4);
        m17_encode_callsign(hsCfg.callsign, pkt + 4);
        udp.beginPacket(refIp, hsCfg.refPort);
        udp.write(pkt, sizeof(pkt));
        udp.endPacket();
    }
    refConnected = false;
}

static void refStart(void)
{
    refConnected = false;
    refResolved = false;
    refTries = 0;
    lastConnAttemptMs = millis();
    refRetryMs = 1000;
    snprintf(refWhy, sizeof(refWhy), "connecting");
}

#if HS_DSTAR
static void dsLeave(void)
{
    if (dsConnected || (dsResolved && dsTries > 0))         // a request may still be on its way
    {
        dsSendUnlink();
    }
    dsConnected = false;
    if (dsRfDest == DS_TO_REF)
    {
        dsRfDest = DS_TO_NONE;
    }
    if (!dsNetFromG2)                                       // a routed call does not need the link
    {
        dsNetStreamOpen = false;
        dsNetHdrPending = false;
        dsNetAbort = true;
    }
}

static void dsStart(void)
{
    dsConnected = false;
    dsResolved = false;
    dsTries = 0;
    dsLastConnMs = millis();
    dsRetryMs = 1000;
    snprintf(dsWhy, sizeof(dsWhy), "connecting");
}
#endif

// POST /link with m = m17 or dstar and on = 1 or 0.  The state is kept, so a restart comes back to it.
void handleWebLink() {
  const bool on = server.arg("on") == "1";
  const bool dstar = server.arg("m") == "dstar";
#if HS_DV
  for (int m = 0; m < DV_COUNT; m++) {
    if (server.arg("m") != dvKey[m]) continue;
    prefs.begin("m17hotspot", false);
    prefs.putBool((String(dvKey[m]) + "lnk").c_str(), on);
    prefs.end();
    hsCfg.dv.mode[m].link = on;
    dvLink((DvMode)m, on);
    Serial.printf("[CFG] %s: %s\n", dvModeName((DvMode)m), on ? "link" : "unlink");
    server.send(200, "text/plain", "ok");
    return;
  }
  if (server.arg("m") == "echo") {
    // not kept: after a restart the echo test is off
    const bool ok = dvEcho(on);
    Serial.printf("[ECHO] YSF, NXDN, P25, DMR: %s\n", !ok ? "not enough memory (PSRAM)" : (on ? "on" : "off"));
    server.send(200, "text/plain", ok ? "ok" : "not enough memory");
    return;
  }
#endif
  if (!dstar && server.arg("m") != "m17") {
    server.send(400, "text/plain", "unknown mode");
    return;
  }
  prefs.begin("m17hotspot", false);
  prefs.putBool(dstar ? "dslnk" : "reflnk", on);
  prefs.end();
  if (dstar) {
    dsLeave();
    hsCfg.dsLink = on;
    if (on) dsStart();
  } else {
    refLeave();
    hsCfg.refLink = on;
    if (on) refStart();
  }
  Serial.printf("[CFG] %s: %s\n", dstar ? "D-STAR" : "M17", on ? "link" : "unlink");
  server.send(200, "text/plain", "ok");
}

// Puts cfgNew into use without a restart.  Only what changed is touched, so the other link and a call go on.
// Returns what was done, for the web page.
static String applyConfig(void)
{
    const bool call  = strcmp(cfgNew.callsign, hsCfg.callsign) != 0;
    const bool radio = cfgNew.rxFreqHz != hsCfg.rxFreqHz || cfgNew.txFreqHz != hsCfg.txFreqHz ||
                       cfgNew.freqCorrHz != hsCfg.freqCorrHz || cfgNew.txPowerDb != hsCfg.txPowerDb || cfgNew.lnaGainDb != hsCfg.lnaGainDb ||
                       cfgNew.agcEn != hsCfg.agcEn;
    const bool m17   = call || cfgNew.m17En != hsCfg.m17En || strcmp(cfgNew.refHost, hsCfg.refHost) != 0 || cfgNew.refPort != hsCfg.refPort ||
                       cfgNew.module != hsCfg.module;
    const bool dsOn  = cfgNew.dsEn != hsCfg.dsEn;
    const bool route = dsOn || call || cfgNew.dsRoute != hsCfg.dsRoute || strcmp(cfgNew.dsIrcHost, hsCfg.dsIrcHost) != 0;
    const bool ds    = dsOn || call || cfgNew.dsPort != hsCfg.dsPort || cfgNew.dsProt != hsCfg.dsProt || strcmp(cfgNew.dsHost, hsCfg.dsHost) != 0 ||
                       strcmp(cfgNew.dsName, hsCfg.dsName) != 0 || cfgNew.dsRefMod != hsCfg.dsRefMod ||
                       cfgNew.dsLocMod != hsCfg.dsLocMod;
    const bool m17On = cfgNew.m17En != hsCfg.m17En;
    const bool dv    = !dvSame(cfgNew.dv, hsCfg.dv);
    const bool other = cfgNew.rxInvert != hsCfg.rxInvert || cfgNew.txInvert != hsCfg.txInvert;
    String done;

    // leave the old reflectors while the old settings are still there
    if (m17)
    {
        refLeave();
    }
    if (ds)
    {
        dsLeave();
    }

    portENTER_CRITICAL(&cfgMux);
    hsCfg = cfgNew;
    portEXIT_CRITICAL(&cfgMux);

    if (dv)
    {
        dvApply();
        done += "YSF, NXDN, P25, DMR: settings changed. ";
    }
    if (radio)
    {
        applyRadio = true;
        done += "radio retuned. ";
    }
    if (call)
    {
        applyCall = true;
        dsAuthState = 0;                        // the REF registration belongs to the callsign
    }
    if (m17)
    {
        refStart();
        done += m17On && !hsCfg.m17En ? "M17 is off. " : hsCfg.refLink ? "M17 reflector reconnecting. " : "M17 settings kept for the next Link. ";
    }
    if (ds)
    {
        dsStart();
        if (dsOn)
        {
            applyDstar = true;
        }
        dsUdpOpen();
        done += !hsCfg.dsEn ? "D-STAR is off. " : (hsCfg.dsLink ? "D-STAR relinking. " : "D-STAR settings kept for the next Link. ");
    }
    if (route)
    {
        dsIrcRestart = true;
        dsUdpOpen();
        if (hsCfg.dsEn)
        {
            done += hsCfg.dsRoute ? "Signing in for callsign routing. " : (dsOn || call ? "" : "Callsign routing is off. ");
        }
    }
    if (other)
    {
        done += "inversion changed. ";
    }
    if (done.length() == 0)
    {
        done = "nothing had changed.";
    }
    Serial.printf("[CFG] %s\n", done.c_str());
    return done;
}

void handleWebSave() {
  String note;
  prefs.begin("m17hotspot", false);
  if (server.hasArg("call")) prefs.putString("call", server.arg("call"));
  if (server.hasArg("host")) prefs.putString("host", server.arg("host"));
  if (server.hasArg("port")) prefs.putUShort("port", server.arg("port").toInt());
  if (server.hasArg("mod") && server.arg("mod").length() > 0) prefs.putUChar("mod", server.arg("mod")[0]);
  const char* freqKeys[2] = { "rxf", "txf" };
  for (int i = 0; i < 2; i++) {
    if (!server.hasArg(freqKeys[i])) continue;
    uint32_t hz = strtoul(server.arg(freqKeys[i]).c_str(), NULL, 10);
    if (hz >= 400000000UL && hz <= 510000000UL) prefs.putULong(freqKeys[i], hz);
    else note += String(i == 0 ? " RX" : " TX") + " frequency not changed: it must be 400000000 to 510000000 Hz.";
  }
  if (server.hasArg("fcorr")) prefs.putString("fcorr", String((int)constrain(server.arg("fcorr").toInt(), -20000, 20000)));
  if (server.hasArg("ssid")) prefs.putString("ssid", server.arg("ssid"));
  if (server.hasArg("pass")) prefs.putString("pass", server.arg("pass"));
  prefs.putBool("dsen", server.hasArg("dsen"));
  if (server.hasArg("dshost")) prefs.putString("dshost", server.arg("dshost"));
  if (server.hasArg("dsport")) prefs.putUShort("dsport", server.arg("dsport").toInt());
  if (server.hasArg("dsname")) {
    String name = server.arg("dsname");
    name.toUpperCase();
    // a host left over from another reflector would be the wrong one: REF and DCS hosts follow from the name
    if ((name.startsWith("REF") || name.startsWith("DCS")) && name != String(hsCfg.dsName) && server.arg("dshost") == String(hsCfg.dsHost) && server.arg("dshost").length() > 0) {
      prefs.putString("dshost", "");
      note += " The host of the old reflector was removed: " + name + " is found by its name.";
    }
    prefs.putString("dsname", name);
  }
  if (server.hasArg("dsprot")) prefs.putUChar("dsprot", (uint8_t)constrain(server.arg("dsprot").toInt(), 0, 3));
  prefs.putBool("dsroute", server.hasArg("dsroute"));
  if (server.hasArg("dsirc")) prefs.putString("dsirc", server.arg("dsirc").length() > 0 ? server.arg("dsirc") : String(DEFAULT_IRCDDB_HOST));
  if (server.hasArg("dsrmod") && server.arg("dsrmod").length() > 0) prefs.putUChar("dsrmod", server.arg("dsrmod")[0]);
  if (server.hasArg("dslmod") && server.arg("dslmod").length() > 0) prefs.putUChar("dslmod", server.arg("dslmod")[0]);
  saveDvConfig();
  if (HS_M17) prefs.putBool("m17en", server.hasArg("m17en"));
  if (server.hasArg("hang")) prefs.putUChar("hang", (uint8_t)constrain(server.arg("hang").toInt(), 0, 120));
  if (server.hasArg("txpwr")) prefs.putChar("txpwr", txGainStep[txGainFor(constrain(server.arg("txpwr").toInt(), -20, 11))].db);
  if (server.hasArg("lna")) prefs.putUChar("lna", (uint8_t)constrain(server.arg("lna").toInt(), 12, 72));
  prefs.putBool("agc", server.hasArg("agc"));
  if (HS_HOSTLISTS) prefs.putBool("hlauto", server.hasArg("hlauto"));
  prefs.putBool("rxinv", server.hasArg("rxinv"));
  prefs.putBool("txinv", server.hasArg("txinv"));
  prefs.end();

  loadConfig();
  const bool wifi = strcmp(cfgNew.wifiSsid, hsCfg.wifiSsid) != 0 || strcmp(cfgNew.wifiPass, hsCfg.wifiPass) != 0;
  if (wifi) {
    server.send(200, "text/plain", "Saved. The WiFi settings changed: the hotspot restarts now." + note);
    delay(500);
    ESP.restart();
  }
  server.send(200, "text/plain", "Saved: " + applyConfig() + note);
}

// ============================================================================
// 11. ARDUINO SETUP & MAIN LOOP
// ============================================================================
void setup() {
  pinMode(LED_BUILTIN, OUTPUT);
  digitalWrite(LED_BUILTIN, HIGH);
  Serial.begin(115200);
  delay(500);
  Serial.println("\n=== XIAO ESP32S3 + SX1255 Standalone Hotspot 2.5 ===");
  loadConfig();
  hsCfg = cfgNew;
  pinMode(PIN_SX_RST, OUTPUT);
  digitalWrite(PIN_SX_RST, LOW);
  pinMode(PIN_SPI_CS, OUTPUT);
  digitalWrite(PIN_SPI_CS, HIGH);
  SPI.begin(PIN_SPI_SCK, PIN_SPI_MISO, PIN_SPI_MOSI, PIN_SPI_CS);
  SPI.setFrequency(1000000);
  SPI.setDataMode(SPI_MODE0);
  fwdsp_init();
  m17_init_rrc();
  init_i2s();
  sx_init_radio();
#if HS_DSTAR
  {
    DstarCallbacks dcb = { dsRfHeaderCb, dsRfFrameCb, dsRfEndCb };
    dstarModemInit(&dsModem, &dcb, NULL);
    dsModem.txLevel = 1.0f;
  }
#endif
  dvSetup();
  capStart();
#if HS_HOSTLISTS
  hlSetup();
#endif
  xTaskCreatePinnedToCore(rfRxTask, "RX", 20480, NULL, 2, &rfTaskHandle, 0);
  xTaskCreatePinnedToCore(m17DspTask, "M17_DSP", 12288, NULL, 2, NULL, 1);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(hsCfg.wifiSsid, hsCfg.wifiPass);
  Serial.printf("[WiFi] Connecting to '%s'", hsCfg.wifiSsid);
  uint32_t wStart = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - wStart < 20000) {
    delay(250);
    Serial.print(".");
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("\n[WiFi] Connected! IP: %s\n", WiFi.localIP().toString().c_str());
    udp.begin(DEFAULT_REFLECTOR_PORT);
    dsUdpOpen();
    if (HS_M17 && HS_M17_REFLECTOR && hsCfg.m17En && hsCfg.refLink) sendReflectorConn();
  } else {
    Serial.printf("\n[WiFi] Failed (status=%d). Fallback AP: M17-Hotspot (192.168.4.1)\n", WiFi.status());
    WiFi.mode(WIFI_AP);
    WiFi.softAP("M17-Hotspot");
  }

  configTime(-6 * 3600, 3600, "pool.ntp.org", "time.nist.gov");

  server.on("/", HTTP_GET, handleWebRoot);
  server.on("/status", HTTP_GET, handleWebStatus);
  server.on("/capture", HTTP_GET, handleWebCapture);
  server.on("/save", HTTP_POST, handleWebSave);
  server.on("/link", HTTP_POST, handleWebLink);
#if HS_HOSTLISTS
  server.on("/hosts", HTTP_GET, handleWebHosts);
  server.on("/hosts", HTTP_POST, handleWebHostsNow);
#endif
  server.begin();
}

#if HS_CROSS
// The talk group of a routed DMR radio is kept, so that calls reach the radio after a restart too.  Saved while the
// radio is quiet, because writing to the flash holds up both cores.
static void keepTalkGroup(void)
{
    const uint32_t tg = dvTalkGroup();

    if (tg == 0U || tg == hsCfg.dv.dmrTg || radioKeyed || dvRxActive() || dvEchoOn() || applyRadio)
    {
        return;
    }
    hsCfg.dv.dmrTg = tg;
    prefs.begin("m17hotspot", false);
    prefs.putULong("dmrxtg", tg);
    prefs.end();
    Serial.printf("[DMR] Calls for the radio go out on TG %lu, kept for the next start\n", (unsigned long)tg);
}
#endif

void loop() {
  static uint32_t lastBlink = 0;
  static bool led = false;
  server.handleClient();
  {
    // receive gain: printed when it changes, and for each carrier heard
    static uint32_t lastAgc = 0;
    static uint8_t lastCode = 0;
    if (millis() - lastAgc >= 2000) {
      lastAgc = millis();
      if (agcPeakPow > 0.0f || agcCode != lastCode) {
        lastCode = agcCode;
        Serial.printf("[AGC] gain -%d dB (code %u), strongest %.1f dBFS, clipping %.3f\n", agcReductionDb(agcCode), (unsigned)agcCode,
                      agcPeakPow > 0.0f ? 10.0 * log10((double)agcPeakPow) : -120.0, (double)agcPeakClip);
        agcPeakPow = 0.0f;
        agcPeakClip = 0.0f;
      }
    }
  }
#if HS_DSTAR
  if (hsCfg.dsEn) {
    static uint32_t lastDs = 0;
    if (millis() - lastDs >= 2000) {
      lastDs = millis();
      Serial.printf("[DS] level=%.0f peak=%.0f dc=%.0f state=%d syncHits=%u headerOK=%u headerBad=%u calls=%lu keyed=%d\n",
                    (double)dsModem.level, (double)dsPeak, (double)dsModem.dc, (int)dsModem.state,
                    dsModem.syncHits, dsModem.goodHeaders, dsModem.badHeaders, (unsigned long)dsRfCalls, (int)radioKeyed);
      // a radio more than 1 kHz off centre loses part of its signal in the channel filter
      static unsigned int lastHits = 0;
      if (dsModem.goodHeaders != lastHits) {
        lastHits = dsModem.goodHeaders;
        int off = (int)(dsModem.lockOffset * 1.923f);
        Serial.printf("[FREQ] radio is %+d Hz from centre; frequency correction for it: %ld\n", off, (long)hsCfg.freqCorrHz + off);
      }
      dsPeak = 0.0f;
    }
  }
#endif
#if HS_M17 && HS_M17_REFLECTOR
  pollReflectorUdp();
#endif
#if HS_DSTAR
  pollDstarUdp();
#endif
  pollDv();
#if HS_CROSS
  keepTalkGroup();
#endif
#if HS_HOSTLISTS
  pollLists();
#endif
  if (reconfigRequested) {
    reconfigRequested = false;
    sx_init_radio();
  }
  if (millis() - lastBlink >= (refConnected ? 1000 : 250)) {
    lastBlink = millis();
    led = !led;
    digitalWrite(LED_BUILTIN, led ? LOW : HIGH);
  }
  delay(2);
}

// The Arduino loop task defaults to an 8 KB stack; give it more (WiFi/UDP/web page calls run on it).
// Kept at the END of the file on purpose: the IDE inserts its generated prototypes before the first
// function-looking line, and this macro looks like one.
#ifdef SET_LOOP_TASK_STACK_SIZE
SET_LOOP_TASK_STACK_SIZE(16 * 1024);
#endif
