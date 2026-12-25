/***************************************************************************
 *   Copyright (C) 2026 by Rick KD0OSS                                     *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 3 of the License, or     *
 *   (at your option) any later version.                                   *
 ***************************************************************************/

/*
 * openmt_bridge: bridge between Modem_Host and the OpenMT sample modem
 * firmware (stream type SAMPLE: frames 0x61, length, type|connection, payload).
 *
 * The bridge
 *   - keeps its settings in the database and creates the missing ones,
 *   - opens the real serial port ("port" and "baud") and makes the virtual
 *     port Modem_Host connects to,
 *   - sends the modem its 196 byte SET_CONFIG frame (duplex, invert flags,
 *     RX level) and asks for the firmware version, when the host starts and
 *     again when the settings change,
 *   - passes the modem's bytes to the host as they come, and the host's
 *     frames to the modem one whole frame at a time, so a control frame
 *     of the host can be told from frame data.
 *
 * Control frames of the host: see tools/bridge_common.h.  HOST_UP and
 * RELOAD both send the configuration again; the rest are not needed by this
 * modem and are ignored.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <libgen.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "bridge_common.h"
#include "tools.h"

#define OPENMT_START      0x61U
#define OPENMT_SET_CONFIG 0x20U
#define OPENMT_SET_MODE   0x30U
#define OPENMT_ADD_MODE   0x40U
#define OPENMT_DEL_MODE   0x50U
#define OPENMT_GET_VERSION 0xD0U
#define OPENMT_TX_TIMING  0xB0U
#define OPENMT_SAMP_DATA  0x70U     /* host to modem: samples to transmit */
#define OPENMT_SAMP_EOT   0x00U     /* host to modem: end of the transmission */
#define CONFIG_FRAME      196U
#define MAX_CONN          16U

static char      modemName[10] = "modem1";
static int       modemFd = -1;
static int       ptyFd   = -1;
static volatile sig_atomic_t running = 1;

static uint8_t   hostBuf[2048];
static size_t    hostLen = 0;
static uint8_t   modemBuf[2048];
static size_t    modemLen = 0;

/* The host tells the name of each connection (MODE_CONN); the frames of the
 * modem carry the connection in the low nibble of the type byte. */
static char      connName[MAX_CONN][12];

/* Transmit watchdog.  The bridge follows the host's transmission: SAMP_DATA frames start it, SAMP_EOT ends it.  The modem unkeys
 * itself when the data stops, but nothing ends a transmission whose end frame never arrived while data keeps coming, and the host's
 * own timeout (SET_MODE idle) is never passed on to this modem type.  So
 *   txTimeout (seconds, default 300, 0 = off): the longest a transmission may last.  Then the modem is sent an end of
 *       transmission and the host's sample frames are dropped until it sends its end frame or pauses for TX_RESUME_MS.
 *   txStall (milliseconds, default 1000, 0 = off): no sample frame for this long while transmitting: the end frame was lost,
 *       and the modem is sent one.
 * A frame the host started and never finished is dropped after PARTIAL_MS. */
#define TX_TIMEOUT_DEFAULT_S 300U
#define TX_STALL_DEFAULT_MS  1000U
#define TX_RESUME_MS         500U
#define PARTIAL_MS           250U
static unsigned  txTimeoutMs = TX_TIMEOUT_DEFAULT_S * 1000U;
static unsigned  txStallMs   = TX_STALL_DEFAULT_MS;
static bool      txActive    = false;   /* the host is transmitting */
static bool      txDropping  = false;   /* the transmission was cut off: drop its sample frames */
static uint64_t  txStart     = 0;
static uint64_t  txLastData  = 0;
static uint64_t  hostLastRx  = 0;       /* when bytes last came from the host */

/*
 * rd()
 *
 * Reads one setting of the modem into out ("" if there is none).
 *
 * Parameters:
 *   key  - Setting name in the "config" section.
 *   out  - Receives the value.
 *   size - Size of out.
 *
 * Returns: nothing.
 */
static void rd(const char* key, char* out, size_t size)
{
    out[0] = '\0';
    readHostConfigN(modemName, "config", key, out, size);
}

