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


/* Tests of dashboard/www/setupPlan.php that need no database. */

require __DIR__ . '/../../../dashboard/www/setupPlan.php';

$count = 0;
$wrong = 0;

/*
 * is()
 *
 * Compares a result with what it should be.
 */
function is($what, $got, $want)
{
    global $count, $wrong;
    $count++;
    if ($got === $want)
        return;
    $wrong++;
    echo "WRONG $what\n  got  ", json_encode($got), "\n  want ", json_encode($want), "\n";
}

foreach (array('449.9' => 449900000, '449.900' => 449900000, '446,075' => 446075000, '438.8125 MHz' => 438812500, '449900000' => 449900000,
               '1' => 1000000, '' => 0, 'abc' => 0, '449.9.0' => 0, '449.1234567' => 0, '-446' => 0, '99999' => 0) as $text => $hz)
    is("suHz($text)", suHz((string)$text), $hz);
foreach (array(449900000 => '449.900', 438812500 => '438.8125', 446000000 => '446.000', 433000001 => '433.000001') as $hz => $text)
    is("suMHz($hz)", suMHz($hz), $text);

$good = array('modem' => 'mmdvm_hs', 'port' => '/dev/ttyAMA0', 'baud' => '115200', 'mode' => 'simplex', 'rxFrequency' => '446.075', 'txFrequency' => '1',
              'callsign' => 'kd0oss', 'title' => '', 'latitude' => '38.6', 'longitude' => '-90,2', 'modes' => array('YSF', 'DMR', 'XX'), 'gateways' => array('YSF'),
              'resetPins' => true);
$c = suCheck($good);
is('good answers', $c['ok'], true);
is('port', $c['ans']['port'], 'ttyAMA0');
is('simplex', $c['ans']['txFrequency'], 446075000);
is('callsign', $c['ans']['callsign'], 'KD0OSS');
is('longitude', $c['ans']['longitude'], '-90.200000');
is('modes', $c['ans']['modes'], array('DMR', 'YSF'));
is('checked answers stay the same', suCheck($c['ans'])['ans'], $c['ans']);

foreach (array(array('modem', 'x', 'modem'), array('port', '../sda', 'port'), array('port', 'ttyUSB0;reboot', 'port'), array('baud', '9600', 'baud'),
               array('mode', 'half', 'mode'), array('rxFrequency', '27.0', 'rxFrequency'), array('callsign', 'N0CALL', 'callsign'), array('callsign', "KD0'S", 'callsign'),
               array('title', '<b>', 'title'), array('latitude', '91', 'latitude'), array('modes', array('FM'), 'modes'), array('modes', array(), 'modes'),
               array('gateways', array('P25'), 'modes'), array('gateways', array('DMR'), 'dmrId'), array('bmPass', "a\nb", 'bmPass')) as $t)
{
    $r = suCheck(array_merge($good, array($t[0] => $t[1])));
    is("refuses {$t[0]} " . json_encode($t[1]), array($r['ok'], $r['field'] ?? ''), array(false, $t[2]));
}
$dmr = array_merge($good, array('gateways' => array('DMR'), 'dmrId' => '3123456'));
is('no DMR password', suCheck($dmr, array('hasBmPass' => false))['ok'], false);
is('saved DMR password', suCheck($dmr, array('hasBmPass' => true))['ok'], true);
is('satellite segment', count(suCheck(array_merge($good, array('rxFrequency' => '435.5')))['warnings']), 1);

/* boot files: to the SX1255 and back gives the first text again, apart from remarks and lines that do no harm */
$start = "dtparam=audio=on\n\n[pi4]\narm_boost=1\n";
$uart  = $c['ans'];
$sx    = array('modem' => 'sx1255', 'port' => '', 'resetPins' => false);
$usb   = array('modem' => 'openmt', 'port' => 'ttyUSB0', 'resetPins' => false);
$edit  = function ($text, $ans, $model = 'Raspberry Pi 3') { list($w, $n) = suBootLines($ans, $model); return suBootEdit($text, $w, $n); };
$on    = function ($text) { return array_values(array_filter(explode("\n", $text), function ($l) { return $l !== '' && $l[0] !== '#' && $l[0] !== '['; })); };

$a = $edit($start, $uart);
is('header modem', $on($a[0]), array('dtparam=audio=on', 'arm_boost=1', 'enable_uart=1', 'dtoverlay=miniuart-bt', 'gpio=20=op,dl', 'gpio=21=op,dh'));
is('new lines are in [all]', strpos($a[0], "[all]") > strpos($a[0], '[pi4]'), true);
is('second time: no change', $edit($a[0], $uart), array($a[0], array()));
$b = $edit($a[0], $sx);
is('sx1255', $on($b[0]), array('arm_boost=1', 'enable_uart=1', 'dtoverlay=miniuart-bt', 'dtparam=spi=on', 'dtparam=i2s=on', 'dtoverlay=genericstereoaudiocodec'));
$d = $edit($b[0], $uart);
is('and back', $on($d[0]), array('dtparam=audio=on', 'arm_boost=1', 'enable_uart=1', 'dtoverlay=miniuart-bt', 'gpio=20=op,dl', 'gpio=21=op,dh', 'dtparam=spi=on'));
is('USB modem changes nothing', $edit($start, $usb), array($start, array()));
is('Pi 5', in_array('dtparam=uart0=on', $on($edit($start, $uart, 'Raspberry Pi 5 Model B')[0]), true), true);
is('a line for another model does not count', in_array('on: enable_uart=1', $edit("[pi4]\nenable_uart=1\n", $uart)[1], true), true);
is('cmdline', suCmdlineEdit("console=serial0,115200 console=tty1 root=x rootwait\n"), "console=tty1 root=x rootwait\n");

/* every file the lists name is in the project */
$root = dirname(__DIR__, 3);
foreach (suModems() as $id => $m)
{
    is("$id: service file", is_file("$root/{$m['dir']}/{$m['unit']}"), true);
    is("$id: drop-in", is_file("$root/{$m['dir']}/modem-host.service.d/{$m['dropin']}"), true);
    is("$id: program", strpos((string)file_get_contents("$root/{$m['dir']}/{$m['unit']}"), '/build/' . $m['program'] . ' ') !== false, true);
    is("$id: link", strpos((string)file_get_contents("$root/{$m['dir']}/{$m['unit']}"), '/dev/' . $m['link']) !== false, true);
}
foreach (suModes() as $id => $m)
{
    foreach (array('host', 'gateway') as $k)
        is("$id $k", preg_match('#/build/' . $m[$k]['program'] . '$#m', (string)@file_get_contents("$root/{$m[$k]['dir']}/{$m[$k]['unit']}")), 1);
}

echo $count - $wrong, " of $count passed\n";
exit($wrong > 0 ? 1 : 0);
?>
