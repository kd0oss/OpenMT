D-STAR part of the hotspot (start with README.txt)
==================================================

Arduino: open m17_dstar_hotspot.ino (the folder name must stay m17_dstar_hotspot).  All the other files in the
folder are compiled with it.

Files from OpenMT, used unchanged
  dstar_codec.c/.h   D-STAR header coding (clients/openmt_radio/core)
  dstar_fec.h        AMBE frame FEC (protocols/DSTAR)
  dstar_jitter.h     jitter buffer for the frames from the reflector (protocols/DSTAR)
  fec_tools.c/.h     Golay etc. (tools); 83 KB of flash, no RAM
New
  dstar_modem.c/.h   C port of OpenMT Radio's DstarMode: the GMSK receiver and transmitter on 24 kHz samples

D-STAR setup (web page, D-STAR tab)
  Enable D-STAR, reflector name (e.g. XRF757), host name, protocol, port (0), reflector module, hotspot
  module.  Your callsign is the one already set for M17.  Everything is off until enabled.
  With callsign routing off the radio can use any UR; link commands are ignored, the hotspot stays on the configured
  reflector.  With routing on see "Callsign routing" below.
  The header sent to the reflector has RPT1 = <call> <hotspot module>, RPT2 = <reflector> <reflector module>.

DSP load meter
  Serial: "[DSP] load avg=... max=... over-budget blocks=..." every 5 s, and the web page shows avg / max
  microseconds for one 4 ms block (budget 4000).  Please send me the numbers while receiving and while keyed.

Checked on a PC (not on the ESP32)
  - D-STAR modem vs the original OpenMT DstarMode: same calls found with noise, DC offset and inverted signal,
    TX samples within 1 count, TX -> RX frame for frame identical.
  - Glue: RF call -> DSVT packets, DSVT packets -> jitter buffer -> modulator -> receiver, 42/42 frames.
  - Whole sketch passes a syntax check against stub Arduino/ESP headers.

Changes after the first on-air test (IC-92AD)
  - The frame sync is matched without using the tracked frequency offset, and a better match restarts the header:
    the radio sends 110 ms of alternating bits first while the offset still drifts, and the old receiver locked there.
  - The receiver gets the samples with the DC filter's correction put back.
  - Transmit polarity turned round to match the IC-92AD (DS_TX_ONE_IS_HIGH in the .ino).

Second change after on-air tests
  - The IC-92AD next to the hotspot overloaded the SX1255: I and Q clipped, which damaged the D-STAR header.
  - Automatic gain: the LNA gain steps down (to 48 dB below maximum) for a strong or clipped signal and returns
    after 10 s without a carrier.  Used for M17 too.  Web page: "RX gain step" and "Automatic gain reduction".
      [AGC] gain -36 dB (code 5), strongest -24.1 dBFS, clipping 0.010
  - "Frequency correction (Hz)" on the web page moves RX and TX.  [FREQ] prints the measured error after a sync.
    Below about 1000 Hz it does not need correcting.

Reflector link
  - Checked against the reflector software xlxd on a PC: link, keep-alive, and a call each way.
  - The web page says why there is no link; the serial monitor shows each request ([D-STAR] lines).
  - A suffix on the callsign (-9, /P) is left off: reflectors refuse it.  After a refusal the next try is 2 minutes later.

Echo test
  - Set UR on the radio to seven blanks and E ("       E").  The hotspot records the call (up to 30 s) and sends it back
    one second after it ends.  It is not sent to the reflector, and no link is needed.  "Enable D-STAR" must be on.
      [ECHO] Recorded 150 frames (3.0 s)  /  [ECHO] Playing ...  /  [ECHO] Done
  - Set UR back to CQCQCQ to talk on the reflector.

Saving settings (version 1.2)
  - Save applies the changes at once and shows what was done; only a change of the WiFi name or password restarts the board.
  - Only the part that changed is touched: a new M17 module does not drop the D-STAR link, a new frequency drops neither.

Web page (version 1.3)
  - Tabs: Status (both links, radio, history), M17, D-STAR, General (callsign, frequencies, gain, WiFi).
  - Save stores the settings of all tabs.  The M17 link line has the form of the D-STAR one and says why there is no link.

Link and Unlink (version 1.4)
  - On the M17 and D-STAR tabs, one pair for each reflector.  The state is kept: after a restart a link that was unlinked stays unlinked.
  - Link while there is no answer asks again at once.  Changed settings of an unlinked reflector are used at the next Link.

REF and DCS reflectors (version 1.5)
  - The protocol follows from the reflector name: REFnnn = D-Plus (port 20001), DCSnnn = DCS (30051), others DExtra (30001).
    It can also be chosen by hand, e.g. an XLX by D-Plus or DCS.  Port 0 is the usual one of the protocol; a port you had
    saved that is one of these three counts as 0.
  - REF and DCS need no host name.  Changing the name to a REF or DCS removes the host of the old reflector.
      REF: address from the registration server, or refnnn.dstargateway.org.   DCS: dcsnnn.xreflector.net.
    A few DCS reflectors are at another address: enter it as the host.
  - REF reflectors accept only callsigns registered for D-STAR gateway use.  The hotspot sends your callsign to
    auth.dstargateway.org before the first link and every 6 hours.  "refused by the reflector (is the callsign registered
    for D-STAR gateways?)" on the Status tab: see dstargateway.org.
  - UR is sent to a reflector as CQCQCQ, and the header flags as 0, as the gateways do.

Callsign routing (version 1.5)
  - D-STAR tab: "Sign in to ircDDB and route calls by UR".  Off until switched on.  The server is QuadNet's.
    While it is on, the callsign heard in each call (not in an echo test) and this hotspot are announced on the network.
  - UR on the radio:
      CQCQCQ     the linked reflector
      N0CALL     where N0CALL was heard last (or a QuadNet group of that name)
      /N0CALLB   repeater N0CALL, module B  (the module is always the 8th character: "/W1AW  B")
      "       E" echo test
    REF/XRF/DCS/XLX names, and names with L or U as the 8th character, are not looked up: they go to the reflector.
  - A routed call does not go to the reflector.  The Status tab says where the last one went, or why it did not go.
  - The radio is not told when a call could not be routed.
  - To be called by others: forward UDP port 40000 of your router to the hotspot, and make one call first so that the
    network knows where you are.  Without forwarding an answer mostly still arrives, soon after a call of yours.
  - One call at a time, from the reflector or routed, whichever comes first.
  - The list of gateways is kept in memory (12 bytes each).  If it does not fit, the missing ones are asked for one by one.

Checked for version 1.5 on a PC, with the network code of this sketch
  - DExtra, D-Plus and DCS against the reflector software xlxd: link, 36 s of keep-alive, a call each way, unlink.
  - Routing against the gateway software ircDDBGateway: calls each way by callsign and by repeater.  The ircDDB server and
    the REF registration server were stand-ins written for the test.
NOT checked: the live QuadNet network, the REF registration and a real REF or DCS reflector.
