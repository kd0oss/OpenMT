<?PHP
/***************************************************************************
 *   Copyright (C) 2026 by Rick KD0OSS             *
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
 * Based on the update script by Tony Corbett G0WFV and Andy Taylor MW0MWZ *
 *                                                                         *
 ***************************************************************************/

/* This script changes the database and downloads files, so it must never run because of a web request. The
   dashboard starts it through updateHostsRun.php, which runs from the command line. */
if (PHP_SAPI !== 'cli')
{
    http_response_code(403);
    exit;
}

set_time_limit(600);

$section = $argv[1] ?? "all";

function connect_db()
{
    global $mysql_host;
    global $mysql_username;
    global $mysql_password;
    $mysql_username = "openmt";
    $foundDB = false;

    $file = fopen("/etc/openmt.ini", "r");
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
                    $mysql_host = trim($tmp['host']);
                }
                if (stristr($line, "passwd=") != false)
                {
                    parse_str($line, $tmp);
                    $mysql_password = trim($tmp['passwd']);
                }
            }
            if (stristr($line, "[database]") != false && !$foundDB)
                $foundDB = true;
        }
        fclose($file);
    }
    return mysqli_connect($mysql_host, $mysql_username, $mysql_password);
}  /** end connect_db **/

$mysql = connect_db();

/*
 * hostEsc()
 *
 * Escapes a value taken from a downloaded host list so it is safe inside a
 * quoted SQL string.
 *
 * $value - The text to escape.
 *
 * Returns the escaped text.
 */
function hostEsc($value)
{
    global $mysql;

    return mysqli_real_escape_string($mysql, (string)$value);
}

/*
 * downloadFailed()
 *
 * Checks the exit status of curl.  After a failed download the file in /tmp is missing or an old one, so the list in
 * the database stays as it is.
 *
 * $ret  - Exit status of curl.
 * $name - Name of the file, for the message.
 *
 * Returns true when the download failed.
 */
function downloadFailed($ret, $name)
{
    if ($ret == 0)
        return false;
    echo "Could not download ".$name." (curl status ".$ret."), keeping the old list.\n";
    return true;
}

function updateP25Hosts()
{
    global $mysql;

    // JSON list of the P25 reflectors (the same file as P25HostsUpdate.sh)
    exec("curl -sSL --fail --connect-timeout 20 --max-time 300 https://raw.githubusercontent.com/kd0oss/hotspot_files/main/p25_reflectors.json -o /tmp/p25_reflectors.json", $out, $ret);
    if (downloadFailed($ret, "p25_reflectors.json"))
        return;
    $lines = file_get_contents("/tmp/p25_reflectors.json");

    $list = json_decode($lines, true);

    if (!is_array($list) || !isset($list['data']))
        return;

    mysqli_query($mysql, "DELETE FROM modem_host.reflectors WHERE refl_type = 'P25' AND status = 'Unlinked'");
    foreach ($list['data']['reflectors'] as $r)
    {
        if (!isset($r['designator']) || !isset($r['slug']) || !isset($r['ipv4']) || !isset($r['port']))
            continue;
        $nick = mysqli_real_escape_string($mysql, (string)$r['designator']);
        $ip4 = mysqli_real_escape_string($mysql, (string)$r['ipv4']);
        $country = (!empty($r['use_xx_prefix'])) ? "XX" : (isset($r['country']) ? (string)$r['country'] : "na");
        $name = mysqli_real_escape_string($mysql, $country."-".$r['slug']);
        $country = mysqli_real_escape_string($mysql, substr($country, 0, 2));
        $query = "SELECT * FROM modem_host.reflectors WHERE refl_type = 'P25' AND Nick = '".$nick."'";
        $result = mysqli_query($mysql, $query);
        if (mysqli_num_rows($result) > 0)
            $query = "UPDATE modem_host.reflectors SET ip4 = '".$ip4."', port = ".(int)$r['port'].", Name = '".$name."', Country = '".$country."' WHERE Nick = '".$nick."' AND refl_type = 'P25'";
        else
            $query = "INSERT INTO modem_host.reflectors SET Nick = '".$nick."', ip4 = '".$ip4."', port = ".(int)$r['port'].", Name = '".$name."', Country = '".$country."', refl_type = 'P25'";
        mysqli_free_result($result);
        mysqli_query($mysql, $query);
    }
}

