OpenMT XIAO ESP32-S3 + SX1255 hotspot, version 2.5
==================================================
M17, D-STAR, YSF, NXDN (4800), P25 phase 1 and DMR (simplex).  D-STAR details are in README_DSTAR.txt.

****** This was created using AI based on my OpenMT code base.  ********************

I used Arduino 1.8.19 making sure to install the XAIO ESP32S3 board libraries.

Before compiling
  - Tools > PSRAM > "OPI PSRAM".  This is needed: without it the web page may not come up.  The serial monitor shows
    about 8 million bytes free in the line "[DV] PSRAM: ..." when it is on, and a warning when it is off.
  - All .c and .h files stay next to the .ino, in a folder named m17_dstar_hotspot.
  - Everything fits, so everything is built in.  To leave modes or reflectors out, set them to 0 in hotspot_config.h.
      Flash / global variables:  all 1305 KB / 156 KB,  M17 + D-STAR 1207 / 142,  D-STAR only 1181 / 126,
      M17 only 1095 / 109  (KB = 1000 bytes)

Setting up a mode (web page, one tab each).  The new modes are off until enabled; saved settings are kept.
  YSF    reflector host, port (42000)
  NXDN   reflector host, port (41400), talkgroup, RAN (as in the radio)
  P25    reflector host, port (41000), talkgroup, NAC (hexadecimal, as in the radio)
  DMR    network host, port (62031), DMR ID of the hotspot, password of the network, colour code (as in the radio)
  Port 0 is the usual port.  Link / Unlink are on the tab of the mode, and the state is kept over a restart.

Several modes at once
  - All enabled modes listen at the same time; the first one that recognises its signal gets the call.
  - After a radio call its mode is held for 10 s (General tab): calls from the other networks do not
    come out in that time.  After a network call it is 3 s.  Calls from the radio always win.
  - One call at a time.  A second network call that arrives during another one is not sent.

DMR
  - Simplex: radio set to a simplex channel (RX = TX frequency, no repeater).  Calls go to the network on time slot 2.
  - Calls from both network slots come out, one at a time.
  - Voice only: no text messages or data.

A DMR radio on YSF and NXDN reflectors
  - DMR tab, "Send DMR calls to": DMR network, YSF reflector or NXDN reflector.  The reflector is the one set on the YSF or
    NXDN tab, linked with the buttons there; that mode itself may be off.  The DMR network is not used meanwhile.
  - DMR, NXDN and YSF "DN" carry the same voice.  It is moved over as it is, not decoded, so nothing is lost.
  - YSF stations in the wide mode (VW) use another voice coding and cannot be heard; the serial monitor says so.
  - Calls to YSF go out with the callsign of the hotspot.  Calls from YSF show the DMR ID set on the DMR tab; the callsign is
    in Recent Heard.  Calls to NXDN need your NXDN ID.  Calls from NXDN show the NXDN ID of the caller.
  - Calls come out on the talk group the radio called last, or the one set on the DMR tab.
  - The echo test works with it, and then goes through the conversion both ways.

Not supported: FCS rooms, YSF/DMR option strings, looking up callsigns for DMR IDs, other ways from one mode to another.

Changes that also affect M17 and D-STAR
  - The receivers run on core 0 now, the SX1255 and the transmitter stay on core 1.  Serial every few seconds:
      [DSP] load ...   core 1          [RX] load ...   core 0, for each receiver, and samples lost (should be 0)
  - M17: the first header and the last frame of a call were lost, and the end of a call was noticed late.  Corrected.
  - M17 has an "Enable M17" box (on).  The 10 s hold above applies to M17 and D-STAR as well.

If P25 breaks up in the radio: set HS_P25_TX_C4FM to 1 in hotspot_config.h.

Checked on a PC, with the whole sketch from I/Q samples to the network and back
  - Each new mode: a call made by OpenMT Radio's transmitter went through two hotspots and a test reflector to
    OpenMT Radio's receiver, 150 to 162 voice blocks, all right.  M17 and D-STAR likewise, against test reflectors.
  - YSF and DMR also against the reflector software xlxd.
  - Two minutes of noise: no false calls.  10% lost network packets: the call goes on.
  - The ESP32 program compiles with all of it, with each mode left out, and with all reflectors left out.
    It starts in an emulator, up to the WiFi, which the emulator does not have.
NOT checked: the board, a real radio in the new modes, processor load on the board, live reflectors and DMR networks.

Version 2.0.1
  - M17: noise that looks like a frame is told apart by how well it decodes.  It is no longer printed as a packet or
    header with a CRC error, and the receiver does not stop listening for 40 ms after it.
  - M17 packets are only taken after a valid header.
  - Warning on the serial monitor when PSRAM is off.

