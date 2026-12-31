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
 * The first installation: packages, database, dashboard, web server and the root services.  It can be run again at any
 * time (for example after an update of the project): it adds what is missing, copies the dashboard again, and leaves the
 * saved settings, the database user and a web server configuration of your own alone.  Used by setup.php only.
 */

if (PHP_SAPI !== 'cli')
{
    http_response_code(403);
    exit;
}

/*
 * wbSql()
 *
 * Runs SQL as the administrator of the database (root over the local socket).
 *
 * Returns: the output, one line for each row.
 */
function wbSql($sql)
{
    $r = stRun(array('mysql', '-N', '-B'), 60, false, $sql);
    if ($r[0] !== 0)
        throw new RuntimeException('The database server refused a command: ' . trim($r[1]));
    return trim($r[1]);
}

/*
 * wbDatabase()
 *
 * Makes the database, its user and /etc/openmt.ini, and loads the tables.
 */
function wbDatabase()
{
    global $root, $fs, $say, $mysql;
    $ini = getenv('OPENMT_INI') ?: "$fs/etc/openmt.ini";

    stCtl('enable', '--now', 'mariadb.service');
    for ($i = 0; $i < 30 && !($mysql = stConnect()); $i++)
    {
        /* the server answers and only the login is wrong: no use in waiting */
        if (stRun(array('mysql', '-N', '-B'), 20, false, 'SELECT 1;')[0] === 0)
            break;
        sleep(1);
    }
    if (!$mysql)
    {
        $host = stIni('host', 'localhost');
        if (!in_array($host, array('localhost', '127.0.0.1'), true))
            throw new RuntimeException("The database on $host cannot be opened with the settings of $ini.");
        $exists = (int)wbSql("SELECT COUNT(*) FROM mysql.user WHERE User = 'openmt';") > 0;
        if ($exists)
            throw new RuntimeException(is_file($ini) ? "The password in $ini is not the one of the database user openmt."
                                                     : "The database user openmt exists, but $ini is missing. Create it with the lines [database], passwd=... and host=localhost.");
        $pass = is_file($ini) ? stIni('passwd', '') : bin2hex(random_bytes(12));
        if (!preg_match('/^[\x21-\x7e]{6,60}$/', $pass) || strpbrk($pass, "'\\") !== false)
            throw new RuntimeException("The password in $ini must have 6 to 60 characters, without ' and \\.");
        wbSql("CREATE DATABASE IF NOT EXISTS modem_host; CREATE USER 'openmt'@'localhost' IDENTIFIED BY '$pass'; " .
              "GRANT ALL PRIVILEGES ON modem_host.* TO 'openmt'@'localhost'; FLUSH PRIVILEGES;");
        if (!is_file($ini))
            stWrite($ini, "[database]\npasswd=$pass\nhost=localhost\n", 0640);
        $say("Made the database and its user; the password is in $ini.");
        $mysql = stConnect();
        if (!$mysql)
            throw new RuntimeException('The new database cannot be opened.');
    }
    /* the web server and the user of the programs read it, nobody else */
    if (is_file($ini))
    {
        @chown($ini, stOwner());
        @chgrp($ini, 'www-data');
        chmod($ini, 0640);
    }
    $env = array_merge(getenv(), array('MYSQL_PWD' => stIni('passwd', '')));
    $r = stRun(array('mysql', '-u', 'openmt', '-h', stIni('host', 'localhost'), 'modem_host'), 120, false, (string)file_get_contents("$root/db/openmt.sql"), $env);
    if ($r[0] !== 0)
        throw new RuntimeException('db/openmt.sql could not be loaded: ' . trim($r[1]));
    $say('The tables are there.');
}

/*
 * wbDashboard()
 *
 * Copies the dashboard and makes the web server show it.
 */