function updateNXDNHosts()
{
    global $mysql;

    // JSON list of the NXDN reflectors (the same file as NXDNHostsUpdate.sh)
    exec("curl -sSL --fail --connect-timeout 20 --max-time 300 https://raw.githubusercontent.com/kd0oss/hotspot_files/main/nxdn_reflectors.json -o /tmp/nxdn_reflectors.json", $out, $ret);
    if (downloadFailed($ret, "nxdn_reflectors.json"))
        return;
    $lines = file_get_contents("/tmp/nxdn_reflectors.json");

    $list = json_decode($lines, true);
    if (!is_array($list) || !isset($list['data']))
        return;

    mysqli_query($mysql, "DELETE FROM modem_host.reflectors WHERE refl_type = 'NXDN' AND status = 'Unlinked'");
    foreach ($list['data']['reflectors'] as $r)
    {
        if (!isset($r['designator']) || !isset($r['slug']) || !isset($r['ipv4']) || !isset($r['port']))
            continue;
echo ".";
        $nick = mysqli_real_escape_string($mysql, (string)$r['designator']);
        $ip4 = mysqli_real_escape_string($mysql, (string)$r['ipv4']);
        $country = (!empty($r['use_xx_prefix'])) ? "XX" : (isset($r['country']) ? (string)$r['country'] : "na");
        $name = mysqli_real_escape_string($mysql, $country."-".$r['slug']);
        $country = mysqli_real_escape_string($mysql, substr($country, 0, 2));
        $query = "SELECT * FROM modem_host.reflectors WHERE refl_type = 'NXDN' AND Nick = '".$nick."'";
        $result = mysqli_query($mysql, $query);
        if (mysqli_num_rows($result) > 0)
            $query = "UPDATE modem_host.reflectors SET ip4 = '".$ip4."', port = ".(int)$r['port'].", Name = '".$name."', Country = '".$country."' WHERE Nick = '".$nick."' AND refl_type = 'NXDN'";
        else
            $query = "INSERT INTO modem_host.reflectors SET Nick = '".$nick."', ip4 = '".$ip4."', port = ".(int)$r['port'].", Name = '".$name."', Country = '".$country."', refl_type = 'NXDN'";
        mysqli_free_result($result);
        mysqli_query($mysql, $query);
    }
}

