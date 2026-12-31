<?PHP
/***************************************************************************
 *   Copyright (C) 2026 by Rick KD0OSS                                     *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 3 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 *   This program is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU General Public License for more details.                          *
 *                                                                         *
 *   You should have received a copy of the GNU General Public License     *
 *   along with this program; if not, see <http://www.gnu.org/licenses/>   *
 *                                                                         *
 ***************************************************************************/


/*
 * What the setup wizard knows: the modems, the modes, the checks of the answers, and the changes in the database
 * and in the boot files of the Pi.  The web page (setup.html, through data_query.php) and the root program
 * (tools/setup/setup.php: command line wizard and worker of the page) both use this file, so an answer is checked
 * by the same code everywhere, and a request of the page is checked a second time before anything is done.
 *
 * Nothing in this file starts a program or writes a file.
 */

if (PHP_SAPI !== 'cli' && basename($_SERVER['SCRIPT_NAME'] ?? '') === 'setupPlan.php')
{
    http_response_code(403);
    exit;
}

/* The unique key of modem_host.config is (module, parameter), so the table can hold the settings of one modem. */
const SU_MODEM = 'modem1';

/* rows a bridge publishes for the modem host; they must not outlive the bridge that wrote them */
const SU_PUBLISHED = array('streamType', 'bridgePort', 'creditPacing', 'statusM17Index', 'calibration');

/* settings of the "config" section that belong to the station and not to the modem */
const SU_KEEP = array('rxFrequency', 'txFrequency', 'mode', 'debug', 'modem');

/* settings in the sections of the modes that depend on the modem (levels, filters, timing, calibration) */
const SU_MODE_PARAMS = array('rxLevel', 'txLevel', 'rfPower', 'rxOffset', 'rxWide', 'postDemBW', 'ifFilter', 'scanMult',
                             'slotPhase', 'SlotDelay', 'ctcssTxLevel', 'idLevel');

/*
 * suModems()
 *
 * Returns: the modems, id => array(label, help, unit, dir, program, dropin, link, stream, serial, baud, bauds,
 *   board, packages, boot, lowMHz, highMHz, noModes).
 */
function suModems()
{
    $bauds = array(115200, 230400, 460800, 921600);

    return array(
        'mmdvm_hs' => array(
            'label' => 'MMDVM_HS hotspot board', 'help' => 'ADF7021 hotspot boards with the MMDVM_HS firmware: MMDVM_HS_Hat, ZUMspot, Jumbospot, Nano hotSPOT',
            'unit' => 'mmdvm-bridge.service', 'dir' => 'modem/mmdvm-bridge', 'program' => 'mmdvm_bridge', 'dropin' => 'mmdvm.conf', 'link' => 'mmdvm0',
            'stream' => 'FRAME', 'serial' => true, 'baud' => 115200, 'bauds' => $bauds, 'board' => 'hotspot', 'packages' => array(),
            'lowMHz' => 144, 'highMHz' => 950, 'noModes' => array('FM'),
            'note' => 'M17 needs MMDVM firmware with M17.'),
        'mmdvm' => array(
            'label' => 'MMDVM repeater board', 'help' => 'Full MMDVM modem (STM32, Due, Teensy) wired to a radio or a repeater',
            'unit' => 'mmdvm-bridge.service', 'dir' => 'modem/mmdvm-bridge', 'program' => 'mmdvm_bridge', 'dropin' => 'mmdvm.conf', 'link' => 'mmdvm0',
            'stream' => 'FRAME', 'serial' => true, 'baud' => 460800, 'bauds' => $bauds, 'board' => 'repeater', 'packages' => array(),
            'lowMHz' => 1, 'highMHz' => 6000, 'noModes' => array(),
            'note' => 'M17 and FM need MMDVM firmware that has them. The radio sets the real frequency.'),
        'openmths' => array(
            'label' => 'OpenMT_HS hotspot board', 'help' => 'ADF7021 hotspot board with the OPENMT_HS firmware',
            'unit' => 'openmths-bridge.service', 'dir' => 'modem/openmths-bridge', 'program' => 'openmths_bridge', 'dropin' => 'openmths.conf', 'link' => 'openmths0',
            'stream' => 'BIT', 'serial' => true, 'baud' => 460800, 'bauds' => $bauds, 'board' => '', 'packages' => array(),
            'lowMHz' => 144, 'highMHz' => 950, 'noModes' => array('FM'),
            'note' => 'Run the RX frequency calibration afterwards (Settings, Calibration tab).'),
        'openmt' => array(
            'label' => 'OpenMT sample modem', 'help' => 'STM32 modem with the OPENMT_SAMPLE firmware, wired to a radio or a repeater',
            'unit' => 'openmt-bridge.service', 'dir' => 'modem/openmt-bridge', 'program' => 'openmt_bridge', 'dropin' => 'openmt.conf', 'link' => 'openmt0',
            'stream' => 'SAMPLE', 'serial' => true, 'baud' => 921600, 'bauds' => array(921600), 'board' => '', 'packages' => array(),
            'lowMHz' => 1, 'highMHz' => 6000, 'noModes' => array(),
            'note' => 'The radio sets the real frequency.'),
        'sx1255' => array(
            'label' => 'SX1255 radio shield', 'help' => 'OpenMT SX1255 radio on the header of the Pi (SPI and I2S)',
            'unit' => 'sx1255-bridge.service', 'dir' => 'modem/sx1255-openmt-bridge', 'program' => 'sx1255_bridge', 'dropin' => 'sx1255.conf', 'link' => 'sx1255',
            'stream' => 'SAMPLE', 'serial' => false, 'baud' => 0, 'bauds' => array(), 'board' => '', 'packages' => array('libasound2-dev'),
            'lowMHz' => 400, 'highMHz' => 510, 'noModes' => array(),
            'note' => 'Uses SPI and I2S. The Pi must be restarted when these were off.'),
        'hackrf' => array(
            'label' => 'HackRF One', 'help' => 'HackRF on USB',
            'unit' => 'hackrf-bridge.service', 'dir' => 'modem/hackrf-openmt-bridge', 'program' => 'bridge', 'dropin' => 'hackrf.conf', 'link' => 'hackrf-modem',
            'stream' => 'SAMPLE', 'serial' => false, 'baud' => 0, 'bauds' => array(), 'board' => '', 'packages' => array('libhackrf-dev'),
            'lowMHz' => 1, 'highMHz' => 6000, 'noModes' => array(),
            'note' => 'Half duplex. Use a filter and an amplifier suited to the band.')
    );
}

