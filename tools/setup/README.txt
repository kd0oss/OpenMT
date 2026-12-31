OpenMT setup wizard
Created by Rick KD0OSS

What it does
------------
Sets up a new station, and changes the setup later, above all when the modem is replaced.  There are two ways to use it:

  command line   sudo ./openmt-setup              (in the OpenMT folder; the only way on a new Pi)
  web page       Settings -> Setup in the dashboard, or http://<address of the Pi>/setup.html

Both ask for the modem, the frequencies, the station and the modes, show what is going to happen, and do it.

  sudo ./openmt-setup --detect         look for a modem on the serial ports and on USB
       ./openmt-setup --status         show the present setup
       ./openmt-setup --dry-run        ask the questions, change nothing
  sudo ./openmt-setup --undo           put back the setup of before the last change
  sudo ./openmt-setup --rebuild        compile the programs again as well (after an update of the project)
  sudo ./openmt-setup --base           only install or update the database, the dashboard and the root services
  sudo ./openmt-setup --answers FILE   no questions; FILE is JSON, what it leaves out stays as it is, for example
       {"modem": "openmt", "port": "ttyUSB0", "mode": "duplex", "rxFrequency": "449.900", "txFrequency": "444.900",
        "modes": ["DMR", "YSF"], "gateways": ["YSF"]}
       modem: mmdvm_hs, mmdvm, openmths, openmt, sx1255 or hackrf      modes: DMR DSTAR P25 NXDN YSF M17 FM
       more: baud, resetPins, useProfile, callsign, title, location, description, latitude, longitude, dmrId, bmAddress, bmPass
       with --yes it does not ask, with --dry-run it only shows what it would do

An installation that exists already
-----------------------------------
Run  sudo ./openmt-setup --base  once after the update.  It adds the new tables, copies the dashboard and starts
openmt-setup.service, which the page needs.  Saved settings, the database user and your own nginx site stay.

What happens when the modem changes
-----------------------------------
A bridge and a host only create settings that are missing and never change a saved one.  So after a change by hand the
serial speed, the levels, the inversions and the filters of the old modem stay in use.  The wizard therefore

  1. compiles what is missing, while the old setup still runs (when this fails, nothing has changed)
  2. keeps the settings, the state of the services and the boot files in /var/lib/openmt (for --undo)
  3. stops the services
  4. keeps the settings of the old modem in modem_host.setup_profiles and removes them from modem_host.config: the port,
     levels and options of the modem, and rxLevel, txLevel, rfPower, rxOffset, SlotPhase and the filters of the modes.
     Everything else (talk groups, reflectors, passwords, callsigns, FM tones ...) stays.
  5. puts back the kept settings when the new modem was used before (this can be declined); otherwise the bridge and
     the hosts create their own defaults
  6. installs the service files, with the folder and the user of this installation in them, and exactly one drop-in of
     a bridge for the modem host.  A service file that is there already and differs is kept, because it may hold your
     own options, unless the program it starts does not exist.
  7. enables the services of the choice and disables the other bridges and modes
  8. changes /boot/firmware/config.txt and cmdline.txt when needed; the old files stay beside them as *.openmt-bak
        modem on the header   enable_uart=1, dtoverlay=miniuart-bt (Pi 5: dtparam=uart0=on), no login console on the
                              serial port, no I2S, and if wanted GPIO20 low and GPIO21 high
        SX1255                dtparam=spi=on, dtparam=i2s=on, dtoverlay=genericstereoaudiocodec, no dtparam=audio=on
     A line that is not wanted becomes a remark that starts with "#openmt-setup:".
  9. starts the services and watches for about 20 seconds whether they stay up; or asks for a restart of the Pi

When step 3 to 8 fails, the setup from before is put back at once.

The search for the modem
------------------------
Each serial port is asked for the firmware version at 115200, 460800, 921600 and 230400 baud, as MMDVM, OPENMT_HS and
OPENMT_SAMPLE modem.  The services stop for this and start again.  A modem on the header cannot be found while the login
console uses the port or its NRST pin is held low; choose it by hand then.  The SX1255 is only seen when its I2S sound card
is set up, the HackRF by its USB number.

Files
-----
  openmt-setup                     starts the wizard, installs PHP when it is missing
  tools/setup/setup.php            the part that runs as root, and the worker for the page (--daemon)
  tools/setup/wizard.php           the questions of the command line
  tools/setup/base.php             the first installation
  tools/setup/openmt-setup.service runs the worker
  dashboard/www/setup.html         the page
  dashboard/www/setupPlan.php      the lists of modems and modes, all checks, the changes in the database and the boot files

Safety
------
The web server gets no rights.  The page only stores its answers in modem_host.setup_runs; the worker checks them again,
takes nothing but names of its own lists, and starts programs without a shell.  A request needs the login of the dashboard,
POST and the header X-OpenMT: 1; it expires after 2 minutes and is emptied when it is done, because it can hold the
password of the DMR server.  Somebody who has the dashboard login can stop and reconfigure the station, so change
admin / admin (both wizards ask for it).  To do without the page:  sudo systemctl disable --now openmt-setup
The backups in /var/lib/openmt can only be read by root; they hold the passwords that are settings.

Limits
------
One modem: the table modem_host.config has a unique key on (module, parameter) without the modem name, so it cannot hold
the settings of a modem2.  The D-STAR gateway also needs ircDDBGateway, and the firmware of a modem is not flashed here.

Test
----
  tools/setup/test/run_test.sh       the checks and the changes of the boot files, without a database