/*
 * writeAll()
 *
 * Writes bytes to the modem, waiting if its port is busy.
 *
 * Parameters:
 *   buf - Bytes.
 *   len - Number of bytes.
 *
 * Returns: true if everything was written.
 */
static bool writeAll(const uint8_t* buf, size_t len)
{
    size_t done = 0;

    bridgeWaitTxEmpty(modemFd);        /* PL011 driver race, see bridge_common.h */
    while (done < len)
    {
        ssize_t n = write(modemFd, buf + done, len - done);

        if (n > 0)
        {
            done += (size_t)n;
        }
        else if (n < 0 && (errno == EAGAIN || errno == EINTR))
        {
            struct pollfd p = {modemFd, POLLOUT, 0};

            if (poll(&p, 1, 1000) <= 0)
                return false;
        }
        else
        {
            return false;
        }
    }
    return true;
}

/*
 * createDefaults()
 *
 * Creates the settings that do not exist yet, with their defaults.
 *
 * Parameters: none.
 *
 * Returns: nothing.
 */
static void createDefaults(void)
{
    bridgeDefault(modemName, "port", "ttyAMA0");
    bridgeDefault(modemName, "baud", "921600");
    bridgeDefault(modemName, "mode", "simplex");
    bridgeDefault(modemName, "rxInvert", "false");
    bridgeDefault(modemName, "txInvert", "true");
    bridgeDefault(modemName, "pttInvert", "false");
    bridgeDefault(modemName, "rxLevel", "100");
    bridgeDefault(modemName, "txTimeout", "300");
    bridgeDefault(modemName, "txStall", "1000");
}

/*
 * loadTxLimits()
 *
 * Reads txTimeout (seconds) and txStall (milliseconds); 0 turns a limit off, a missing value is the default.
 *
 * Parameters: none.
 *
 * Returns: nothing.
 */
static void loadTxLimits(void)
{
    char tmp[16];

    rd("txTimeout", tmp, sizeof(tmp));
    txTimeoutMs = (tmp[0] >= '0' && tmp[0] <= '9') ? (unsigned)atoi(tmp) * 1000U : TX_TIMEOUT_DEFAULT_S * 1000U;
    rd("txStall", tmp, sizeof(tmp));
    txStallMs = (tmp[0] >= '0' && tmp[0] <= '9') ? (unsigned)atoi(tmp) : TX_STALL_DEFAULT_MS;
}

/*
 * endTx()
 *
 * Sends the modem an end of transmission and notes that the transmission is over.
 *
 * Parameters:
 *   why - Reason, for the log.
 *
 * Returns: nothing.
 */
static void endTx(const char* why)
{
    static const uint8_t eot[3] = {OPENMT_START, 0x03, OPENMT_SAMP_EOT};

    fprintf(stderr, "openmt_bridge: %s. Ending the transmission (it lasted %u ms, last sample frame %u ms ago).\n", why,
            (unsigned)(nowMs() - txStart), (unsigned)(nowMs() - txLastData));
    if (!writeAll(eot, sizeof(eot)))
        fprintf(stderr, "openmt_bridge: could not send the end of transmission to the modem\n");
    txActive = false;
}

/*
 * checkTx()
 *
 * Called about every 100 ms: ends a transmission that has gone on too long or whose sample frames stopped without an end frame,
 * and drops a host frame that was never finished.
 *
 * Parameters: none.
 *
 * Returns: nothing.
 */
static void checkTx(void)
{
    uint64_t t = nowMs();

    if (txActive && txTimeoutMs != 0 && t - txStart >= txTimeoutMs)
    {
        endTx("TX timeout");
        txDropping = true;
    }
    else if (txActive && txStallMs != 0 && t - txLastData >= txStallMs)
    {
        endTx("no sample frames and no end of transmission");
    }
    if (txDropping && t - txLastData >= TX_RESUME_MS)
        txDropping = false;
    if (hostLen > 0 && t - hostLastRx >= PARTIAL_MS)
    {
        fprintf(stderr, "openmt_bridge: dropped %zu bytes of an unfinished host frame\n", hostLen);
        hostLen = 0;
    }
}

