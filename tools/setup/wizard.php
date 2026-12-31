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
 * The questions of the setup wizard on the command line.  Used by setup.php only.
 */

if (PHP_SAPI !== 'cli')
{
    http_response_code(403);
    exit;
}

/*
 * wzLine()
 *
 * Asks for a line of text.  Return keeps the value in brackets.
 */
function wzLine($text, $def, $secret = false)
{
    echo $text, $def !== '' ? " [$def]" : '', ': ';
    $tty = $secret && posix_isatty(STDIN);
    if ($tty)
        shell_exec('stty -echo');
    $line = fgets(STDIN);
    if ($tty)
    {
        shell_exec('stty echo');
        echo "\n";
    }
    if ($line === false)
        throw new RuntimeException("\nStopped; nothing was changed.");
    $line = $secret ? rtrim($line, "\r\n") : trim($line);
    return $line === '' ? $def : $line;
}

/*
 * wzYes()
 *
 * Returns: the answer to a yes or no question.
 */
function wzYes($text, $def)
{
    while (true)
    {
        $a = strtolower(wzLine("$text (y/n)", $def ? 'y' : 'n'));
        if ($a === 'y' || $a === 'yes')
            return true;
        if ($a === 'n' || $a === 'no')
            return false;
    }
}

/*
 * wzChoose()
 *
 * Lets one entry of a list be chosen by its number.
 *
 * Parameters:
 *   $list - key => text.
 *   $def  - Key of the entry that Return takes.
 *
 * Returns: the key.
 */
function wzChoose($text, $list, $def)
{
    $keys = array_keys($list);
    foreach ($keys as $i => $k)
        printf("  %d  %s\n", $i + 1, $list[$k]);
    while (true)
    {
        $n = wzLine($text, array_search($def, $keys, true) !== false ? (string)(array_search($def, $keys, true) + 1) : '');
        if (ctype_digit($n) && isset($keys[(int)$n - 1]))
            return $keys[(int)$n - 1];
    }
}

/*
 * wzNeedBase()
 *
 * Offers the installation of the database, the dashboard and the root services when they are missing.
 */
function wzNeedBase()
{
    global $mysql;

    if ($mysql && count(suRows($mysql, "SHOW COLUMNS FROM modem_host.setup_runs")) > 0)
        return;
    echo $mysql ? "The database does not have the tables of the setup wizard yet.\n" : "OpenMT is not installed on this computer yet, or its database cannot be opened.\n";
    echo "The base installation adds what is missing: packages, database, dashboard, web server and the root services.\n";
    echo "Settings that are saved stay as they are.\n";
    if (!wzYes('Do this now', true))
        throw new RuntimeException('Stopped; nothing was changed.');
    wbBase(false);
    echo "\n";
}

/*
 * wzStatus()
 *
 * Shows the present setup.
 */
function wzStatus()
{
    global $mysql;
    $cur    = stCurrent();
    $facts  = suFacts();
    $modems = suModems();
    $modes  = suModes();

    echo 'Computer   ', $facts['model'] !== '' ? $facts['model'] : php_uname('n'), "\n";
    echo 'Project    ', $facts['root'], ' (user ', $facts['owner'], ")\n";
    echo 'Modem      ', $cur['modem'] !== '' ? $modems[$cur['modem']]['label'] . ($modems[$cur['modem']]['serial'] ? " on {$cur['port']} at {$cur['baud']} baud" : '') : 'not set up', "\n";
    echo 'Radio      ', $cur['mode'], ', receive ', suMHz($cur['rxFrequency']), ' MHz, transmit ', suMHz($cur['txFrequency']), " MHz\n";
    echo 'Station    ', $cur['callsign'], $cur['dmrId'] !== '' ? ', DMR ID ' . $cur['dmrId'] : '', "\n";
    echo 'Modes      ', count($cur['modes']) > 0 ? implode(', ', array_map(function ($id) use ($modes, $cur) { return $modes[$id]['label'] . (in_array($id, $cur['gateways'], true) ? ' with gateway' : ''); }, $cur['modes'])) : 'none', "\n";
    echo 'Services   ';
    $on = array();
    foreach (suManagedUnits() as $u)
    {
        if (stActive($u))
            $on[] = str_replace('.service', '', $u);
    }
    echo count($on) > 0 ? implode(', ', $on) : 'none is running', "\n";
    $down = array();
    foreach (suManagedUnits() as $u)
    {
        if (($cur['services'][$u]['enabled'] ?? '') === 'enabled' && !stActive($u))
            $down[] = str_replace('.service', '', $u);
    }
    if (count($down) > 0)
        echo 'Not up     ', implode(', ', $down), " (start at boot, but do not run now)\n";
    if ($cur['modem'] === 'sx1255' && !preg_match('/^\s*0 \[GenericStereo/m', $facts['soundCards']))
        echo "Note       the I2S sound card of the shield is not the first sound card yet (see: aplay -l)\n";
    if (count($cur['profiles']) > 0)
        echo 'Kept       settings of ', implode(', ', array_map(function ($id) use ($modems) { return $modems[$id]['label'] ?? $id; }, array_keys($cur['profiles']))), "\n";
    if ($facts['undo'] !== '')
        echo 'Undo       puts back the setup of ', $facts['undo'], "\n";
}

