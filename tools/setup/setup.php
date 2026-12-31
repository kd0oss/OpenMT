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
 * OpenMT setup wizard, the part that runs as root.
 *
 *     sudo php setup.php                 ask the questions here and carry them out
 *     php setup.php --status             show the present setup
 *     sudo php setup.php --detect        look for a modem
 *     sudo php setup.php --undo          put back the setup that was there before the last change
 *     sudo php setup.php --answers FILE [--yes] [--dry-run]     take the answers from a JSON file
 *     sudo php setup.php --base          install the database, the dashboard and the root services
 *     php setup.php --daemon             carry out what the web page asks for (openmt-setup.service)
 *
 * The questions are in wizard.php, the first installation is in base.php.
 *
 * The web page (dashboard/www/setup.html) has no rights over systemd, the boot files or the compiler.  It only stores
 * its answers in modem_host.setup_runs; this program takes them from there, checks them again with suCheck() and does
 * the work.  Programs are started directly, never through a shell, and only with names from the lists in
 * dashboard/www/setupPlan.php.
 *
 * What is needed is compiled before anything is stopped, so a failed build leaves the running setup alone.  Before the
 * first change the settings, the state of the services and the boot files are kept in /var/lib/openmt for --undo.
 *
 * For tests: --fs DIR (put DIR before /etc, /boot, /proc, /sys, /var/lib and /var/www), --systemctl PATH, --once.
 */

if (PHP_SAPI !== 'cli')
{
    http_response_code(403);
    exit;
}

set_time_limit(0);

const ST_LOG_LIMIT = 200000;    /* longest log kept, in bytes */
const ST_EXPIRE_S  = 120;       /* a request not taken up within this time is marked expired */
const ST_BUILD_S   = 3600;      /* longest time for one program: a Pi 2 is slow */
const ST_START_S   = 14;        /* seconds the services get to come up: a host that is too early is started again after 5 */
const ST_WATCH_S   = 8;         /* seconds in which none of them may stop after that */

$root      = dirname(__DIR__, 2);
$fs        = '';
$systemctl = 'systemctl';
$mysql     = false;
$say       = function ($text) { echo $text, "\n"; };
$beat      = function () { };

require_once $root . '/dashboard/www/setupPlan.php';
require_once $root . '/dashboard/www/configBackup.php';

/* ---- helpers */

/*
 * stIni()
 *
 * Returns: a value of the [database] section of /etc/openmt.ini, or $def.
 */
function stIni($key, $def)
{
    global $fs;
    $file = getenv('OPENMT_INI') ?: $fs . '/etc/openmt.ini';
    $in   = false;

    foreach (is_readable($file) ? file($file) : array() as $line)
    {
        if (preg_match('/^\s*\[(.*?)\]/', $line, $m))
            $in = strtolower($m[1]) === 'database';
        else if ($in && preg_match('/^\s*' . $key . '\s*=(.*)$/i', $line, $m))
            return trim($m[1]);
    }
    return $def;
}

/*
 * stConnect()
 *
 * Returns: an open connection with the settings of /etc/openmt.ini, or false.
 */
function stConnect()
{
    try
    {
        $db = @mysqli_connect(stIni('host', 'localhost'), 'openmt', stIni('passwd', ''));
        /* a new server can let any name in as an anonymous user, which has no rights */
        $who = $db ? suRows($db, 'SELECT CURRENT_USER() AS u') : array();
        return count($who) > 0 && strpos($who[0]['u'], 'openmt@') === 0 ? $db : false;
    }
    catch (Throwable $e)
    {
        return false;
    }
}

/*
 * stRun()
 *
 * Runs a program without a shell.
 *
 * Parameters:
 *   $args  - Program and arguments.
 *   $limit - Longest time in seconds.
 *   $show  - true: its output goes to the log line by line.
 *   $input - Text for its standard input.
 *   $env   - Environment, or null for the present one.
 *
 * Returns: array(exit status, output); the status is -1 when it could not be started and 124 when it took too long.
 */
function stRun($args, $limit = 60, $show = false, $input = '', $env = null)
{
    global $say, $beat;
    $out  = '';
    $line = '';
    $stop = false;
    $proc = @proc_open($args, array(0 => array('pipe', 'r'), 1 => array('pipe', 'w'), 2 => array('redirect', 1)), $pipes, null, $env);

    if (!is_resource($proc))
        return array(-1, '');
    if ($input !== '')
        fwrite($pipes[0], $input);
    fclose($pipes[0]);
    stream_set_blocking($pipes[1], false);
    $start = time();
    $exit  = -1;
    while (true)
    {
        $read = array($pipes[1]);
        $w = null;
        $e = null;
        @stream_select($read, $w, $e, 1);
        $chunk = (string)stream_get_contents($pipes[1]);
        $st    = proc_get_status($proc);
        if (!$st['running'])
        {
            $exit = $st['exitcode'];
            $chunk .= (string)stream_get_contents($pipes[1]);
        }
        $out .= $chunk;
        if (strlen($out) > ST_LOG_LIMIT)
            $out = substr($out, -ST_LOG_LIMIT);
        $line .= $chunk;
        while ($show && ($n = strpos($line, "\n")) !== false)
        {
            $say('  ' . preg_replace('/^.*\r/s', '', rtrim(substr($line, 0, $n))));        /* progress texts end with a return */
            $line = substr($line, $n + 1);
        }
        $beat();
        if (!$st['running'])
            break;
        if (time() - $start > $limit)
        {
            proc_terminate($proc, 9);
            $stop = true;
            break;
        }
        if ($chunk === '')
            usleep(50000);
    }
    if ($show && trim($line) !== '')
        $say('  ' . rtrim($line));
    fclose($pipes[1]);
    proc_close($proc);
    return array($stop ? 124 : $exit, $out);
}

