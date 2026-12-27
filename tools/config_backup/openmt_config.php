<?php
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
 * Backup and restore of the configuration from the command line (the same file the dashboard's Manage Data tab
 * downloads and restores; see dashboard/www/configBackup.php).
 *
 *   php openmt_config.php export  backup.json
 *   php openmt_config.php check   backup.json        (what a restore would add and change; writes nothing)
 *   php openmt_config.php restore backup.json        (writes it)
 *
 * It connects like the other OpenMT programs (database section of /etc/openmt.ini).  Restart the services after
 * a restore so they read the settings.
 */

if (PHP_SAPI !== 'cli')
{
    http_response_code(403);
    exit("Command line only.\n");
}

$root = null;
foreach (array(dirname(__DIR__, 2) . '/dashboard/www', '/var/www/dashboard', '/var/www/html') as $dir)
    if (is_file($dir . '/configBackup.php'))
    {
        $root = $dir;
        break;
    }
if ($root === null)
    exit("configBackup.php not found.\n");
require_once $root . '/configBackup.php';

function ocConnect()
{
    $host     = "localhost";
    $password = "";
    $foundDB  = false;
    $file     = @fopen("/etc/openmt.ini", "r");

    if ($file != false)
    {
        while (!feof($file))
        {
            $line = fgets($file);
            if ($foundDB)
            {
                if (stristr($line, "host=") != false)
                {
                    parse_str($line, $tmp);
                    $host = trim($tmp['host']);
                }
                if (stristr($line, "passwd=") != false)
                {
                    parse_str($line, $tmp);
                    $password = trim($tmp['passwd']);
                }
            }
            if (stristr($line, "[database]") != false && !$foundDB)
                $foundDB = true;
        }
        fclose($file);
    }
    return mysqli_connect($host, "openmt", $password);
}

$cmd  = $argv[1] ?? '';
$path = $argv[2] ?? '';

if (!in_array($cmd, array('export', 'check', 'restore'), true) || $path === '')
    exit("Usage: php openmt_config.php export|check|restore file.json\n");

$mysql = ocConnect();

if ($cmd === 'export')
{
    if (file_put_contents($path, cbExport($mysql)) === false)
        exit("Cannot write $path\n");
    chmod($path, 0600);     /* it holds passwords */
    echo "Written $path\n";
    exit(0);
}

$text = @file_get_contents($path);
$chk  = cbCheck($text === false ? '' : $text);
if (!$chk['ok'])
    exit("Error: " . $chk['error'] . "\n");

$sum = cbRestore($mysql, $chk, $cmd === 'restore');
echo ($cmd === 'restore' ? "Restored" : "Would restore") . " the backup made " . $chk['created'] . " on " . $chk['host'] . "\n";
foreach (array('config' => 'Settings', 'presets' => 'Saved firmware sets') as $k => $label)
    echo sprintf("%s: %d added, %d changed, %d the same\n", $label, $sum[$k]['add'], $sum[$k]['change'], $sum[$k]['same']);
foreach ($sum['changes'] as $c)
    echo "  " . $c['name'] . ": " . ($c['old'] === null ? '(new)' : $c['old']) . " -> " . $c['new'] . "\n";
if (isset($sum['presetError']))
    echo $sum['presetError'] . "\n";
if ($cmd === 'restore')
    echo "Restart the services so they read the settings.\n";
