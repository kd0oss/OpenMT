DMR cross mode gateway
Created by Rick KD0OSS

What it does
------------
Lets a DMR radio use YSF (DN) and NXDN reflectors, both ways. DMR, YSF DN and NXDN carry the same 49 voice bits every
20 ms, so the bits are moved from one frame format to the other. Nothing is decoded: no AMBE hardware is needed.

Where it fits
-------------
It stands between dmr_gateway and the networks. dmr_gateway logs in to it as if it were BrandMeister:

                                              Mode DMR   --> your DMR master, passed on unchanged
  dmr_host <-> dmr_gateway <-> cross_gateway  Mode YSF   --> a YSF reflector
                                              Mode NXDN  --> an NXDN reflector

The NXDN and YSF hosts and gateways are not used for this and do not have to run.

Install
-------
  cd protocols/CROSS && mkdir build && cd build && cmake .. && make
  mysql -u root -p modem_host < ../cross.sql
  sudo cp ../cross-gateway.service /etc/systemd/system/     (edit the paths if OpenMT is not in /home/pi/OpenMT)
  sudo systemctl daemon-reload
  sudo systemctl enable --now cross-gateway
Build dmr_gateway again too: it has to answer when it is told to log in again (see below).

Settings
--------
1. Dashboard, Miscellaneous tab, CROSS (there after the first start):
     Mode            DMR, YSF or NXDN. Can be changed at any time.
     DMR_Address     Address of your DMR master: what is in BM_Address now
     DMR_Port        Its port, normally 62031
     YSF_Reflector   Number of the reflector, as in the YSF list of the dashboard
     NXDN_Reflector  Talk group of the reflector, as in the NXDN list
     NXDN_ID         Your NXDN id. Only needed if your callsign is not in the table nxdn_ids
     NXDN_RAN        1 unless the reflector says otherwise
     Radio_TG        Talk group on which the radio hears the reflector. Follows the last one the radio called
     Radio_Slot      The same for the time slot
2. DMR settings: BM_Address 127.0.0.1 and BM_Port 62040 (62041 for modem 2, and so on). Leave the password: it still goes to
   your DMR master. Then restart dmr_gateway.

The radio must have the talk group in its receive list. In the modes YSF and NXDN every call of the radio goes to the
reflector, whatever talk group it uses.

The dashboard shows "CROSS Gateway" with the link. The DMR gateway shows "Linked to BM" in every mode, because for
dmr_gateway this program is the master.

Callers
-------
  YSF  -> DMR   the DMR id of the callsign (table dmr_ids), else your own DMR id
  NXDN -> DMR   the DMR id of the callsign of the NXDN id (nxdn_ids, dmr_ids), else the NXDN id as it is
  DMR  -> YSF   the callsign of the DMR id, else your callsign
  DMR  -> NXDN  the NXDN id of that callsign, else NXDN_ID

Limits
------
  - YSF full rate voice (VW) uses another coding and cannot be sent to DMR. The log says so when somebody uses it.
  - FCS rooms, text messages and GPS are not passed on.
  - The other direction (a YSF or NXDN radio on a DMR network) is not included.
  - It must run on the same computer as dmr_gateway.

Changes to other parts of OpenMT
--------------------------------
  protocols/DMR/gateway/dmrgateway.c  Once logged in, the gateway threw away every packet that was not voice, also the request
                                      of a master to log in again (MSTNAK). It could then stay cut off until it was
                                      restarted, with BrandMeister too. Now it logs in again.
  protocols/YSF/ysf_func.c, .h        Two new functions that read and write the voice of a DN frame. The rest is unchanged.
  db/openmt.sql                       The service, and an index on the callsign in dmr_ids.