function updateDSTARHosts()
{
    global $mysql;

    // all three files first: the old list is only removed when the new one is complete
    exec("curl -sSL --fail --connect-timeout 20 --max-time 300 https://raw.githubusercontent.com/kd0oss/hotspot_files/main/DPlus_WithXRF_Hosts.txt -o /tmp/DPlus_WithXRF_Hosts.txt", $out, $ret);
    if (downloadFailed($ret, "DPlus_WithXRF_Hosts.txt"))
        return;
    exec("curl -sSL --fail --connect-timeout 20 --max-time 300 https://raw.githubusercontent.com/kd0oss/hotspot_files/main/DExtra_NoXRF_Hosts.txt -o /tmp/DExtra_NoXRF_Hosts.txt", $out, $ret);
    if (downloadFailed($ret, "DExtra_NoXRF_Hosts.txt"))
        return;
    exec("curl -sSL --fail --connect-timeout 20 --max-time 300 https://raw.githubusercontent.com/kd0oss/hotspot_files/main/DCS_Hosts.txt -o /tmp/DCS_Hosts.txt", $out, $ret);
    if (downloadFailed($ret, "DCS_Hosts.txt"))
        return;

    $hosts = file_get_contents("/tmp/DPlus_WithXRF_Hosts.txt");
    if ($hosts != "error")
    {
        mysqli_query($mysql, "DELETE FROM modem_host.reflectors WHERE refl_type = 'DSTAR' AND status = 'Unlinked'");
        $lines = explode("\n", $hosts);
        for ($x = 0; $x < count($lines); $x++)
        {
            if (strlen($lines[$x]) > 6 && $lines[$x][0] != '#')
            {
                $fields = explode("\t", $lines[$x]);
                $query = "SELECT * FROM modem_host.reflectors WHERE refl_type = 'DSTAR' AND Nick = '".hostEsc($fields[0])."'";
                $result = mysqli_query($mysql, $query);
                if (mysqli_num_rows($result) > 0)
                    $query = "UPDATE modem_host.reflectors SET ip4 = '".hostEsc($fields[1])."', port = 0 WHERE Nick = '".hostEsc($fields[0])."' AND refl_type = 'DSTAR'";
                else
                    $query = "INSERT INTO modem_host.reflectors SET Nick = '".hostEsc($fields[0])."', ip4 = '".hostEsc($fields[1])."', port = 0, refl_type = 'DSTAR', has_modules = 'yes'";
                mysqli_free_result($result);
                mysqli_query($mysql, $query);
            }
        }
    }

    $hosts = file_get_contents("/tmp/DExtra_NoXRF_Hosts.txt");
    if ($hosts != "error")
    {
        $lines = explode("\n", $hosts);
        for ($x = 0; $x < count($lines); $x++)
        {
            if (strlen($lines[$x]) > 6 && $lines[$x][0] != '#')
            {
                $fields = explode("\t", $lines[$x]);
                $query = "SELECT * FROM modem_host.reflectors WHERE refl_type = 'DSTAR' AND Nick = '".hostEsc($fields[0])."'";
                $result = mysqli_query($mysql, $query);
                if (mysqli_num_rows($result) > 0)
                    $query = "UPDATE modem_host.reflectors SET ip4 = '".hostEsc($fields[1])."', port = 0 WHERE Nick = '".hostEsc($fields[0])."' AND refl_type = 'DSTAR'";
                else
                    $query = "INSERT INTO modem_host.reflectors SET Nick = '".hostEsc($fields[0])."', ip4 = '".hostEsc($fields[1])."', port = 0, refl_type = 'DSTAR', has_modules = 'yes'";
                mysqli_free_result($result);
                mysqli_query($mysql, $query);
            }
        }
    }

    $hosts = file_get_contents("/tmp/DCS_Hosts.txt");
    if ($hosts != "error")
    {
        $lines = explode("\n", $hosts);
        for ($x = 0; $x < count($lines); $x++)
        {
            if (strlen($lines[$x]) > 6 && $lines[$x][0] != '#')
            {
                $fields = explode("\t", $lines[$x]);
                $query = "SELECT * FROM modem_host.reflectors WHERE refl_type = 'DSTAR' AND Nick = '".hostEsc($fields[0])."'";
                $result = mysqli_query($mysql, $query);
                if (mysqli_num_rows($result) > 0)
                    $query = "UPDATE modem_host.reflectors SET ip4 = '".hostEsc($fields[1])."', port = 0 WHERE Nick = '".hostEsc($fields[0])."' AND refl_type = 'DSTAR'";
                else
                    $query = "INSERT INTO modem_host.reflectors SET Nick = '".hostEsc($fields[0])."', ip4 = '".hostEsc($fields[1])."', port = 0, refl_type = 'DSTAR', has_modules = 'yes'";
                mysqli_free_result($result);
                mysqli_query($mysql, $query);
            }
        }
    }
}