/*
 * stCtl()
 *
 * Returns: array(exit status, trimmed output) of systemctl.
 */
function stCtl(...$args)
{
    global $systemctl;
    $r = stRun(array_merge(array($systemctl), $args), 120);
    return array($r[0], trim($r[1]));
}

/*
 * stActive()
 *
 * Returns: true when a unit runs or is being started.
 */
function stActive($unit)
{
    return in_array(stCtl('is-active', $unit)[1], array('active', 'activating', 'reloading'), true);
}

/*
 * stOwner()
 *
 * Returns: the name of the user the project belongs to; the programs are compiled and run with it.
 */
function stOwner()
{
    global $root;
    $u = posix_getpwuid(fileowner($root));
    return $u ? $u['name'] : 'root';
}

/*
 * stAsOwner()
 *
 * Returns: the arguments that run a program as the owner of the project.
 */
function stAsOwner($args)
{
    $owner = stOwner();
    return $owner === 'root' ? $args : array_merge(array('runuser', '-u', $owner, '--'), $args);
}

/*
 * stWrite()
 *
 * Writes a system file: a new file first, which then takes the place of the old one.
 */
function stWrite($path, $text, $mode = 0644)
{
    @mkdir(dirname($path), 0755, true);
    $new = $path . '.openmt-new';
    if (@file_put_contents($new, $text) !== strlen($text) || !chmod($new, $mode))
        throw new RuntimeException("could not write $path");
    /* the boot partition is FAT: the text must be on the card before the old file is replaced */
    if (function_exists('fsync') && ($h = fopen($new, 'r+')))
    {
        fsync($h);
        fclose($h);
    }
    if (!rename($new, $path))
        throw new RuntimeException("could not write $path");
}

/*
 * stBootFile()
 *
 * Returns: the path of config.txt or cmdline.txt, or '' when this is not a Pi.
 */
function stBootFile($name)
{
    global $fs;
    foreach (array('/boot/firmware/', '/boot/') as $dir)
    {
        if (is_file($fs . $dir . $name))
            return $fs . $dir . $name;
    }
    return '';
}

/*
 * suFacts()
 *
 * What only this program can see of the computer.  The worker stores it for the web page.
 *
 * Returns: array(root, owner, model, ports, hackrf, soundCards, serialConsole, bootText, built, undo).
 */
function suFacts()
{
    global $root, $fs;
    $f = array('root' => $root, 'owner' => stOwner(), 'ports' => array(), 'hackrf' => false, 'built' => array());

    $f['model'] = trim((string)@file_get_contents($fs . '/proc/device-tree/model'), "\0 \n");
    foreach (array('ttyAMA[0-9]*', 'ttyS0', 'ttyUSB[0-9]*', 'ttyACM[0-9]*') as $p)
    {
        foreach (glob('/dev/' . $p) ?: array() as $dev)
        {
            $name = basename($dev);
            /* ttyAMA10 is the debug port of the Pi 5; ttyS0 of a PC is usually nothing */
            if ($name === 'ttyAMA10' || ($name === 'ttyS0' && !(is_link('/dev/serial0') && basename(readlink('/dev/serial0')) === 'ttyS0')))
                continue;
            $f['ports'][] = $name;
        }
    }
    foreach (glob($fs . '/sys/bus/usb/devices/*/idVendor') ?: array() as $v)
    {
        $id = trim((string)@file_get_contents($v)) . ':' . trim((string)@file_get_contents(dirname($v) . '/idProduct'));
        if (in_array($id, array('1d50:6089', '1d50:604b', '1d50:cc15'), true))
            $f['hackrf'] = true;
    }
    $f['soundCards'] = trim((string)@file_get_contents($fs . '/proc/asound/cards'));
    $f['serialConsole'] = false;
    if (($c = stBootFile('cmdline.txt')) !== '' && is_readable($c))
        $f['serialConsole'] = trim(suCmdlineEdit((string)file_get_contents($c))) !== preg_replace('/\s+/', ' ', trim((string)file_get_contents($c)));
    if (($c = stBootFile('config.txt')) !== '' && is_readable($c))
        $f['bootText'] = (string)file_get_contents($c);

    $all = array(suHostProgram());
    foreach (suModems() as $m)
        $all[] = $m;
    foreach (suModes() as $m)
    {
        $all[] = $m['host'];
        $all[] = $m['gateway'];
    }
    foreach ($all as $p)
        $f['built'][$p['unit']] = is_executable("$root/{$p['dir']}/build/{$p['program']}");
    $f['undo'] = '';
    $u = @json_decode((string)@file_get_contents($fs . '/var/lib/openmt/setup-undo.json'), true);
    if (is_array($u))
        $f['undo'] = $u['time'] . ', ' . ($u['label'] !== '' ? $u['label'] : 'no modem');
    return $f;
}