Version 2.0.2
  - Status tab: "Save the last 30 seconds of received signal" (or http://<address>/capture) gives a WAV file of what the
    receivers were given, about 1.4 MB, for finding out why a radio is not decoded.  Not recorded while transmitting.

Version 2.0.3
  - YSF from a Yaesu was not received at all.  Its signal is shaped completely in the radio, and OpenMT's receive filter,
    made for the pulse OpenMT sends, spoiled it.  Each frame is now read with and without that filter and the better one is
    kept, between the samples, with the timing taken from the whole frame.  NXDN has the same receiver and got the same.
    Checked with a recording of a real YSF call: all 14.5 s decode.

Version 2.1
  - Echo test for YSF, NXDN, P25 and DMR: Status tab, "Echo test", On.  A call from the radio (up to 30 s) is decoded, kept,
    and sent back to the radio about a second after it ends, through the same path as a call from a reflector.  No link is
    needed.  While it is on, calls do not go to a reflector or come from one.  It switches itself off after 10 minutes
    without a call and at a restart.  D-STAR has its own (UR = seven blanks and E); for M17 use @PARROT of the reflector.
  - The [FREQ] line is only printed for real D-STAR calls.

Version 2.1.1
  - The echo test cut DMR off after about a second, and could cut P25: the "call lost" timer ran out by mistake.

Version 2.2
  - Recent Heard shows the duration of each call, and "M17 Voice" or "M17 Packet".  Calls from the radio: from the header to
    the last frame.  Calls from a network: the time the hotspot transmitted.  A call that is going on counts up, "-" means
    that it was not transmitted.  Each call has its own line now, also when the same station calls again.
  - D-STAR calls from a reflector were cut off as soon as they began ("Maximum transmit time reached").  Corrected.

Version 2.2.1
  - Unlink can only be pressed when there is a link.  While the hotspot is still trying, the button says "Stop".
    A mode without a reflector (no host, DMR ID or NXDN talkgroup set) has both buttons greyed out.

Version 2.3.1
  - M17: every few hours noise passed the CRC of a header and was shown as a call.  A header that decodes badly now counts
    only if a frame follows it in the right place, so weak stations are still heard.

Version 2.3.2
  - The hotspot restarted again and again ("Task watchdog got triggered ... DS_NET") while the list of gateways came in from
    ircDDB, when the receivers left too little time on the same core.  Corrected.

Version 2.4
  - TX power on the General tab, against the usual setting (0 dB): +11 to -20 dB.  It changes the gain of the SX1255 and works
    from the next transmission.  The serial monitor shows the register.  With an amplifier behind the hat, begin low and
    measure: more drive than it is made for gives distortion and harmonics.

Version 2.4.1
  - DMR radio on an NXDN reflector: the caller is taken from the NXDN frames of the call, not from the header of the network
    packets, which some bridges do not keep up to date.  The serial monitor tells when the two differ.

Version 2.4.2
  - DMR radio on a YSF or NXDN reflector: the talk group the radio called last is kept over a restart.  Before, calls went out
    on the one of the DMR tab after each restart, and a radio with another talk group stays silent.
  - A talk group entered on the DMR tab is used at once.
  - Link / Unlink moved from the Status tab to the tab of each mode.  The Status tab still shows the state of every link.

Version 2.4.3
  - DMR radio on an NXDN reflector: the caller is also read from the voice frames, and used if it differs.  The serial monitor
    shows all three for each call: "Caller in the packets ..., at the start ..., in the voice ..." (at the start 0 = missed).

Version 2.5
  - Lists of reflectors for M17, YSF, NXDN and P25, to choose from on the tab of each mode.  Search by name, number or country;
    a choice fills in the host, the port and (NXDN, P25) the talk group.  For M17 the module is still yours to set.
  - The lists come from https://hostfiles.nz0p.com once a day while the radio is quiet, or with "Update now" on the General
    tab (at most once an hour, the rule of the site).  They are kept in the flash.  If a download fails the last list stays.
    The request names this software and your callsign, as the site asks.
  - Data: DVRef reflector registry, CC BY 4.0, reformatted by hostfiles.nz0p.com and shortened here.  Reflectors with only an
    IPv6 address are left out.  The site has no D-STAR list, and DMR networks need an account, so these stay as they were.
  - Needs PSRAM and a partition scheme with SPIFFS ("Default with spiffs", the usual one).  HS_HOSTLISTS 0 in
    hotspot_config.h leaves it out.  With an ESP32 core before 4.0 the certificate of the site is not checked.
  - Link saves what you changed on the page first, so a reflector can be chosen and linked with one press.