function updateM17Hosts()
{
    global $mysql;

    // JSON list of the M17 reflectors (the same file as M17HostsUpdate.sh)
    exec("curl -sSL --fail --connect-timeout 20 --max-time 300 https://raw.githubusercontent.com/kd0oss/hotspot_files/main/m17_reflectors.json -o /tmp/m17_reflectors.json", $out, $ret);
    if (downloadFailed($ret, "m17_reflectors.json"))
        return;
    $lines = file_get_contents("/tmp/m17_reflectors.json");

    $list = json_decode($lines, true);

//    if (!is_array($list) || !isset($list['data']))
  //      return;
echo "here 1..";
    mysqli_query($mysql, "DELETE FROM modem_host.reflectors WHERE refl_type = 'M17' AND status = 'Unlinked'");
    foreach ($list['data']['reflectors'] as $r)
    {
        if (!isset($r['designator']) || !isset($r['slug']) || !isset($r['ipv4']) || !isset($r['port']))
            continue;
echo "here 2..";        $nick = mysqli_real_escape_string($mysql, (string)$r['designator']);
        $ip4 = mysqli_real_escape_string($mysql, (string)$r['ipv4']);
        $country = (!empty($r['use_xx_prefix'])) ? "XX" : (isset($r['country']) ? (string)$r['country'] : "na");
        $name = mysqli_real_escape_string($mysql, $country."-".$r['slug']);
        $country = mysqli_real_escape_string($mysql, substr($country, 0, 2));
        $query = "SELECT * FROM modem_host.reflectors WHERE refl_type = 'M17' AND Nick = '".$nick."'";
        $result = mysqli_query($mysql, $query);
        if (mysqli_num_rows($result) > 0)
            $query = "UPDATE modem_host.reflectors SET ip4 = '".$ip4."', port = ".(int)$r['port'].", Name = '".$name."', Country = '".$country."', has_modules = 'yes' WHERE Nick = '".$nick."' AND refl_type = 'M17'";
        else
            $query = "INSERT INTO modem_host.reflectors SET Nick = '".$nick."', ip4 = '".$ip4."', port = ".(int)$r['port'].", Name = '".$name."', Country = '".$country."', refl_type = 'M17', has_modules = 'yes'";
echo $query."\n";
        mysqli_free_result($result);
        mysqli_query($mysql, $query);
    }
}

/* Runs one SQL statement. Kept in one place so the id list code can be tried without a database. */
function dbExec($sql)
{
    global $mysql;

    return mysqli_query($mysql, $sql);
}

/* One row of the id list as the text of a VALUES list, or null when the line has no usable id. The callsign and the
   name are cut to the size of their columns, because a too long value would make the whole INSERT fail. */
function idRow($id, $callsign, $name)
{
    $id = trim($id);
    if ($id === "" || !ctype_digit($id))
        return null;

    return "(".(int)$id.",'".hostEsc(substr(trim($callsign), 0, 10))."','".hostEsc(substr(trim($name), 0, 40))."')";
}

/* Writes rows (made by idRow) into a table of modem_host with one INSERT, returns the number of rows written. */
function flushIdRows($table, $rows)
{
    if (count($rows) == 0)
        return 0;

    if (!dbExec("INSERT INTO modem_host.".$table." (DMR_Id, Callsign, Name) VALUES ".implode(",", $rows)))
    {
        echo "Inserting ids failed.\n";
        return 0;
    }
    return count($rows);
}

/* Reads a file of ids (id, callsign, name separated by $separator) and adds them to a table, 1000 rows to an INSERT.
   One INSERT for each id takes minutes on a Raspberry Pi, since the database makes every one of them durable on its
   own. $skipFirst skips a header line. Returns the number of rows added. */
function insertIdFile($path, $separator, $skipFirst, $table)
{
    $in = @fopen($path, "r");
    if ($in === false)
        return 0;

    $rows = array();
    $total = 0;
    $first = true;
    while (($line = fgets($in)) !== false)
    {
        if ($first)
        {
            $first = false;
            if ($skipFirst)
                continue;
        }
        $line = rtrim($line, "\r\n");
        if (strlen($line) <= 6 || $line[0] == '#')
            continue;

        $fields = explode($separator, $line);
        if (count($fields) < 3)
            continue;

        $row = idRow($fields[0], $fields[1], $fields[2]);
        if ($row === null)
            continue;

        $rows[] = $row;
        if (count($rows) >= 1000)
        {
            $total += flushIdRows($table, $rows);
            $rows = array();
        }
    }
    fclose($in);

    return $total + flushIdRows($table, $rows);
}