/*
 * suModes()
 *
 * Returns: the modes, module name => array(label, host unit/dir/program, gateway unit/dir/program, packages of the
 *   gateway, note).
 */
function suModes()
{
    $list = array();
    $text = array(
        'DMR'   => array('DMR', 'DMR', 'dmr', array('libssl-dev'), 'The gateway needs a DMR ID and the password of the network.'),
        'DSTAR' => array('D-STAR', 'DSTAR', 'dstar', array(), 'The gateway needs the ircDDBGateway program of G4KLX, installed separately.'),
        'P25'   => array('P25', 'P25', 'p25', array(), ''),
        'NXDN'  => array('NXDN', 'NXDN', 'nxdn', array(), ''),
        'YSF'   => array('YSF (System Fusion)', 'YSF', 'ysf', array(), ''),
        'M17'   => array('M17', 'm17', 'm17', array(), ''),
        'FM'    => array('FM repeater', 'FM', 'fm', array('libgsm1-dev'), 'The gateway (EchoLink) needs an account; see protocols/FM/gateway/README.txt.')
    );

    foreach ($text as $id => $t)
    {
        $list[$id] = array('label' => $t[0], 'note' => $t[4],
                           'host'    => array('unit' => $t[2] . '-host.service', 'dir' => 'protocols/' . $t[1], 'program' => $t[2] . '_host', 'packages' => array()),
                           'gateway' => array('unit' => $t[2] . '-gateway.service', 'dir' => 'protocols/' . $t[1] . '/gateway', 'program' => $t[2] . '_gateway', 'packages' => $t[3]));
    }
    return $list;
}

/*
 * suHostProgram()
 *
 * Returns: the modem host, described like the programs of suModes().
 */
function suHostProgram()
{
    return array('unit' => 'modem-host.service', 'dir' => 'modem', 'program' => 'Modem_Host', 'packages' => array());
}

/*
 * suPrograms()
 *
 * The programs a set of answers needs, in the order they are started.
 *
 * Parameters:
 *   $ans - Checked answers.
 *
 * Returns: list of arrays with unit, dir, program and packages.
 */
function suPrograms($ans)
{
    $modems = suModems();
    $modes  = suModes();
    $m      = $modems[$ans['modem']];
    $list   = array(array('unit' => $m['unit'], 'dir' => $m['dir'], 'program' => $m['program'], 'packages' => $m['packages']), suHostProgram());

    foreach ($ans['modes'] as $id)
        $list[] = $modes[$id]['host'];
    foreach ($ans['gateways'] as $id)
        $list[] = $modes[$id]['gateway'];
    return $list;
}

/*
 * suManagedUnits()
 *
 * Returns: every unit the wizard may install, enable or disable, in the order of starting.
 */