/*
 * wzAskModem(), wzAskRadio(), wzAskStation(), wzAskModes(), wzAskDmr()
 *
 * The parts of the wizard.  Each changes its answers in $a.
 */
function wzAskModem(&$a, $cur, $facts)
{
    global $dryRun;
    $modems = suModems();

    echo "\n--- Modem\n";
    if (!$dryRun && wzYes('Look for the modem? The OpenMT services stop for up to a minute', $cur['modem'] === ''))
    {
        $found = stDetect();
        $list  = array();
        foreach ($found as $i => $f)
            $list["f$i"] = $modems[$f['modem']]['label'] . ($f['port'] !== '' ? " on {$f['port']} at {$f['baud']} baud" : '') . ' (' . $f['text'] . ')';
        if (count($list) > 0)
        {
            $list['x'] = 'None of these';
            $k = wzChoose('Use', $list, 'f0');
            if ($k !== 'x')
            {
                $f = $found[(int)substr($k, 1)];
                wzNewModem($a, $f['modem'], $cur, $facts);
                if ($f['port'] !== '')
                {
                    $a['port'] = $f['port'];
                    $a['baud'] = $f['baud'];
                }
                wzPins($a);
                return;
            }
        }
    }
    $list = array();
    foreach ($modems as $id => $m)
        $list[$id] = sprintf('%-26s %s', $m['label'], $m['help']);
    wzNewModem($a, wzChoose('Which modem', $list, $a['modem']), $cur, $facts);
    $m = $modems[$a['modem']];
    if ($m['serial'])
    {
        if (count($facts['ports']) > 0)
            echo 'Serial ports here: ', implode(', ', $facts['ports']), "\n";
        $a['port'] = preg_replace('#^/dev/#', '', wzLine('Serial port', $a['port']));
        if (count($m['bauds']) > 1)
            $a['baud'] = (int)wzLine('Speed (' . implode(', ', $m['bauds']) . ')', (string)$a['baud']);
    }
    wzPins($a);
}

function wzNewModem(&$a, $id, $cur, $facts)
{
    $m = suModems()[$id];

    echo $m['note'], "\n";
    if ($id !== $a['modem'])
    {
        $a['baud'] = $m['baud'];
        $a['resetPins'] = true;
        $a['modes'] = array_values(array_diff($a['modes'], $m['noModes']));
        $a['gateways'] = array_values(array_diff($a['gateways'], $m['noModes']));
        if (isset($cur['profiles'][$id]) && $id !== $cur['modem'])
            $a['useProfile'] = wzYes('This modem was used before. Put back the levels and options it had (' . $cur['profiles'][$id] . ')', true);
    }
    $a['modem'] = $id;
}

function wzPins(&$a)
{
    if (!suModems()[$a['modem']]['serial'] || !suIsHeaderPort($a['port']))
        return;
    echo "The BOOT0 and NRST pins of many modem boards are on GPIO20 and GPIO21. If nothing drives them, the board can stay in reset.\n";
    $a['resetPins'] = wzYes('Set GPIO20 low and GPIO21 high at boot', !empty($a['resetPins']));
}