/*
 * stLock()
 *
 * Lets only one setup work at a time: the web page and the command line must not get in each other's way.  The lock
 * ends with the connection.
 */
function stLock()
{
    global $mysql;
    $r = suRows($mysql, "SELECT GET_LOCK('openmt_setup', 2) AS ok");

    if (count($r) === 0 || (int)$r[0]['ok'] !== 1)
        throw new RuntimeException('Another setup is running (web page or command line). Wait until it has finished.');
}

/* ---- looking for a modem */

/*
 * stAsk()
 *
 * Sends a question to a serial port and collects what comes back.
 *
 * Parameters:
 *   $h    - The open port, not blocking.
 *   $send - Bytes to send.
 *   $ms   - Time to wait.
 *
 * Returns: the bytes received.
 */
function stAsk($h, $send, $ms)
{
    $got = '';
    $end = microtime(true) + $ms / 1000.0;

    fwrite($h, $send);
    fflush($h);
    while (microtime(true) < $end)
    {
        $chunk = fread($h, 512);
        if ($chunk !== false && $chunk !== '')
            $got .= $chunk;
        else
            usleep(5000);
    }
    return $got;
}

/*
 * stName()
 *
 * Finds the answer to a version request in received bytes.
 *
 * Parameters:
 *   $got  - The bytes.
 *   $mark - Start byte of the frame.
 *   $type - Type byte.
 *   $skip - Bytes before the text (4: a protocol number follows the type).
 *
 * Returns: the text, or '' when there is none.
 */
function stName($got, $mark, $type, $skip)
{
    for ($i = 0; ($i = strpos($got, chr($mark), $i)) !== false; $i++)
    {
        $len = strlen($got) > $i + 2 ? ord($got[$i + 1]) : 0;
        if ($len > $skip + 2 && strlen($got) >= $i + $len && ord($got[$i + 2]) === $type)
        {
            $text = rtrim(substr($got, $i + $skip, $len - $skip), "\0");
            if (preg_match('/^[\x20-\x7e]{3,}$/', $text))
                return $text;
        }
    }
    return '';
}

/*
 * stProbePort()
 *
 * Asks for the firmware version at each speed, in the three languages.
 *
 * Returns: array(port, baud, modem, text), or null when nothing answered.
 */
function stProbePort($port)
{
    global $beat;

    foreach (array(115200, 460800, 921600, 230400) as $baud)
    {
        $beat();
        $set = stRun(array('stty', '-F', '/dev/' . $port, (string)$baud, 'raw', '-echo', 'cs8', '-parenb', '-cstopb', '-crtscts', 'clocal', '-hupcl', 'min', '0', 'time', '0'), 5);
        if ($set[0] !== 0)
            return null;
        $h = @fopen('/dev/' . $port, 'r+b');
        if (!$h)
            return null;
        stream_set_blocking($h, false);
        stream_set_write_buffer($h, 0);
        for ($try = 0; $try < 2; $try++)
        {
            $text = stName(stAsk($h, "\xE0\x03\x00", 300), 0xE0, 0x00, 4);
            if ($text !== '')
            {
                fclose($h);
                $hs = preg_match('/MMDVM_HS|ZUM|Nano|D2RG|SkyBridge|LS_USB|EuroNode|OpenGD77|hotspot/i', $text);
                return array('port' => $port, 'baud' => $baud, 'modem' => $hs ? 'mmdvm_hs' : 'mmdvm', 'text' => $text);
            }
            $text = stName(stAsk($h, "\x61\x03\x00", 250), 0x61, 0x00, 4);
            if ($text !== '')
            {
                fclose($h);
                return array('port' => $port, 'baud' => $baud, 'modem' => 'openmths', 'text' => $text);
            }
            /* 0xD0 starts a measurement on the OPENMT_HS firmware, so it is sent only after that one did not answer */
            $text = stName(stAsk($h, "\x61\x03\xD0", 250), 0x61, 0xC0, 3);
            if ($text !== '')
            {
                fclose($h);
                return array('port' => $port, 'baud' => $baud, 'modem' => 'openmt', 'text' => $text);
            }
        }
        fclose($h);
    }
    return null;
}

/*
 * stDetect()
 *
 * Looks for a modem on every serial port and on USB.  The running bridge holds its port, so the services are stopped
 * for the time of the search and started again.
 *
 * Returns: list of array(port, baud, modem, text).
 */