function updateDMRIds()
{
    @unlink("/tmp/DMRIds.dat");
    exec("curl -sSL --fail --connect-timeout 20 --max-time 300 https://raw.githubusercontent.com/kd0oss/hotspot_files/main/DMRIds.dat -o /tmp/DMRIds.dat", $out, $ret);

    if (downloadFailed($ret, "DMRIds.dat"))
        return;

    // The new list is built beside the old one and put in place at once, so the list is never empty or half filled
    // while it loads, and a failed download leaves the old list as it was
    dbExec("DROP TABLE IF EXISTS modem_host.dmr_ids_new");
    if (!dbExec("CREATE TABLE modem_host.dmr_ids_new LIKE modem_host.dmr_ids"))
    {
        echo "Could not create the new id list.\n";
        return;
    }

    $count = insertIdFile("/tmp/DMRIds.dat", ",", false, "dmr_ids_new");

    exec("curl -sSL --fail --connect-timeout 20 --max-time 300 https://raw.githubusercontent.com/kd0oss/hotspot_files/main/nxdn.csv -o /tmp/nxdn.csv", $out, $ret);
    if (downloadFailed($ret, "nxdn.csv"))
    {
        dbExec("DROP TABLE IF EXISTS modem_host.dmr_ids_new");
        return;
    }
    $count += insertIdFile("/tmp/nxdn.csv", ",", false, "dmr_ids_new");

    if ($count < 1000)
    {
        echo "Only ".$count." ids were read, keeping the old list.\n";
        dbExec("DROP TABLE IF EXISTS modem_host.dmr_ids_new");
        return;
    }

    dbExec("RENAME TABLE modem_host.dmr_ids TO modem_host.dmr_ids_old, modem_host.dmr_ids_new TO modem_host.dmr_ids");
    dbExec("DROP TABLE IF EXISTS modem_host.dmr_ids_old");
    echo $count." ids loaded.\n";
}

function updateYSFHosts()
{
    global $mysql;

    // JSON list of the YSF reflectors (the same file as YSFHostsUpdate.sh)
    exec("curl -sSL --fail --connect-timeout 20 --max-time 300 https://raw.githubusercontent.com/kd0oss/hotspot_files/main/ysf_reflectors.json -o /tmp/ysf_reflectors.json", $out, $ret);
    if (downloadFailed($ret, "ysf_reflectors.json"))
        return;
    $lines = file_get_contents("/tmp/ysf_reflectors.json");

    $list = json_decode($lines, true);
    if (!is_array($list) || !isset($list['data']))
        return;

    mysqli_query($mysql, "DELETE FROM modem_host.reflectors WHERE refl_type = 'YSF' AND status = 'Unlinked'");
    foreach ($list['data']['reflectors'] as $r)
    {
        if (!isset($r['designator']) || !isset($r['slug']) || !isset($r['ipv4']) || !isset($r['port']))
            continue;
        $nick = mysqli_real_escape_string($mysql, (string)$r['designator']);
        $ip4 = mysqli_real_escape_string($mysql, (string)$r['ipv4']);
        $country = (!empty($r['use_xx_prefix'])) ? "XX" : (isset($r['country']) ? (string)$r['country'] : "na");
        $name = mysqli_real_escape_string($mysql, $country."-".$r['slug']);
        $country = mysqli_real_escape_string($mysql, substr($country, 0, 2));
        $query = "SELECT * FROM modem_host.reflectors WHERE refl_type = 'YSF' AND Nick = '".$nick."'";
        $result = mysqli_query($mysql, $query);
        if (mysqli_num_rows($result) > 0)
            $query = "UPDATE modem_host.reflectors SET ip4 = '".$ip4."', port = ".(int)$r['port'].", Name = '".$name."', Country = '".$country."' WHERE Nick = '".$nick."' AND refl_type = 'YSF'";
        else
            $query = "INSERT INTO modem_host.reflectors SET Nick = '".$nick."', ip4 = '".$ip4."', port = ".(int)$r['port'].", Name = '".$name."', Country = '".$country."', refl_type = 'YSF'";
        mysqli_free_result($result);
        mysqli_query($mysql, $query);
    }
}

if ($section == "p25" || $section =="all")
{
    echo "Updating P25 Hosts.\n";
    updateP25Hosts();
}

if ($section == "nxdn" || $section =="all")
{
    echo "Updating NXDN Hosts.\n";
    updateNXDNHosts();
}

if ($section == "ysf" || $section =="all")
{
    echo "Updating YSF Hosts.\n";
    updateYSFHosts();
}

if ($section == "m17" || $section =="all")
{
    echo "Updating M17 Hosts.\n";
    updateM17Hosts();
}

if ($section == "dstar" || $section =="all")
{
    echo "Updating DSTAR Hosts.\n";
    updateDSTARHosts();
}

if ($section == "ids" || $section =="all")
{
    echo "Updating DMR Id's.\n";
    updateDMRIds();
}
echo "\nUpdates complete.\n";

mysqli_close($mysql);
?>