function wzAskRadio(&$a)
{
    echo "\n--- Radio\n";
    $a['mode'] = wzChoose('Operation', array('simplex' => 'Simplex (one frequency, normal for a hotspot)', 'duplex' => 'Duplex (repeater or duplex hotspot)'), $a['mode']);
    foreach (array('rxFrequency' => 'Receive frequency of the modem in MHz', 'txFrequency' => 'Transmit frequency of the modem in MHz') as $key => $text)
    {
        if ($key === 'txFrequency' && $a['mode'] === 'simplex')
            break;
        while (true)
        {
            $hz = suHz(wzLine($key === 'rxFrequency' && $a['mode'] === 'simplex' ? 'Frequency in MHz' : $text, suMHz(suHz($a[$key]))));
            if ($hz > 0)
                break;
            echo "Enter it as 449.900\n";
        }
        $a[$key] = $hz;
    }
}

function wzAskStation(&$a)
{
    echo "\n--- Station\n";
    $a['callsign']    = strtoupper(wzLine('Callsign', $a['callsign'] === 'N0CALL' ? '' : $a['callsign']));
    $a['title']       = wzLine('Title of the dashboard', in_array($a['title'], array('', 'Repeater Dashboard'), true) ? $a['callsign'] . ' OpenMT' : $a['title']);
    $a['location']    = wzLine('Location (town)', $a['location']);
    $a['description'] = wzLine('Description', $a['description']);
    $a['latitude']    = wzLine('Latitude in degrees (south is negative)', $a['latitude']);
    $a['longitude']   = wzLine('Longitude in degrees (west is negative)', $a['longitude']);
}

function wzAskModes(&$a)
{
    $modes = suModes();
    $no    = suModems()[$a['modem']]['noModes'];
    $was   = $a['modes'];
    $gw    = $a['gateways'];

    echo "\n--- Modes (a gateway links the mode to reflectors or a network)\n";
    $a['modes'] = array();
    $a['gateways'] = array();
    foreach ($modes as $id => $m)
    {
        if (in_array($id, $no, true))
        {
            echo $m['label'], ": not possible with this modem\n";
            continue;
        }
        if (!wzYes($m['label'], in_array($id, $was, true)))
            continue;
        $a['modes'][] = $id;
        if ($m['note'] !== '')
            echo '  ', $m['note'], "\n";
        if (wzYes('  with gateway', in_array($id, $gw, true)))
            $a['gateways'][] = $id;
    }
}

function wzAskDmr(&$a, $cur)
{
    if (!in_array('DMR', $a['modes'], true))
        return;
    echo "\n--- DMR\n";
    $a['dmrId'] = wzLine('DMR ID', $a['dmrId']);
    if (in_array('DMR', $a['gateways'], true))
    {
        $a['bmAddress'] = wzLine('Address of the DMR server (BrandMeister master)', $a['bmAddress']);
        $a['bmPass'] = wzLine('Hotspot password of the DMR server' . ($cur['hasBmPass'] ? ' (Return keeps the saved one)' : ''), '', true);
    }
}

/*
 * wzPassword()
 *
 * Changes the login of the dashboard while it is still the one of the installation.
 */
function wzPassword()
{
    global $mysql;

    if (count(suRows($mysql, "SELECT username FROM modem_host.auth WHERE username = 'admin' AND password = PASSWORD('admin')")) === 0)
        return;
    echo "\nThe dashboard still has the login admin / admin.\n";
    while (true)
    {
        $p = wzLine('New password for the user admin, 8 to 40 characters (Return: leave it)', '', true);
        if ($p === '')
            return;
        if (strlen($p) < 8 || strlen(htmlspecialchars($p)) > 40)
            continue;
        if (wzLine('Again', '', true) !== $p)
        {
            echo "The two are not the same.\n";
            continue;
        }
        suRun($mysql, "UPDATE modem_host.auth SET password = PASSWORD(" . suText($mysql, htmlspecialchars($p)) . ") WHERE username = 'admin'");
        echo "Changed.\n";
        return;
    }
}

/*
 * wzResult()
 *
 * Shows how it ended.
 *
 * Returns: the exit status of the program.
 */
function wzResult($r)
{
    foreach ($r['problems'] as $p)
        echo 'Problem: ', $p, "\n";
    if (count($r['problems']) > 0)
        echo "\nThe setup is saved, but not everything runs. Correct it with another run, or go back with:  sudo ./openmt-setup --undo\n";
    else if ($r['reboot'])
        echo "\nDone. Restart the Pi now:  sudo reboot\n";
    else if (!empty($r['undo']))
        echo "\nDone. The setup from before is back.\n";
    else
        echo "\nDone. Everything is running.\n";
    return count($r['problems']) > 0 ? 3 : 0;
}