function stDetect()
{
    global $say;
    $facts = suFacts();
    $found = array();
    stLock();
    $was   = array_values(array_filter(stAllUnits(), 'stActive'));

    if (count($was) > 0)
        $say('Stopping ' . count($was) . ' service(s) for the search.');
    try
    {
        foreach (array_reverse($was) as $u)
            stCtl('stop', $u);
        foreach ($facts['ports'] as $port)
        {
            $say("Looking at $port ...");
            $r = stProbePort($port);
            if ($r)
            {
                $found[] = $r;
                $say('  ' . suModems()[$r['modem']]['label'] . ' at ' . $r['baud'] . ' baud: ' . $r['text']);
            }
        }
        if ($facts['hackrf'])
        {
            $found[] = array('port' => '', 'baud' => 0, 'modem' => 'hackrf', 'text' => 'HackRF on USB');
            $say('HackRF found on USB.');
        }
        if (stripos($facts['soundCards'], 'GenericStereoAudio') !== false)
        {
            $found[] = array('port' => '', 'baud' => 0, 'modem' => 'sx1255', 'text' => 'I2S sound card of the SX1255 shield is set up');
            $say('The I2S sound card of the SX1255 shield is set up.');
        }
    }
    finally
    {
        if (count($was) > 0)
            $say('Starting the services again.');
        foreach ($was as $u)
            stCtl('start', $u);
    }
    if (count($found) === 0)
    {
        $say('No modem answered.');
        if ($facts['serialConsole'])
            $say('The login console uses the serial port of the header, so a modem there cannot be seen yet. Choose it by hand.');
    }
    return $found;
}

/* ---- carrying out */

/*
 * stAllUnits()
 *
 * Returns: every unit of the services table and of the wizard, in the order of starting.
 */
function stAllUnits()
{
    global $mysql;
    $units = array();

    foreach ($mysql ? suRows($mysql, "SELECT unit FROM modem_host.services ORDER BY sort_order, unit") : array() as $r)
    {
        if (preg_match('/^[A-Za-z0-9_.@-]+\.service$/', $r['unit']))
            $units[$r['unit']] = true;
    }
    foreach (suManagedUnits() as $u)
        $units[$u] = true;
    return array_keys($units);
}

/*
 * stPackages()
 *
 * Installs the Debian packages that are missing.
 */
function stPackages($names)
{
    global $say;
    $missing = array();

    foreach (array_unique($names) as $p)
    {
        if (strpos(stRun(array('dpkg-query', '-W', '-f', '${Status}', $p))[1], 'install ok installed') === false)
            $missing[] = $p;
    }
    if (count($missing) === 0)
        return;
    $say('Installing ' . implode(', ', $missing) . '.');
    $env = array_merge(getenv(), array('DEBIAN_FRONTEND' => 'noninteractive'));
    $cmd = array_merge(array('apt-get', 'install', '-y', '--no-install-recommends'), $missing);
    if (stRun($cmd, 1800, true, '', $env)[0] !== 0)
    {
        stRun(array('apt-get', 'update'), 600, true, '', $env);
        if (stRun($cmd, 1800, true, '', $env)[0] !== 0)
            throw new RuntimeException('could not install ' . implode(', ', $missing));
    }
}

/*
 * stBuild()
 *
 * Compiles a program of the project, as the owner of the project.
 *
 * Parameters:
 *   $p     - Array with dir and program.
 *   $force - true: also when it is there already.
 */
function stBuild($p, $force = false)
{
    global $root, $say;
    $dir   = "$root/{$p['dir']}";
    $build = "$dir/build";
    $file  = "$build/{$p['program']}";

    if (is_executable($file) && !$force)
        return;
    $say("Compiling {$p['program']} ...");
    if (is_dir($build) && !is_link($build) && stOwner() !== 'root')
        stRun(array('chown', '-R', '--no-dereference', stOwner(), $build));       /* left from a "sudo make" */
    $r = stRun(stAsOwner(array('cmake', '-S', $dir, '-B', $build)), 300);
    if ($r[0] === 0)
        $r = stRun(stAsOwner(array('cmake', '--build', $build, '--', '-j2')), ST_BUILD_S);
    if ($r[0] !== 0 || !is_executable($file))
    {
        foreach (array_slice(explode("\n", trim($r[1])), -25) as $line)
            $say('  ' . $line);
        throw new RuntimeException("could not compile {$p['program']}");
    }
}

/*
 * stUnitText()
 *
 * Returns: a service file of the project with the real folder and user in it.
 */
function stUnitText($file)
{
    global $root;
    $text = @file_get_contents($file);

    if ($text === false)
        throw new RuntimeException("$file is missing");
    $text = str_replace('/home/pi/OpenMT', $root, $text);
    return preg_replace('/^User=pi$/m', 'User=' . stOwner(), $text);
}

/*
 * stInstallUnit()
 *
 * Installs a service file.  One that is there already may have been changed by hand (options of a bridge), so it stays,
 * unless the program it starts does not exist.
 */
function stInstallUnit($dir, $unit)
{
    global $root, $fs, $say;
    $to   = "$fs/etc/systemd/system/$unit";
    $text = stUnitText("$root/$dir/$unit");

    if (is_file($to))
    {
        $old = (string)file_get_contents($to);
        if ($old === $text)
            return;
        if (preg_match('/^ExecStart=(\S+)/m', $old, $m) && is_executable($m[1]))
        {
            $say("Kept the present $unit (it differs from the one of the project).");
            return;
        }
        copy($to, $to . '.bak');
        $say("Replaced $unit; the old one is $unit.bak.");
    }
    else
        $say("Installed $unit.");
    stWrite($to, $text);
}

/*
 * stDropins()
 *
 * Returns: the drop-ins of the bridges for the modem host that are installed, name => text.
 */