/*
 * sendConfig()
 *
 * Sends the modem its SET_CONFIG frame: bit 0 duplex, bit 1 RX invert, bit 2
 * TX invert, bit 3 PTT invert, then the RX level.
 *
 * Parameters:
 *   askVersion - Also ask for the firmware version.  The modem sends it by
 *                itself only the first time it is configured after a reset,
 *                so a host that starts later would never see it.
 *
 * Returns: nothing.
 */
static void sendConfig(bool askVersion)
{
    uint8_t buf[CONFIG_FRAME];
    char    tmp[16];

    memset(buf, 0, sizeof(buf));
    buf[0] = OPENMT_START;
    buf[1] = (uint8_t)CONFIG_FRAME;
    buf[2] = OPENMT_SET_CONFIG;

    rd("mode", tmp, sizeof(tmp));
    if (strcasecmp(tmp, "duplex") == 0)
        buf[3] |= 0x01U;
    rd("rxInvert", tmp, sizeof(tmp));
    if (strcasecmp(tmp, "true") == 0)
        buf[3] |= 0x02U;
    rd("txInvert", tmp, sizeof(tmp));
    if (strcasecmp(tmp, "true") == 0)
        buf[3] |= 0x04U;
    rd("pttInvert", tmp, sizeof(tmp));
    if (strcasecmp(tmp, "true") == 0)
        buf[3] |= 0x08U;
    rd("rxLevel", tmp, sizeof(tmp));
    buf[4] = (uint8_t)(tmp[0] ? atoi(tmp) : 100);

    if (!writeAll(buf, sizeof(buf)))
        fprintf(stderr, "openmt_bridge: could not send the configuration to the modem\n");
    else
        fprintf(stderr, "openmt_bridge: configuration sent: %s, rxInvert %s, txInvert %s, pttInvert %s, rxLevel %u\n",
                (buf[3] & 0x01U) ? "duplex" : "simplex", (buf[3] & 0x02U) ? "on" : "off",
                (buf[3] & 0x04U) ? "on" : "off", (buf[3] & 0x08U) ? "on" : "off", (unsigned)buf[4]);

    if (askVersion)
    {
        static const uint8_t getVersion[3] = {OPENMT_START, 0x03, OPENMT_GET_VERSION};

        if (!writeAll(getVersion, sizeof(getVersion)))
            fprintf(stderr, "openmt_bridge: could not ask the modem for its firmware version\n");
    }
}

/*
 * processHost()
 *
 * Takes whole frames from the bytes received from the host.  Control frames
 * are carried out, OpenMT frames go on to the modem, anything else is
 * dropped one byte at a time until a frame start is found.  A partly
 * received frame stays in the buffer.
 *
 * Parameters: none.
 *
 * Returns: nothing.
 */
static void processHost(void)
{
    size_t pos = 0;

    while (pos < hostLen)
    {
        const uint8_t* p    = hostBuf + pos;
        size_t         left = hostLen - pos;

        if (p[0] == BRIDGE_CTL_START)
        {
            uint8_t        type;
            const uint8_t* payload;
            size_t         plen;
            bool           more;
            size_t         used = bridgeCtlParse(p, left, &type, &payload, &plen, &more);

            if (used > 0)
            {
                if (type == BRIDGE_CTL_MODE_CONN && plen >= 2 && payload[0] < MAX_CONN)
                {
                    size_t n = plen - 1 < sizeof(connName[0]) - 1 ? plen - 1 : sizeof(connName[0]) - 1;

                    memcpy(connName[payload[0]], payload + 1, n);
                    connName[payload[0]][n] = '\0';
                }
                else if (type == BRIDGE_CTL_HOST_UP)
                {
                    memset(connName, 0, sizeof(connName));
                    txActive   = false;
                    txDropping = false;
                    fprintf(stderr, "openmt_bridge: host started, registrations cleared\n");
                    loadTxLimits();
                    sendConfig(true);
                }
                else if (type == BRIDGE_CTL_RELOAD)
                {
                    loadTxLimits();
                    sendConfig(false);
                }
                else if (type == BRIDGE_CTL_COMMAND)
                    bridgeAckUnsupported(modemName);
                pos += used;
            }
            else if (more)
            {
                break;
            }
            else
            {
                pos++;
            }
        }
        else if (p[0] == OPENMT_START)
        {
            if (left < 2)
                break;
            if (p[1] < 3)
            {
                pos++;
                continue;
            }
            if (left < p[1])
                break;
            uint8_t frameType = p[2] & 0xf0U;

            /* ADD_MODE and DEL_MODE go to the modem, as the host always sent them to this modem type: the modem
             * answers them, and it may use the mode block (the DSP settings of the mode).  SET_MODE (select a mode,
             * or idle) was never sent to this modem type, so it is not passed on. */
            if (frameType == OPENMT_SAMP_DATA)
            {
                uint64_t t = nowMs();

                txLastData = t;
                if (txDropping)
                {
                    pos += p[1];            /* the transmission was cut off: nothing more of it goes to the modem */
                    continue;
                }
                if (!txActive)
                {
                    txActive = true;
                    txStart  = t;
                }
            }
            else if (frameType == OPENMT_SAMP_EOT)
            {
                txActive   = false;
                txDropping = false;
            }
            if (frameType != OPENMT_SET_MODE && !writeAll(p, p[1]))
                fprintf(stderr, "openmt_bridge: write to the modem failed\n");
            pos += p[1];
        }
        else
        {
            pos++;
        }
    }
    if (pos > 0)
    {
        memmove(hostBuf, hostBuf + pos, hostLen - pos);
        hostLen -= pos;
    }
}