function suManagedUnits()
{
    $units = array();

    foreach (suModems() as $m)
        $units[$m['unit']] = true;
    $units['modem-host.service'] = true;
    foreach (suModes() as $m)
        $units[$m['host']['unit']] = true;
    foreach (suModes() as $m)
        $units[$m['gateway']['unit']] = true;
    return array_keys($units);
}

/*
 * suHz()
 *
 * Reads a frequency.  A number below 10000 (with up to 6 decimals) is in MHz, a whole number from 1000000 is in Hz.
 *
 * Returns: the frequency in Hz, or 0 when the text is not a frequency.
 */
function suHz($text)
{
    $text = trim(str_replace(',', '.', (string)$text));
    $text = preg_replace('/\s*mhz$/i', '', $text);

    if (preg_match('/^[0-9]{7,10}$/', $text))
        return (int)$text;
    if (preg_match('/^([0-9]{1,4})(?:\.([0-9]{1,6}))?$/', $text, $m))
        return (int)$m[1] * 1000000 + (int)str_pad($m[2] ?? '', 6, '0');
    return 0;
}

/*
 * suMHz()
 *
 * Returns: a frequency in Hz as text in MHz, with at least 3 decimals.
 */
function suMHz($hz)
{
    $text = sprintf('%d.%06d', intdiv((int)$hz, 1000000), (int)$hz % 1000000);
    return preg_replace('/(\.[0-9]{3}[0-9]*?)0+$/', '$1', $text);
}

/*
 * suIsHeaderPort()
 *
 * Returns: true for a serial port on the header of the Pi.
 */
function suIsHeaderPort($port)
{
    return preg_match('/^(ttyAMA0|ttyS0|serial0)$/', $port) === 1;
}

/*
 * suCheck()
 *
 * Checks a set of answers and brings it into the form the rest of this file uses.
 *
 * Parameters:
 *   $in  - Array of the answers, from a form or a file.
 *   $cur - Result of suCurrent(), to know whether a password of the DMR server is saved.
 *
 * Returns: array('ok' => true, 'ans' => answers, 'warnings' => texts) or array('ok' => false, 'error' => text,
 *   'field' => name of the wrong answer).
 */