function stDropins()
{
    global $fs;
    $list = array();

    foreach (suModems() as $m)
    {
        $file = "$fs/etc/systemd/system/modem-host.service.d/{$m['dropin']}";
        if (is_file($file))
            $list[$m['dropin']] = (string)file_get_contents($file);
    }
    return $list;
}

/*
 * stSetDropins()
 *
 * Makes the installed drop-ins of the bridges exactly those of $list.
 */
function stSetDropins($list)
{
    global $fs;
    $dir = "$fs/etc/systemd/system/modem-host.service.d";

    foreach (array_keys(stDropins()) as $name)
    {
        if (!isset($list[$name]))
            unlink("$dir/$name");
    }
    foreach ($list as $name => $text)
        stWrite("$dir/$name", $text);
}

/*
 * stRemember()
 *
 * Keeps the present setup for --undo, and a normal configuration backup beside it.
 */
function stRemember($cur)
{
    global $mysql, $fs, $say;
    $dir  = "$fs/var/lib/openmt";
    $save = array('time' => suRows($mysql, "SELECT DATE_FORMAT(NOW(), '%Y-%m-%d %H:%i') AS t")[0]['t'], 'label' => $cur['modem'] !== '' ? suModems()[$cur['modem']]['label'] : '',
                  'config' => suRows($mysql, "SELECT modem_name, module, parameter, display_type, value FROM modem_host.config ORDER BY id"),
                  'units' => array(), 'dropins' => stDropins(), 'boot' => array());

    if (count($save['config']) === 0)
        throw new RuntimeException('the settings could not be read, so nothing was changed');
    foreach (stAllUnits() as $u)
        $save['units'][$u] = array('active' => stActive($u), 'enabled' => stCtl('is-enabled', $u)[1] === 'enabled');
    foreach (array('config.txt', 'cmdline.txt') as $name)
    {
        if (($f = stBootFile($name)) !== '')
            $save['boot'][$name] = base64_encode((string)file_get_contents($f));
    }
    if (!is_dir($dir))
        mkdir($dir, 0700, true);
    stWrite("$dir/setup-undo.json", json_encode($save, JSON_PRETTY_PRINT | JSON_INVALID_UTF8_SUBSTITUTE), 0600);

    $file = "$dir/config-" . suRows($mysql, "SELECT DATE_FORMAT(NOW(), '%Y%m%d-%H%i%s') AS t")[0]['t'] . '.json';
    stWrite($file, cbExport($mysql), 0600);
    foreach (array_slice(array_reverse(glob("$dir/config-*.json") ?: array()), 10) as $old)
        unlink($old);
    $say('Backup of the settings: ' . $file);
}

/*
 * stBoot()
 *
 * Changes the boot files of the Pi for a modem.
 *
 * Returns: true when the Pi must be restarted.
 */
function stBoot($ans, $facts)
{
    global $root, $fs, $say;
    $config  = stBootFile('config.txt');
    $changed = false;

    if ($config === '')
        return false;
    list($want, $not) = suBootLines($ans, $facts['model']);
    list($text, $changes) = suBootEdit((string)file_get_contents($config), $want, $not);
    if ($ans['modem'] === 'sx1255')
    {
        $from = "$root/modem/sx1255-openmt-bridge/RaspberryPi_I2S_Slave/genericstereoaudiocodec.dtbo";
        $to   = dirname($config) . '/overlays/genericstereoaudiocodec.dtbo';
        if (!is_file($to) || sha1_file($to) !== sha1_file($from))
        {
            stWrite($to, (string)file_get_contents($from));
            $say('Copied the overlay for the I2S sound card.');
            $changed = true;
        }
    }
    if (count($changes) > 0)
    {
        copy($config, $config . '.openmt-bak');
        stWrite($config, $text);
        foreach ($changes as $c)
            $say("config.txt, $c");
        $changed = true;
    }
    if (suIsHeaderPort($ans['port']))
    {
        $cmd = stBootFile('cmdline.txt');
        if ($cmd !== '' && $facts['serialConsole'])
        {
            copy($cmd, $cmd . '.openmt-bak');
            stWrite($cmd, suCmdlineEdit((string)file_get_contents($cmd)));
            $say('Took the login console off the serial port.');
            $changed = true;
        }
        foreach (array('serial-getty@ttyAMA0.service', 'serial-getty@ttyS0.service') as $u)
        {
            if (stActive($u))
                stCtl('disable', '--now', $u);
        }
    }
    return $changed;
}

/*
 * stCurrent()
 *
 * Returns: the present setup, with the state of the services from systemd.
 */
function stCurrent()
{
    global $mysql;
    $list = array();

    foreach (suManagedUnits() as $u)
        $list[$u] = array('active' => stCtl('is-active', $u)[1], 'enabled' => stCtl('is-enabled', $u)[1]);
    return suCurrent($mysql, $list);
}

/*
 * stRestarts()
 *
 * Returns: how often systemd had to start a unit again.
 */
function stRestarts($unit)
{
    return (int)preg_replace('/\D/', '', stCtl('show', '-p', 'NRestarts', '--value', $unit)[1]);
}

/*
 * stVerify()
 *
 * Looks whether the started services stay up.
 *
 * Returns: list of problems.
 */