function wbDashboard()
{
    global $root, $fs, $say;
    $www = "$fs/var/www/dashboard";

    foreach (glob("$root/dashboard/www/*") as $file)
    {
        if (is_file($file))
            stWrite($www . '/' . basename($file), (string)file_get_contents($file));
    }
    $say('Copied the dashboard to ' . $www . '.');

    $nginx = "$fs/etc/nginx";
    foreach (array_merge(glob("$nginx/sites-enabled/*") ?: array(), glob("$nginx/conf.d/*.conf") ?: array()) as $file)
    {
        if (preg_match('#^\s*root\s+/var/www/dashboard\s*;#m', (string)@file_get_contents($file)))
        {
            $say('The web server shows it already.');
            return;
        }
    }
    $sock = glob('/run/php/php*-fpm.sock') ?: array();
    if (count($sock) === 0)
    {
        /* not started yet: the name follows from the installed version */
        foreach (glob('/etc/php/*/fpm') ?: array() as $d)
            $sock[] = '/run/php/php' . basename(dirname($d)) . '-fpm.sock';
    }
    if (count($sock) === 0)
        throw new RuntimeException('php-fpm is not installed');
    natsort($sock);
    $site = "# made by openmt-setup\nserver {\n    listen 80 default_server;\n" .
            (file_exists('/proc/net/if_inet6') ? "    listen [::]:80 default_server;\n" : '') . "    root /var/www/dashboard;\n" .
            "    index dashboard.html;\n    server_name _;\n\n    location / {\n        try_files \$uri \$uri/ =404;\n    }\n\n" .
            "    location ~ \\.php$ {\n        include snippets/fastcgi-php.conf;\n        fastcgi_pass unix:" . end($sock) . ";\n    }\n\n" .
            "    location ~ /\\.ht {\n        deny all;\n    }\n}\n";
    stWrite("$nginx/sites-available/openmt", $site);
    $default = "$nginx/sites-enabled/default";
    $off = is_link($default) && unlink($default);
    @mkdir("$nginx/sites-enabled", 0755, true);
    @symlink('/etc/nginx/sites-available/openmt', "$nginx/sites-enabled/openmt");
    $test = $fs === '' ? stRun(array('nginx', '-t'), 20) : array(0, '');
    if ($test[0] !== 0)
    {
        unlink("$nginx/sites-enabled/openmt");
        if ($off)
            symlink('/etc/nginx/sites-available/default', $default);
        throw new RuntimeException('The web server does not accept the new site (another one uses port 80?): ' . trim($test[1]));
    }
    if ($off)
        $say('Switched the sample page of nginx off.');
    stCtl('restart', 'nginx.service');
    $say('The web server shows the dashboard.');
}

/*
 * wbServices()
 *
 * Builds and starts the three programs that work for the dashboard as root.
 */
function wbServices()
{
    global $say;
    $list = array('tools/service_manager' => 'openmt-service-manager.service', 'tools/firmware_flasher' => 'openmt-flasher.service', 'tools/setup' => 'openmt-setup.service');

    stBuild(array('dir' => 'tools/service_manager', 'program' => 'service_manager'));
    foreach ($list as $dir => $unit)
        stInstallUnit($dir, $unit);
    stCtl('daemon-reload');
    foreach ($list as $unit)
    {
        stCtl('enable', $unit);
        stCtl('restart', $unit);
        $say(str_replace('.service', '', $unit) . ': ' . stCtl('is-active', $unit)[1]);
    }
}

/*
 * wbBase()
 *
 * Does the whole base installation.
 */
function wbBase($yes)
{
    global $root, $say, $fs;

    if (!is_file("$root/db/openmt.sql"))
        throw new RuntimeException("$root is not the OpenMT project folder");
    stPackages(array('nginx', 'php-fpm', 'php-cli', 'php-mysql', 'php-curl', 'mariadb-server', 'mariadb-client', 'libmariadb-dev',
                     'build-essential', 'cmake', 'pkg-config'));
    wbDatabase();
    wbDashboard();
    wbServices();
    if (stOwner() !== 'root')
        stRun(array('usermod', '-aG', 'dialout', stOwner()));
    $ip = preg_split('/\s+/', trim(stRun(array('hostname', '-I'), 5)[1]))[0];
    $say('');
    $say('The base is installed. The dashboard is at http://' . ($ip !== '' ? $ip : 'this-computer') . '/ and the setup page at /setup.html.');
    $say('The reflector lists and DMR IDs are loaded in the dashboard: Settings, Services, Update host lists.');
}
?>