/*
 * writePty()
 *
 * Passes bytes to the virtual port the host reads, keeping the rest of a
 * partial write instead of losing it.  A reader that is gone loses the bytes,
 * as on a real port.
 *
 * Parameters:
 *   buf - Bytes.
 *   len - Number of bytes.
 *
 * Returns: nothing.
 */
static void writePty(const uint8_t* buf, size_t len)
{
    size_t done = 0;

    while (done < len)
    {
        ssize_t n = write(ptyFd, buf + done, len - done);

        if (n > 0)
        {
            done += (size_t)n;
        }
        else if (n < 0 && errno == EINTR)
        {
            continue;
        }
        else if (n < 0 && errno == EAGAIN)
        {
            struct pollfd p = {ptyFd, POLLOUT, 0};

            if (poll(&p, 1, 20) <= 0)
                return;
        }
        else
        {
            return;
        }
    }
}

/*
 * processModem()
 *
 * Passes the bytes received from the modem on to the host.  A TX timing
 * report (0xB0) is only of use to the DMR service, which tells its two time
 * slots apart by it, and other services take it for a frame of their own, so
 * it is passed on only when a connection named DMR exists, marked with that connection's number.  Every
 * other byte goes on unchanged.  A partly received frame waits for the rest.
 *
 * Parameters:
 *   flush - true to pass on a partial frame as well (the modem went quiet).
 *
 * Returns: nothing.
 */
static void processModem(bool flush)
{
    size_t pos  = 0;
    size_t sent = 0;        /* bytes before this are passed on */

    while (pos < modemLen)
    {
        const uint8_t* p    = modemBuf + pos;
        size_t         left = modemLen - pos;

        if (p[0] != OPENMT_START)
        {
            pos++;
            continue;
        }
        if (left < 3)
            break;
        if (p[1] < 3)
        {
            pos++;
            continue;
        }
        if (left < p[1])
            break;
        if ((p[2] & 0xf0U) == OPENMT_TX_TIMING)
        {
            /* The modem does not say whose report it is (its connection number is 0).  The report is for the DMR
             * connection: it is marked with that connection's number, so the host hands it to that service alone.
             * With no DMR connection nobody wants it and it is dropped. */
            int dmr = -1;

            for (unsigned i = 0; i < MAX_CONN; i++)
            {
                if (connName[i][0] != '\0' && strcasecmp(connName[i], "DMR") == 0)
                {
                    dmr = (int)i;
                    break;
                }
            }
            if (dmr >= 0)
            {
                static bool told;

                if (!told)
                {
                    told = true;
                    fprintf(stderr, "openmt_bridge: first TX timing report goes to connection %d (DMR)\n", dmr);
                }
                modemBuf[pos + 2] = (uint8_t)(OPENMT_TX_TIMING | (unsigned)dmr);
            }
            else
            {
                static bool told;

                if (!told)
                {
                    told = true;
                    fprintf(stderr, "openmt_bridge: TX timing report dropped, no connection named DMR is registered "
                                    "(it is told again after the host restarts)\n");
                }
                if (pos > sent)
                    writePty(modemBuf + sent, pos - sent);
                sent = pos + p[1];
            }
        }
        pos += p[1];
    }
    if (flush)
        pos = modemLen;
    if (pos > sent)
        writePty(modemBuf + sent, pos - sent);
    if (pos > 0)
    {
        memmove(modemBuf, modemBuf + pos, modemLen - pos);
        modemLen -= pos;
    }
}