function stVerify($ans, $units, $since)
{
    global $mysql, $say, $beat;
    $m    = suModems()[$ans['modem']];
    $bad  = array();
    $type = '';

    $say('Checking the services ...');
    $end = time() + ST_START_S;
    while (time() < $end)
    {
        $r = suRows($mysql, "SELECT value FROM modem_host.config WHERE module = 'config' AND parameter = 'streamType'");
        $type = count($r) > 0 ? $r[0]['value'] : '';
        $beat();
        sleep(1);
    }
    $before = array();
    foreach ($units as $u)
        $before[$u] = stRestarts($u);
    for ($i = 0; $i < ST_WATCH_S; $i++)
    {
        $beat();
        sleep(1);
    }
    if ($type !== $m['stream'])
        $bad[] = 'The bridge of the ' . $m['label'] . ' did not report itself. Is the modem connected and the port right?';
    foreach ($units as $u)
    {
        $state    = stCtl('is-active', $u)[1];
        $restarts = stRestarts($u);
        if ($state === 'active' && $restarts === $before[$u])
            $say("  $u runs");
        else
        {
            $say("  $u: " . ($restarts > $before[$u] ? "keeps stopping ($restarts restarts)" : $state));
            $bad[] = str_replace('.service', '', $u) . ($restarts > $before[$u] ? ' keeps stopping.' : ' does not run (' . $state . ').');
            $lines = explode("\n", trim(stRun(array('journalctl', '-u', $u, '-n', '12', '--no-pager', '-o', 'cat'), 10)[1]));
            foreach (array_slice(array_values(array_unique($lines)), -4) as $line)
            {
                if (trim($line) !== '')
                    $say('    ' . $line);
            }
        }
    }
    /* a host that started a little too early leaves a message too, so they are only shown when something is wrong */
    foreach (count($bad) === 0 ? array() : suRows($mysql, "SELECT DISTINCT module, message FROM modem_host.errors WHERE datetime >= " . suText($mysql, $since) . " ORDER BY module LIMIT 10") as $r)
        $say('  message from ' . $r['module'] . ': ' . $r['message']);
    if ($ans['modem'] === 'sx1255' && !preg_match('/^\s*0 \[GenericStereo/m', suFacts()['soundCards']))
        $bad[] = 'The I2S sound card of the shield is not the first sound card. Add --capture and --playback with its name to sx1255-bridge.service (see: aplay -l).';
    return $bad;
}

/*
 * stApply()
 *
 * Carries out a set of answers.
 *
 * Parameters:
 *   $ans     - Checked answers.
 *   $rebuild - true: compile the programs again even when they are there.
 *
 * Returns: array('reboot' => true when the Pi must be restarted, 'problems' => texts).  Throws an exception when a step
 *   failed; the text says whether the old setup is still in place.
 */
function stApply($ans, $rebuild = false)
{
    global $mysql, $root, $say, $fs;
    $m        = suModems()[$ans['modem']];
    $programs = suPrograms($ans);
    $units    = array_map(function ($p) { return $p['unit']; }, $programs);
    $packages = array('build-essential', 'cmake', 'pkg-config', 'libmariadb-dev');

    stLock();
    /* nothing is stopped or changed until everything is there */
    $need = false;
    foreach ($programs as $p)
    {
        if (!is_file("$root/{$p['dir']}/{$p['unit']}"))
            throw new RuntimeException("{$p['dir']}/{$p['unit']} is missing in $root; nothing was changed");
        $need = $need || $rebuild || !is_executable("$root/{$p['dir']}/build/{$p['program']}");
        $packages = array_merge($packages, $p['packages']);
    }
    try
    {
        if ($need)
            stPackages($packages);
        foreach ($programs as $p)
            stBuild($p, $rebuild);
    }
    catch (Throwable $e)
    {
        throw new RuntimeException($e->getMessage() . '; the running setup was not touched');
    }

    $cur   = stCurrent();
    $facts = suFacts();
    stRemember($cur);
    $was = array_values(array_filter(stAllUnits(), 'stActive'));
    try
    {
        $say('Stopping the services ...');
        foreach (array_reverse($was) as $u)
            stCtl('stop', $u);

        foreach (suSave($mysql, $ans, $cur) as $text)
            $say($text);

        foreach ($programs as $p)
            stInstallUnit($p['dir'], $p['unit']);
        stSetDropins(array($m['dropin'] => stUnitText("$root/{$m['dir']}/modem-host.service.d/{$m['dropin']}")));
        if (stCtl('daemon-reload')[0] !== 0)
            throw new RuntimeException('systemctl daemon-reload failed');
        foreach (suManagedUnits() as $u)
        {
            if (in_array($u, $units, true))
            {
                if (stCtl('enable', $u)[0] !== 0)
                    throw new RuntimeException("could not enable $u");
            }
            else if (is_file("$fs/etc/systemd/system/$u"))
                stCtl('disable', $u);
        }
        $reboot = stBoot($ans, $facts);
    }
    catch (Throwable $e)
    {
        $say('Failed: ' . $e->getMessage());
        $say('Putting back the setup that was there before.');
        stUndo();
        throw new RuntimeException($e->getMessage() . '; the setup from before was put back');
    }

    if ($reboot)
    {
        $say('The services start when the Pi has been restarted.');
        return array('reboot' => true, 'problems' => array());
    }
    $say('Starting the services ...');
    $since = suRows($mysql, 'SELECT NOW() AS t')[0]['t'];
    foreach ($units as $u)
        stCtl('start', $u);
    /* services of the list the wizard does not know (for example a gateway of your own) go on as before */
    foreach ($was as $u)
    {
        if (!in_array($u, suManagedUnits(), true))
        {
            stCtl('start', $u);
            $units[] = $u;
        }
    }
    return array('reboot' => false, 'problems' => stVerify($ans, $units, $since));
}

