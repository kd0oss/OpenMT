/*
 * What is built into the hotspot.  1 = in, 0 = left out; a part that is left out takes no flash, memory or
 * processor time, and disappears from the web page.  Change it here and compile again.
 */
#ifndef HOTSPOT_CONFIG_H
#define HOTSPOT_CONFIG_H

/* ---- modes ---- */
#define HS_M17                  1       /* M17 voice and packets */
#define HS_DSTAR                1
#define HS_YSF                  1       /* Yaesu System Fusion */
#define HS_NXDN                 1       /* NXDN, 4800 bit/s (6.25 kHz) */
#define HS_P25                  1       /* P25 phase 1 */
#define HS_DMR                  1       /* DMR, simplex */

/* ---- networks ---- (without its network a mode is only received and shown on the Status tab) */
#define HS_M17_REFLECTOR        1
#define HS_DSTAR_REFLECTOR      1       /* XRF and XLX (DExtra) */
#define HS_DSTAR_REF            1       /* REF (D-Plus) and the registration it needs */
#define HS_DSTAR_DCS            1       /* DCS */
#define HS_DSTAR_ROUTING        1       /* callsign routing (ircDDB) */
#define HS_YSF_REFLECTOR        1
#define HS_NXDN_REFLECTOR       1
#define HS_P25_REFLECTOR        1
#define HS_DMR_NETWORK          1       /* BrandMeister, TGIF and others that speak the Homebrew protocol */

/* ---- lists of reflectors ---- (from hostfiles.nz0p.com, to choose from on the web page; needs PSRAM and a partition
   scheme with SPIFFS, as "Default with spiffs") */
#define HS_HOSTLISTS            1

/* ---- details ---- */
/* 0: P25 is sent with the pulse of OpenMT's p25_host, which a real radio was found to decode.  1: with the C4FM shaping
   filter of the standard as well.  Try the other one if a radio breaks up on P25. */
#define HS_P25_TX_C4FM          0

/* ---- worked out from the above ---- */
#if !HS_DSTAR
#undef HS_DSTAR_REFLECTOR
#undef HS_DSTAR_REF
#undef HS_DSTAR_DCS
#undef HS_DSTAR_ROUTING
#define HS_DSTAR_REFLECTOR      0
#define HS_DSTAR_REF            0
#define HS_DSTAR_DCS            0
#define HS_DSTAR_ROUTING        0
#endif

/* a DMR radio on YSF and NXDN reflectors (needs both modes and the reflector of the other one) */
#define HS_CROSS_YSF            (HS_DMR && HS_YSF && HS_YSF_REFLECTOR)
#define HS_CROSS_NXDN           (HS_DMR && HS_NXDN && HS_NXDN_REFLECTOR)
#define HS_CROSS                (HS_CROSS_YSF || HS_CROSS_NXDN)

#define HS_DV                   (HS_YSF || HS_NXDN || HS_P25 || HS_DMR)
#define HS_DSTAR_LINK           (HS_DSTAR_REFLECTOR || HS_DSTAR_REF || HS_DSTAR_DCS)
#define HS_DSTAR_TCP            (HS_DSTAR_REF || HS_DSTAR_ROUTING)

#endif