function suCheck($in, $cur = null)
{
    $modems = suModems();
    $modes  = suModes();
    $a      = array();
    $warn   = array();
    $bad    = function ($field, $text) { return array('ok' => false, 'field' => $field, 'error' => $text); };
    $get    = function ($key) use ($in) { return isset($in[$key]) && is_scalar($in[$key]) ? trim((string)$in[$key]) : ''; };

    if (!is_array($in))
        return $bad('', 'The answers are missing.');

    /* the modem */
    $a['modem'] = $get('modem');
    if (!isset($modems[$a['modem']]))
        return $bad('modem', 'Choose the modem.');
    $m = $modems[$a['modem']];
    $a['port'] = '';
    $a['baud'] = 0;
    if ($m['serial'])
    {
        $a['port'] = preg_replace('#^/dev/#', '', $get('port'));
        if (!preg_match('/^(tty(AMA|S|USB|ACM)[0-9]{1,2}|serial[01])$/', $a['port']))
            return $bad('port', 'The serial port must be a name such as ttyAMA0, ttyUSB0 or ttyACM0.');
        $a['baud'] = (int)$get('baud');
        if (!in_array($a['baud'], $m['bauds'], true))
            return $bad('baud', 'The speed of this modem must be ' . implode(', ', $m['bauds']) . '.');
    }
    $a['resetPins']  = $m['serial'] && suIsHeaderPort($a['port']) && !empty($in['resetPins']);
    $a['useProfile'] = !empty($in['useProfile']);

    /* the radio */
    $a['mode'] = strtolower($get('mode'));
    if ($a['mode'] !== 'simplex' && $a['mode'] !== 'duplex')
        return $bad('mode', 'Choose simplex or duplex.');
    $names = array('rxFrequency' => 'receive', 'txFrequency' => 'transmit');
    foreach ($names as $key => $name)
    {
        if ($key === 'txFrequency' && $a['mode'] === 'simplex')
        {
            $a[$key] = $a['rxFrequency'];
            break;
        }
        $a[$key] = suHz($get($key));
        if ($a[$key] < $m['lowMHz'] * 1000000 || $a[$key] > $m['highMHz'] * 1000000)
            return $bad($key, "The $name frequency must be " . $m['lowMHz'] . ' to ' . $m['highMHz'] . ' MHz with this modem, for example 449.900.');
    }
    if ($a['mode'] === 'duplex' && $a['rxFrequency'] === $a['txFrequency'])
        return $bad('txFrequency', 'In duplex the receive and the transmit frequency must differ.');
    foreach (array_unique(array($a['rxFrequency'], $a['txFrequency'])) as $hz)
    {
        if (($hz >= 145800000 && $hz <= 146000000) || ($hz >= 435000000 && $hz <= 438000000))
            $warn[] = suMHz($hz) . ' MHz is in an amateur satellite segment. Please choose another frequency for a hotspot.';
    }

    /* the station */
    $a['callsign'] = strtoupper($get('callsign'));
    if (!preg_match('/^(?=.*[0-9])(?=.*[A-Z])[A-Z0-9]{3,8}$/', $a['callsign']) || $a['callsign'] === 'N0CALL')
        return $bad('callsign', 'Enter your callsign (3 to 8 letters and digits).');
    $a['title'] = $get('title') !== '' ? $get('title') : $a['callsign'] . ' OpenMT';
    if (strlen($a['title']) > 40 || preg_match('/[<>&"\x00-\x1f]/', $a['title']))
        return $bad('title', 'The title can have 40 characters, and not < > & or ".');
    foreach (array('location' => 20, 'description' => 19) as $key => $max)
    {
        $a[$key] = $get($key);
        if (strlen($a[$key]) > $max || preg_match('/[\x00-\x1f]/', $a[$key]))
            return $bad($key, "The $key can have $max characters.");
    }
    foreach (array('latitude' => 90, 'longitude' => 180) as $key => $max)
    {
        $t = $get($key) === '' ? '0' : str_replace(',', '.', $get($key));
        if (!preg_match('/^-?[0-9]{1,3}(\.[0-9]{1,8})?$/', $t) || abs((float)$t) > $max)
            return $bad($key, "The $key is in degrees, -$max to $max (south and west are negative).");
        $a[$key] = number_format((float)$t, 6, '.', '');
    }

    /* the modes */
    $a['modes'] = array();
    $a['gateways'] = array();
    foreach (array_keys($modes) as $id)
    {
        if (in_array($id, (array)($in['modes'] ?? array()), true))
            $a['modes'][] = $id;
        if (in_array($id, (array)($in['gateways'] ?? array()), true))
            $a['gateways'][] = $id;
    }
    if (count($a['modes']) === 0)
        return $bad('modes', 'Choose at least one mode.');
    foreach ($a['modes'] as $id)
    {
        if (in_array($id, $m['noModes'], true))
            return $bad('modes', $modes[$id]['label'] . ' does not work with the ' . $m['label'] . '.');
    }
    foreach ($a['gateways'] as $id)
    {
        if (!in_array($id, $a['modes'], true))
            return $bad('modes', 'The ' . $modes[$id]['label'] . ' gateway needs the ' . $modes[$id]['label'] . ' mode.');
    }

    /* DMR */
    $a['dmrId']     = $get('dmrId');
    $a['bmAddress'] = $get('bmAddress');
    $a['bmPass']    = isset($in['bmPass']) && is_string($in['bmPass']) ? $in['bmPass'] : '';       /* empty: not changed */
    if ($a['dmrId'] !== '' && !preg_match('/^[0-9]{1,9}$/', $a['dmrId']))
        return $bad('dmrId', 'A DMR ID is a number of 7 digits (or 9 with a suffix, 6 for a repeater).');
    if (in_array('DMR', $a['gateways'], true) && !preg_match('/^[1-9][0-9]{5,8}$/', $a['dmrId']))
        return $bad('dmrId', 'The DMR gateway needs your DMR ID (7 digits, 9 with a suffix, or 6 for a repeater).');
    if ($a['bmAddress'] !== '' && !preg_match('/^[A-Za-z0-9.-]{4,80}$/', $a['bmAddress']))
        return $bad('bmAddress', 'The address of the DMR server is a name or an IPv4 address.');
    if (strlen($a['bmPass']) > 60 || preg_match('/[\x00-\x1f]/', $a['bmPass']))
        return $bad('bmPass', 'The password of the DMR server can have 60 characters.');

    /* without this the gateway would keep signing in with the example password of the DMR host */
    if (in_array('DMR', $a['gateways'], true) && $a['bmPass'] === '' && $cur !== null && !$cur['hasBmPass'])
        return $bad('bmPass', 'The DMR gateway needs the hotspot password of your DMR network.');

    return array('ok' => true, 'ans' => $a, 'warnings' => $warn);
}

/* ---- the database */

/*
 * suRows()
 *
 * Returns: the rows of a query as arrays by column name; an empty array when it fails.
 */
function suRows($mysql, $sql)
{
    $rows = array();

    try
    {
        $res = mysqli_query($mysql, $sql);
        while ($res && ($r = mysqli_fetch_assoc($res)))
            $rows[] = $r;
    }
    catch (Throwable $e)
    {
        return array();
    }
    return $rows;
}