/*
 * stUndo()
 *
 * Puts back the settings, the services and the boot files of before the last change.
 *
 * Returns: array('reboot' => true when the Pi must be restarted, 'problems' => texts).
 */
function stUndo()
{
    global $mysql, $fs, $say;
    $file = "$fs/var/lib/openmt/setup-undo.json";
    $save = @json_decode((string)@file_get_contents($file), true);
    $keep = array();

    stLock();
    if (!is_array($save) || !isset($save['config'], $save['units']) || count($save['config']) === 0)
        throw new RuntimeException('there is no earlier setup to put back');
    $say('Putting back the setup of ' . $save['time'] . ($save['label'] !== '' ? ' (' . $save['label'] . ')' : '') . '.');
    foreach (array_reverse(array_values(array_filter(stAllUnits(), 'stActive'))) as $u)
        stCtl('stop', $u);

    foreach ($save['config'] as $r)
    {
        suSet($mysql, $r['module'], $r['parameter'], $r['value'], $r['display_type']);
        $keep[strtolower($r['module'] . '/' . $r['parameter'])] = true;
    }
    foreach (suRows($mysql, "SELECT id, module, parameter FROM modem_host.config") as $r)
    {
        if (!isset($keep[strtolower($r['module'] . '/' . $r['parameter'])]))
            suRun($mysql, "DELETE FROM modem_host.config WHERE id = " . (int)$r['id']);
    }
    suRun($mysql, "DELETE FROM modem_host.config WHERE module = 'config' AND parameter = 'streamType'");      /* the bridge writes it again */

    stSetDropins($save['dropins']);
    stCtl('daemon-reload');
    foreach ($save['units'] as $u => $s)
    {
        if (is_file("$fs/etc/systemd/system/$u"))
            stCtl($s['enabled'] ? 'enable' : 'disable', $u);
    }
    $reboot = false;
    foreach ($save['boot'] as $name => $data)
    {
        $path = stBootFile($name);
        if ($path !== '' && (string)file_get_contents($path) !== base64_decode($data))
        {
            stWrite($path, base64_decode($data));
            $say("Put back $name.");
            $reboot = true;
        }
    }
    if ($reboot)
        $say('The services start when the Pi has been restarted.');
    else
    {
        foreach ($save['units'] as $u => $s)
        {
            if ($s['active'])
                stCtl('start', $u);
        }
    }
    unlink($file);
    return array('reboot' => $reboot, 'problems' => array(), 'undo' => true);
}

/* ---- the worker of the web page */

/*
 * stBeat()
 *
 * Stores the time and the facts for the page.
 *
 * Parameters:
 *   $now - true: look at the computer again at once.
 */
function stBeat($now = false)
{
    global $mysql;
    static $last = 0, $facts = '';

    if (time() - $last < 3 && !$now)
        return;
    $last = time();
    try
    {
        if ($facts === '' || $now || $last % 4 === 0)
            $facts = json_encode(suFacts(), JSON_INVALID_UTF8_SUBSTITUTE);
        mysqli_query($mysql, "REPLACE INTO modem_host.setup_worker (id, updated, facts) VALUES (1, NOW(), " . suText($mysql, $facts) . ")");
    }
    catch (Throwable $e)
    {
        fwrite(STDERR, 'database error: ' . $e->getMessage() . "\n");
    }
}

/*
 * stRequest()
 *
 * Carries out one request of the page and stores the log and the result.
 */