static void onSignal(int sig)
{
    (void)sig;
    running = 0;
}

static void usage(const char* prog)
{
    fprintf(stderr, "usage: %s [-n modem_name] [-l /dev/link]\n", prog);
}

/*
 * main()
 *
 * Entry point: reads the settings, opens the modem and the virtual port,
 * publishes the stream type and relays until stopped.
 *
 * Returns: 0 on a normal exit, 1 if start-up failed.
 */
int main(int argc, char** argv)
{
    const char* link = "/dev/openmt0";
    char        slave[256];
    char        devPath[64];
    char        port[32] = "";
    char        tmp[16];
    int         opt;

    while ((opt = getopt(argc, argv, "n:l:h")) != -1)
    {
        if (opt == 'n')
            snprintf(modemName, sizeof(modemName), "%s", optarg);
        else if (opt == 'l')
            link = optarg;
        else
        {
            usage(argv[0]);
            return opt == 'h' ? 0 : 1;
        }
    }

    signal(SIGINT, onSignal);
    signal(SIGTERM, onSignal);
    signal(SIGPIPE, SIG_IGN);

    createDefaults();
    rd("port", port, sizeof(port));
    if (port[0] == '\0')
        snprintf(port, sizeof(port), "ttyAMA0");
    rd("baud", tmp, sizeof(tmp));

    snprintf(devPath, sizeof(devPath), "/dev/%s", port);
    modemFd = bridgeOpenSerial(devPath, (unsigned)atoi(tmp));
    if (modemFd < 0)
        return 1;

    ptyFd = bridgeOpenPty(link, slave, sizeof(slave));
    if (ptyFd < 0)
        return 1;
    fcntl(ptyFd, F_SETFL, fcntl(ptyFd, F_GETFL) | O_NONBLOCK);

    {
        char linkCopy[128];

        snprintf(linkCopy, sizeof(linkCopy), "%s", link);
        bridgePublishPort(modemName, basename(linkCopy));
    }
    bridgePublishStreamType(modemName, STREAM_SAMPLE);
    bridgePublishCaps(modemName, true, 12, false);
    fprintf(stderr, "openmt_bridge: %s at %s baud, host port %s -> %s\n", devPath, tmp, link, slave);

    loadTxLimits();
    sendConfig(false);

    while (running)
    {
        struct pollfd fds[2] = {{modemFd, POLLIN, 0}, {ptyFd, POLLIN, 0}};

        if (poll(fds, 2, 100) < 0 && errno != EINTR)
            break;

        if (fds[0].revents & (POLLIN | POLLERR | POLLHUP))
        {
            ssize_t n = read(modemFd, modemBuf + modemLen, sizeof(modemBuf) - modemLen);

            if (n < 0 && errno != EAGAIN && errno != EINTR)
            {
                fprintf(stderr, "openmt_bridge: modem port error: %s\n", strerror(errno));
                break;
            }
            if (n > 0)
            {
                modemLen += (size_t)n;
                processModem(modemLen == sizeof(modemBuf));
            }
        }
        else if (modemLen > 0)
        {
            processModem(true);         /* quiet: a partial frame will not be completed */
        }
        if (fds[1].revents & POLLIN)
        {
            ssize_t n = read(ptyFd, hostBuf + hostLen, sizeof(hostBuf) - hostLen);

            if (n > 0)
            {
                hostLen += (size_t)n;
                hostLastRx = nowMs();
                processHost();
            }
            else if (hostLen == sizeof(hostBuf))
            {
                hostLen = 0;
            }
        }
        checkTx();
    }

    close(modemFd);
    close(ptyFd);
    unlink(link);
    return 0;
}