/*
 * suText()
 *
 * Returns: a value as an SQL text, quoted and escaped.
 */
function suText($mysql, $value)
{
    return "'" . mysqli_real_escape_string($mysql, (string)$value) . "'";
}

/*
 * suList()
 *
 * Returns: a list of values for IN (...).
 */
function suList($mysql, $values)
{
    $out = array();

    foreach ($values as $v)
        $out[] = suText($mysql, $v);
    return implode(', ', $out);
}

/*
 * suCurrent()
 *
 * Reads the present setup, in the form of the answers.
 *
 * Parameters:
 *   $mysql    - Open connection.
 *   $services - State of the services (unit => array(active, enabled)) when the caller can ask systemd itself; the page
 *               takes what the service manager wrote into the database.
 *
 * Returns: array with the keys of the answers, and:
 *   hasBmPass - a password of the DMR server is saved (the password itself is not returned),
 *   services  - unit => array(active, enabled) as the service manager saw them,
 *   profiles  - modem id => time its settings were saved.
 * "modem" is '' when no bridge has run yet.
 */
function suCurrent($mysql, $services = null)
{
    $v = array();
    foreach (suRows($mysql, "SELECT module, parameter, value FROM modem_host.config WHERE modem_name = '" . SU_MODEM . "'") as $r)
        $v[strtolower($r['module'] . '/' . $r['parameter'])] = $r['value'];
    $get = function ($key, $def = '') use ($v) { return $v[strtolower($key)] ?? $def; };

    $cur = array('modem' => '', 'services' => array(), 'profiles' => array());
    if ($services !== null)
        $cur['services'] = $services;
    else foreach (suRows($mysql, "SELECT unit, active, enabled FROM modem_host.services") as $r)
        $cur['services'][$r['unit']] = array('active' => $r['active'], 'enabled' => $r['enabled']);
    foreach (suModems() as $id => $m)
    {
        /* the bridge writes its port; one that was set up and has not run yet is at least enabled */
        $link = $get('config/bridgePort');
        if ($link !== $m['link'] && !($link === '' && ($cur['services'][$m['unit']]['enabled'] ?? '') === 'enabled'))
            continue;
        if ($m['board'] === '' || $m['board'] === ($get('config/board') === 'hotspot' ? 'hotspot' : 'repeater'))
            $cur['modem'] = $id;
    }
    $cur['port'] = $get('config/port', 'ttyAMA0');
    $cur['baud'] = (int)$get('config/baud', '0');
    $cur['mode'] = $get('config/mode') === 'duplex' ? 'duplex' : 'simplex';
    $cur['rxFrequency'] = (int)$get('config/rxFrequency', '449900000');
    $cur['txFrequency'] = (int)$get('config/txFrequency', '449900000');
    foreach (array('callsign', 'title', 'location', 'description', 'latitude', 'longitude') as $key)
        $cur[$key] = $get('main/' . $key);
    $cur['title'] = htmlspecialchars_decode($cur['title']);
    $cur['dmrId'] = $get('DMR/ID');
    if ($cur['dmrId'] === '1')
        $cur['dmrId'] = '';                 /* the default of the DMR host */
    $cur['bmAddress'] = $get('DMR/BM_Address');
    $cur['hasBmPass'] = $get('DMR/BM_Pass') !== '' && $get('DMR/BM_Pass') !== 'pass123';

    $on = function ($unit) use ($cur)
    {
        $s = $cur['services'][$unit] ?? array('active' => '', 'enabled' => '');
        return $s['enabled'] === 'enabled' || $s['active'] === 'active';
    };
    $cur['modes'] = array();
    $cur['gateways'] = array();
    foreach (suModes() as $id => $m)
    {
        if ($on($m['host']['unit']))
            $cur['modes'][] = $id;
        if ($on($m['gateway']['unit']))
            $cur['gateways'][] = $id;
    }
    foreach (suRows($mysql, "SELECT profile, saved FROM modem_host.setup_profiles") as $r)
        $cur['profiles'][$r['profile']] = $r['saved'];
    return $cur;
}

/*
 * suModemRows()
 *
 * The saved settings that belong to the present modem: its own section without the station's settings, and the
 * levels, filters and calibration of the modes.
 *
 * Returns: rows with module, parameter, display_type and value.
 */
function suModemRows($mysql)
{
    return suRows($mysql, "SELECT module, parameter, display_type, value FROM modem_host.config WHERE modem_name = '" . SU_MODEM . "' AND " .
                          "((module = 'config' AND parameter NOT IN (" . suList($mysql, array_merge(SU_KEEP, SU_PUBLISHED)) . ")) OR " .
                          "(module NOT IN ('config', 'main') AND parameter IN (" . suList($mysql, SU_MODE_PARAMS) . "))) ORDER BY id");
}