/*
 * wzShow()
 *
 * Shows what is going to happen.
 */
function wzShow($check, $cur, $facts)
{
    foreach (suPlan($check['ans'], $cur, $facts)['steps'] as $s)
        echo '  - ', $s, "\n";
    foreach ($check['warnings'] as $w)
        echo '  ! ', $w, "\n";
}

/*
 * wzAnswers()
 *
 * Runs without questions: the answers come from a JSON file; what it leaves out stays as it is.
 *
 * Returns: the exit status.
 */
function wzAnswers($file, $yes, $dry, $rebuild)
{
    global $mysql;
    $in  = json_decode((string)@file_get_contents($file === '-' ? 'php://stdin' : $file), true);
    $cur = stCurrent();

    if (!is_array($in))
        throw new RuntimeException("$file is not a JSON file with answers");
    /* a different modem starts with its own speed */
    if (isset($in['modem']) && $in['modem'] !== $cur['modem'] && !isset($in['baud']) && isset(suModems()[$in['modem']]))
        $in['baud'] = suModems()[$in['modem']]['baud'];
    $check = suCheck(array_merge(array_diff_key($cur, array('services' => 0, 'profiles' => 0)), $in), $cur);
    if (!$check['ok'])
        throw new RuntimeException($check['error']);
    wzShow($check, $cur, suFacts());
    if ($dry)
        return 0;
    if (!$yes && !wzYes('Do this now', true))
        return 1;
    return wzResult(stApply($check['ans'], $rebuild));
}

/*
 * wzRun()
 *
 * The wizard.
 *
 * Returns: the exit status.
 */
function wzRun($dry, $rebuild)
{
    global $mysql, $dryRun;
    $dryRun = $dry;
    $cur    = stCurrent();
    $facts  = suFacts();
    $first  = $cur['modem'] === '';

    echo "\nOpenMT setup\n\n";
    wzStatus();
    $a = array_diff_key($cur, array('services' => 0, 'profiles' => 0));
    $a['bmPass']     = '';
    $a['useProfile'] = false;
    $a['resetPins']  = !isset($facts['bootText']) || preg_match('/^\s*gpio=21=op,dh\s*$/m', $facts['bootText']) === 1 || $first;
    echo "\nReturn takes the value in brackets. Nothing changes before you say so at the end; Ctrl+C stops.\n";

    $parts = array('modem' => 'Modem', 'radio' => 'Frequencies', 'station' => 'Station', 'modes' => 'Modes and DMR');
    $ask   = $first ? array_keys($parts) : array();
    if (!$first)
    {
        $k = wzChoose("\nWhat do you want to do", array('modem' => 'Change the modem', 'all' => 'Go through everything', 'review' => 'Change one part'), 'modem');
        $ask = $k === 'modem' ? array('modem', 'radio') : ($k === 'all' ? array_keys($parts) : array());
    }
    while (true)
    {
        foreach ($ask as $p)
        {
            if ($p === 'modem')
                wzAskModem($a, $cur, $facts);
            else if ($p === 'radio')
                wzAskRadio($a);
            else if ($p === 'station')
                wzAskStation($a);
            else
            {
                wzAskModes($a);
                wzAskDmr($a, $cur);
            }
        }
        $facts = suFacts();
        $check = suCheck($a, $cur);
        echo "\n--- Summary\n";
        $list = array();
        if ($check['ok'])
        {
            wzShow($check, $cur, $facts);
            $list['go'] = $dry ? 'Finish (dry run, nothing is changed)' : 'Do this now';
        }
        else
            echo '  ! ', $check['error'], "\n";
        foreach ($parts as $k => $t)
            $list[$k] = 'Change: ' . $t;
        $list['quit'] = 'Stop, change nothing';
        echo "\n";
        $k = wzChoose('Next', $list, $check['ok'] ? 'go' : 'quit');
        if ($k === 'quit')
            return 1;
        if ($k === 'go')
            break;
        $ask = array($k);
    }
    if ($dry)
        return 0;
    $r = stApply($check['ans'], $rebuild);
    $status = wzResult($r);
    wzPassword();
    return $status;
}
?>