function stRequest($id, $kind, $text)
{
    global $mysql, $say, $beat;
    $log    = '';
    $stored = 0;
    $write  = function ($force) use (&$log, &$stored, $id)
    {
        global $mysql;
        if (!$force && microtime(true) - $stored < 1)
            return;
        $stored = microtime(true);
        try
        {
            mysqli_query($mysql, "UPDATE modem_host.setup_runs SET updated = NOW(), log = " . suText($mysql, substr($log, -ST_LOG_LIMIT)) . " WHERE id = " . (int)$id);
        }
        catch (Throwable $e)
        {
            fwrite(STDERR, 'database error: ' . $e->getMessage() . "\n");
        }
    };
    $oldSay = $say;
    $say  = function ($t) use (&$log, $write)
    {
        $log .= preg_replace('/[^\x09\x20-\x7e]/', '?', $t) . "\n";
        echo $t, "\n";
        $write(false);
    };
    $beat = function () use ($write)
    {
        $write(false);
        stBeat();
    };

    suRun($mysql, "UPDATE modem_host.setup_runs SET state = 'running', updated = NOW() WHERE id = " . (int)$id);
    $state  = 'done';
    $result = array();
    try
    {
        if ($kind === 'detect')
            $result = array('found' => stDetect());
        else if ($kind === 'undo')
            $result = stUndo();
        else if ($kind === 'apply')
        {
            $in    = json_decode($text, true);
            $check = suCheck($in, stCurrent());
            if (!$check['ok'])
                throw new RuntimeException('Refused: ' . $check['error']);
            $result = stApply($check['ans'], !empty($in['rebuild']));
        }
        else
            throw new RuntimeException('Refused: unknown request');
    }
    catch (Throwable $e)
    {
        $state  = 'failed';
        $result = array('error' => $e->getMessage());
        $log   .= $e->getMessage() . "\n";
    }
    foreach ($result['problems'] ?? array() as $p)
        $log .= 'Problem: ' . $p . "\n";
    $write(true);
    stBeat(true);           /* before the page sees the end and asks for the present state */
    /* the request can hold the password of the DMR server, so it does not stay */
    suRun($mysql, "UPDATE modem_host.setup_runs SET state = '$state', request = '', finished = NOW(), result = " .
                  suText($mysql, json_encode($result, JSON_INVALID_UTF8_SUBSTITUTE)) . " WHERE id = " . (int)$id);
    mysqli_query($mysql, "DO RELEASE_ALL_LOCKS()");
    $say  = $oldSay;
    $beat = function () { stBeat(); };
}

/*
 * stDaemon()
 *
 * Waits for requests of the page.
 *
 * Parameters:
 *   $once - Stop when there is no request left (tests).
 */
function stDaemon($once)
{
    global $mysql, $beat;

    $beat = function () { stBeat(); };
    suRun($mysql, "UPDATE modem_host.setup_runs SET state = 'failed', request = '', finished = NOW(), result = '{\"error\":\"The setup program stopped in the middle.\"}' WHERE state = 'running'");
    while (true)
    {
        stBeat();
        suRun($mysql, "UPDATE modem_host.setup_runs SET state = 'expired', request = '', finished = NOW() WHERE state = 'queued' AND TIMESTAMPDIFF(SECOND, started, NOW()) > " . ST_EXPIRE_S);
        $r = suRows($mysql, "SELECT id, kind, request FROM modem_host.setup_runs WHERE state = 'queued' ORDER BY id LIMIT 1");
        if (count($r) > 0)
            stRequest((int)$r[0]['id'], $r[0]['kind'], $r[0]['request']);
        else if ($once)
            return;
        else
            sleep(1);
    }
}

require_once __DIR__ . '/wizard.php';
require_once __DIR__ . '/base.php';

/* ---- main */

$do      = 'wizard';
$file    = '';
$yes     = false;
$dry     = false;
$once    = false;
$rebuild = false;

for ($i = 1; $i < $argc; $i++)
{
    $next = $argv[$i + 1] ?? null;
    if (in_array($argv[$i], array('--status', '--detect', '--undo', '--base', '--daemon'), true))
        $do = substr($argv[$i], 2);
    else if ($argv[$i] === '--yes')
        $yes = true;
    else if ($argv[$i] === '--dry-run')
        $dry = true;
    else if ($argv[$i] === '--once')
        $once = true;
    else if ($argv[$i] === '--rebuild')
        $rebuild = true;
    else if ($argv[$i] === '--answers' && $next !== null)
    {
        $do   = 'answers';
        $file = $argv[++$i];
    }
    else if ($argv[$i] === '--fs' && $next !== null)
        $fs = rtrim($argv[++$i], '/');
    else if ($argv[$i] === '--systemctl' && $next !== null)
        $systemctl = $argv[++$i];
    else
    {
        fwrite(STDERR, "usage: openmt-setup [--status | --detect | --undo | --base | --answers FILE] [--yes] [--dry-run] [--rebuild]\n");
        exit(2);
    }
}

if ($do !== 'status' && !$dry && posix_geteuid() !== 0)
{
    fwrite(STDERR, "Run it with sudo.\n");
    exit(1);
}
try
{
    if ($do === 'base')
    {
        wbBase($yes);
        exit(0);
    }
    for ($try = 0; !($mysql = stConnect()) && $do === 'daemon' && !$once; $try++)
        sleep(3);
    if (!$mysql && $do === 'wizard' && !$dry)
    {
        wzNeedBase();
        $mysql = stConnect();
    }
    if (!$mysql)
        throw new RuntimeException('The database cannot be opened with the settings of /etc/openmt.ini. For a new installation run:  sudo ./openmt-setup --base');
    mysqli_set_charset($mysql, 'utf8mb4');

    if ($do === 'wizard' && !$dry)
        wzNeedBase();
    if ($do === 'daemon')
        stDaemon($once);
    else if ($do === 'status')
        wzStatus();
    else if ($do === 'detect')
        stDetect();
    else if ($do === 'undo')
        exit(wzResult(stUndo()));
    else if ($do === 'answers')
        exit(wzAnswers($file, $yes, $dry, $rebuild));
    else
        exit(wzRun($dry, $rebuild));
}
catch (Throwable $e)
{
    fwrite(STDERR, $e->getMessage() . "\n");
    exit(1);
}
?>