/*
 * suSet()
 *
 * Writes one setting.  The display type is only used for a new row.
 *
 * Returns: nothing; a failed statement throws an exception.
 */
function suSet($mysql, $module, $parameter, $value, $display)
{
    $where = "module = " . suText($mysql, $module) . " AND parameter = " . suText($mysql, $parameter);

    if (count(suRows($mysql, "SELECT id FROM modem_host.config WHERE $where")) > 0)
        suRun($mysql, "UPDATE modem_host.config SET value = " . suText($mysql, $value) . ", modem_name = '" . SU_MODEM . "' WHERE $where");
    else
        suRun($mysql, "INSERT INTO modem_host.config (modem_name, module, parameter, display_type, value) VALUES ('" . SU_MODEM . "', " .
                      suText($mysql, $module) . ", " . suText($mysql, $parameter) . ", " . suText($mysql, $display) . ", " . suText($mysql, $value) . ")");
}

/*
 * suRun()
 *
 * Runs a statement that must succeed.
 */
function suRun($mysql, $sql)
{
    if (!mysqli_query($mysql, $sql))
        throw new RuntimeException('database error: ' . mysqli_error($mysql));
}

/*
 * suSave()
 *
 * Writes the answers into the database.  When the modem changes, the settings of the old one are first kept in
 * modem_host.setup_profiles and then removed: a bridge and a host never change a saved value, so the serial speed,
 * the levels and the inversions of the old modem would otherwise stay in use.  The new bridge and the hosts create
 * what is missing with their own defaults when they start.
 *
 * Parameters:
 *   $mysql - Open connection.
 *   $ans   - Checked answers.
 *   $cur   - Result of suCurrent().
 *
 * Returns: list of texts that say what was done.
 */
function suSave($mysql, $ans, $cur)
{
    $modems = suModems();
    $m      = $modems[$ans['modem']];
    $did    = array();

    if ($cur['modem'] !== $ans['modem'])
    {
        if ($cur['modem'] !== '')
        {
            $data = json_encode(suModemRows($mysql), JSON_UNESCAPED_SLASHES | JSON_INVALID_UTF8_SUBSTITUTE);
            suRun($mysql, "REPLACE INTO modem_host.setup_profiles (profile, saved, data) VALUES (" . suText($mysql, $cur['modem']) . ", NOW(), " . suText($mysql, $data) . ")");
            $did[] = 'Kept the settings of the ' . $modems[$cur['modem']]['label'] . '.';
        }
        suRun($mysql, "DELETE FROM modem_host.config WHERE module = 'config' AND parameter NOT IN (" . suList($mysql, SU_KEEP) . ")");
        /* fm_host writes all of its settings again when FM/txLevel is missing, so its two levels are reset and not removed */
        suRun($mysql, "UPDATE modem_host.config SET value = '50' WHERE module = 'FM' AND parameter IN ('rxLevel', 'txLevel')");
        suRun($mysql, "DELETE FROM modem_host.config WHERE module NOT IN ('config', 'main') AND parameter IN (" . suList($mysql, SU_MODE_PARAMS) . ") " .
                      "AND NOT (module = 'FM' AND parameter IN ('rxLevel', 'txLevel'))");
        $did[] = $cur['modem'] !== '' ? 'Removed the levels, filters and port settings of the old modem.' : 'Removed the example settings of the installation.';

        $saved = suRows($mysql, "SELECT data FROM modem_host.setup_profiles WHERE profile = " . suText($mysql, $ans['modem']));
        $rows  = $ans['useProfile'] && count($saved) > 0 ? json_decode($saved[0]['data'], true) : null;
        if (is_array($rows))
        {
            foreach ($rows as $r)
                suSet($mysql, $r['module'], $r['parameter'], $r['value'], $r['display_type']);
            $did[] = 'Put back the settings the ' . $m['label'] . ' had before (' . count($rows) . ').';
        }
    }
    else
        suRun($mysql, "DELETE FROM modem_host.config WHERE module = 'config' AND parameter IN (" . suList($mysql, SU_PUBLISHED) . ")");

    if ($m['serial'])
    {
        suSet($mysql, 'config', 'port', $ans['port'], 'none');
        suSet($mysql, 'config', 'baud', $ans['baud'], 'none');
    }
    if ($m['board'] !== '')
        suSet($mysql, 'config', 'board', $m['board'], 'select:hotspot,repeater');
    suSet($mysql, 'config', 'mode', $ans['mode'], 'none');
    suSet($mysql, 'config', 'rxFrequency', $ans['rxFrequency'], 'input');
    suSet($mysql, 'config', 'txFrequency', $ans['txFrequency'], 'input');

    foreach (array('callsign', 'title', 'location', 'description', 'latitude', 'longitude') as $key)
        suSet($mysql, 'main', $key, $ans[$key], 'none');
    if (in_array('DMR', $ans['modes'], true) && $ans['dmrId'] !== '')
        suSet($mysql, 'DMR', 'ID', $ans['dmrId'], 'input');
    if (in_array('DMR', $ans['gateways'], true))
    {
        if ($ans['bmAddress'] !== '')
            suSet($mysql, 'DMR', 'BM_Address', $ans['bmAddress'], 'input');
        if ($ans['bmPass'] !== '')
            suSet($mysql, 'DMR', 'BM_Pass', $ans['bmPass'], 'input');
    }
    if (in_array('DSTAR', $ans['modes'], true))
    {
        /* the D-STAR gateway has a callsign of its own; one that was chosen by hand stays */
        $old = suRows($mysql, "SELECT value FROM modem_host.config WHERE module = 'DSTAR' AND parameter = 'callsign'");
        if (count($old) === 0 || in_array($old[0]['value'], array('', 'N0CALL', $cur['callsign']), true))
            suSet($mysql, 'DSTAR', 'callsign', $ans['callsign'], 'input');
    }
    $did[] = 'Saved the settings.';
    return $did;
}

/* ---- the boot files of the Pi */

/*
 * suBootLines()
 *
 * Which lines config.txt must have, and which it must not have, for a modem.
 *
 * Parameters:
 *   $ans   - Checked answers.
 *   $model - Name of the computer ("Raspberry Pi 5 ...").
 *
 * Returns: array(wanted lines, patterns of unwanted lines).
 */
function suBootLines($ans, $model)
{
    $i2s  = array('/^dtparam=i2s(=on)?$/', '/^dtoverlay=genericstereoaudiocodec$/');
    $pins = array('/^gpio=20=op,dl$/', '/^gpio=21=op,dh$/');

    if ($ans['modem'] === 'sx1255')       /* I2S uses the pins 20 and 21; the bridge expects the codec to be the first sound card */
        return array(array('dtparam=spi=on', 'dtparam=i2s=on', 'dtoverlay=genericstereoaudiocodec'), array_merge($pins, array('/^dtparam=audio=on$/')));
    if (!suIsHeaderPort($ans['port']))
        return array(array(), $i2s);
    $want = strpos($model, 'Raspberry Pi 5') !== false ? array('dtparam=uart0=on') : array('enable_uart=1', 'dtoverlay=miniuart-bt');
    if ($ans['resetPins'])
        return array(array_merge($want, array('gpio=20=op,dl', 'gpio=21=op,dh')), $i2s);
    return array($want, array_merge($i2s, $pins));
}

/*
 * suBootEdit()
 *
 * Changes the text of config.txt.  Unwanted lines are not removed but turned into remarks ("#openmt-setup: ..."), and
 * such a remark becomes a line again when it is wanted later.
 *
 * Parameters:
 *   $text - The file.
 *   $want - Lines it must have.
 *   $not  - Patterns of lines it must not have.
 *
 * Returns: array(new text, list of changes).
 */
function suBootEdit($text, $want, $not)
{
    $lines   = explode("\n", str_replace("\r", '', rtrim($text)));
    $all     = true;            /* the line counts for every model: before the first [section] or in [all] */
    $have    = array();
    $changes = array();

    foreach ($lines as $i => $line)
    {
        $t = trim($line);
        if (preg_match('/^\[(.*)\]$/', $t, $m))
            $all = strtolower($m[1]) === 'all';
        foreach ($not as $pattern)
        {
            if (preg_match($pattern, $t))
            {
                $lines[$i] = '#openmt-setup: ' . $t;
                $changes[] = 'off: ' . $t;
            }
        }
        if ($all && in_array($t, $want, true))
            $have[$t] = true;
        if ($all && strpos($t, '#openmt-setup: ') === 0 && in_array(substr($t, 15), $want, true) && !isset($have[substr($t, 15)]))
        {
            $lines[$i] = substr($t, 15);
            $have[substr($t, 15)] = true;
            $changes[] = 'on: ' . substr($t, 15);
        }
        /* a line that was only switched off because of the SX1255 */
        if ($t === '#openmt-setup: dtparam=audio=on' && !in_array('/^dtparam=audio=on$/', $not, true))
        {
            $lines[$i] = 'dtparam=audio=on';
            $changes[] = 'on: dtparam=audio=on';
        }
    }
    $add = array_values(array_filter($want, function ($w) use ($have) { return !isset($have[$w]); }));
    if (count($add) > 0)
    {
        if (!$all)
        {
            $lines[] = '';
            $lines[] = '[all]';
        }
        $lines[] = '# added by openmt-setup';
        foreach ($add as $w)
        {
            $lines[] = $w;
            $changes[] = 'on: ' . $w;
        }
    }
    return array(implode("\n", $lines) . "\n", $changes);
}

/*
 * suCmdlineEdit()
 *
 * Takes the login console off the serial port of the header, where a modem is.
 *
 * Returns: the new text of cmdline.txt.
 */
function suCmdlineEdit($text)
{
    $words = preg_split('/\s+/', trim($text));
    $words = array_filter($words, function ($w) { return !preg_match('/^console=(serial0|ttyAMA0|ttyS0)(,.*)?$/', $w); });
    return implode(' ', $words) . "\n";
}

/* ---- what is going to happen */

/*
 * suPlan()
 *
 * Says in words what applying the answers will do.
 *
 * Parameters:
 *   $ans   - Checked answers.
 *   $cur   - Result of suCurrent().
 *   $facts - What the root program found on the computer (see suFacts() in tools/setup/setup.php).
 *
 * Returns: array('steps' => texts, 'reboot' => true when the Pi must be restarted).
 */
function suPlan($ans, $cur, $facts)
{
    $modems = suModems();
    $modes  = suModes();
    $m      = $modems[$ans['modem']];
    $steps  = array();
    $change = $cur['modem'] !== $ans['modem'];

    if ($cur['modem'] === '')
        $steps[] = 'Set up the ' . $m['label'] . ($m['serial'] ? ' on ' . $ans['port'] . ' at ' . $ans['baud'] . ' baud.' : '.');
    else if ($change)
    {
        $steps[] = 'Change the modem from ' . $modems[$cur['modem']]['label'] . ' to ' . $m['label'] . ($m['serial'] ? ' on ' . $ans['port'] . ' at ' . $ans['baud'] . ' baud.' : '.');
        $steps[] = 'Keep the settings of the old modem, so that you can go back to it later.';
        $steps[] = $ans['useProfile'] && isset($cur['profiles'][$ans['modem']])
                 ? 'Put back the levels and options this modem had when it was used last (' . $cur['profiles'][$ans['modem']] . ').'
                 : 'Start with the default levels and options of the new modem.';
    }
    else if ($m['serial'] && ($cur['port'] !== $ans['port'] || $cur['baud'] !== $ans['baud']))
        $steps[] = 'Use ' . $ans['port'] . ' at ' . $ans['baud'] . ' baud.';

    $steps[] = $ans['mode'] === 'simplex' ? 'Simplex on ' . suMHz($ans['rxFrequency']) . ' MHz.'
             : 'Duplex: receive on ' . suMHz($ans['rxFrequency']) . ' MHz, transmit on ' . suMHz($ans['txFrequency']) . ' MHz.';
    $steps[] = 'Station ' . $ans['callsign'] . ', title "' . $ans['title'] . '".';

    $build = array();
    foreach (suPrograms($ans) as $p)
    {
        if (empty($facts['built'][$p['unit']]))
            $build[] = $p['program'];
    }
    if (count($build) > 0)
        $steps[] = 'Compile ' . implode(', ', $build) . ' (this can take several minutes on a Pi).';

    $names = array();
    foreach ($ans['modes'] as $id)
        $names[] = $modes[$id]['label'] . (in_array($id, $ans['gateways'], true) ? ' with gateway' : '');
    $steps[] = 'Start now and at every boot: ' . $m['label'] . ' bridge, modem host, ' . implode(', ', $names) . '.';

    $off = array();
    $use = array_map(function ($p) { return $p['unit']; }, suPrograms($ans));
    foreach (suManagedUnits() as $unit)
    {
        $s = $cur['services'][$unit] ?? array('active' => '', 'enabled' => '');
        if (!in_array($unit, $use, true) && ($s['enabled'] === 'enabled' || $s['active'] === 'active'))
            $off[] = str_replace('.service', '', $unit);
    }
    if (count($off) > 0)
        $steps[] = 'Stop, and no longer start at boot: ' . implode(', ', $off) . '.';

    $reboot = false;
    if (isset($facts['bootText']))
    {
        list($want, $not) = suBootLines($ans, $facts['model'] ?? '');
        list(, $boot) = suBootEdit($facts['bootText'], $want, $not);
        if (suIsHeaderPort($ans['port']) && !empty($facts['serialConsole']))
            $boot[] = 'off: login console on the serial port';
        if (count($boot) > 0)
        {
            $steps[] = 'Change the boot settings of the Pi (' . implode('; ', $boot) . ').';
            $steps[] = 'The Pi must be restarted at the end.';
            $reboot = true;
        }
    }
    return array('steps' => $steps, 'reboot' => $reboot);
}
?>
