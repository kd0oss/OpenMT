/***************************************************************************
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 3 of the License, or     *
 *   (at your option) any later version.                                   *
 ***************************************************************************/

/*
 * mmdvm_p25scan: finds the receive frequency offset at which an MMDVM_HS hotspot board hears a P25 radio.
 *
 * The radio is keyed on P25 for the whole run.  The program puts the board in P25 mode and moves its receive frequency
 * in steps on both sides of the setting; at each step it counts the P25 voice frames the board reports and the bit errors in
 * them.  A second pass looks closer at the best place.  It only receives: nothing is transmitted, and no setting is changed.  Stop mmdvm_bridge first, it uses the same port.
 */

#include <getopt.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "bridge_common.h"
#include "tools.h"
#include "p25_func.h"

#define FRAME_START   0xE0U
#define CMD_VERSION   0x00U
#define CMD_CONFIG    0x02U
#define CMD_FREQ      0x04U
#define FRAME_P25_LDU 0x31U
#define FRAME_ACK     0x70U
#define FRAME_NAK     0x7FU
#define LDU_BYTES     216U
#define MAX_STEPS     120
#define UNREADABLE    8.0               /* percent of errors from which there is no voice in the frames: pure noise gives 10.4 */
#define SETTLE_MS     200U              /* a frame that ends this soon after a step began before it */

typedef struct
{
    int      offset;                    /* Hz from the setting */
    unsigned frames;                    /* frames whose sync the board saw */
    unsigned errors;
    unsigned bits;
} Step;

static volatile sig_atomic_t running = 1;

static int      fd = -1;
static uint8_t  rxBuf[1024];
static size_t   rxLen = 0;

static void onSignal(int sig)
{
    (void)sig;
    running = 0;
}

/*
 * readFrame()
 *
 * Waits for one frame from the board.
 *
 * Parameters:
 *   frame - Receives the frame (at least 256 bytes).
 *   until - Time (nowMs()) at which to give up.
 *
 * Returns: the length of the frame, 0 if none came in time.
 */
static size_t readFrame(uint8_t* frame, uint64_t until)
{
    while (running)
    {
        size_t skip = 0;

        while (skip < rxLen && (rxBuf[skip] != FRAME_START || (skip + 1U < rxLen && rxBuf[skip + 1U] < 3U)))
            skip++;
        rxLen -= skip;
        memmove(rxBuf, rxBuf + skip, rxLen);

        if (rxLen >= 2U && rxLen >= rxBuf[1])
        {
            size_t n = rxBuf[1];

            memcpy(frame, rxBuf, n);
            rxLen -= n;
            memmove(rxBuf, rxBuf + n, rxLen);
            return n;
        }

        uint64_t      now = nowMs();
        struct pollfd p   = {fd, POLLIN, 0};

        if (now >= until)
            return 0;
        if (poll(&p, 1, (int)(until - now)) > 0)
        {
            ssize_t n = read(fd, rxBuf + rxLen, sizeof(rxBuf) - rxLen);

            if (n > 0)
                rxLen += (size_t)n;
            else
                usleep(10000);
        }
    }
    return 0;
}

/*
 * command()
 *
 * Sends a command and waits for the board to accept it.
 *
 * Parameters:
 *   cmd - The command frame.
 *   len - Its length.
 *
 * Returns: true if the board acknowledged it.
 */
static bool command(const uint8_t* cmd, size_t len)
{
    uint8_t  f[256];
    uint64_t until = nowMs() + 1000U;
    size_t   n;

    if (write(fd, cmd, len) != (ssize_t)len)
        return false;
    while ((n = readFrame(f, until)) > 0)
    {
        if (f[2] == FRAME_ACK && n > 3U && f[3] == cmd[2])
            return true;
        if (f[2] == FRAME_NAK && n > 4U && f[3] == cmd[2])
        {
            fprintf(stderr, "The board refused command %02X, reason %u.\n", cmd[2], f[4]);
            return false;
        }
    }
    if (running)
        fprintf(stderr, "The board did not answer command %02X.\n", cmd[2]);
    return false;
}

/*
 * openBoard()
 *
 * Opens the port at the speed of the setting, or else at one the board answers at.
 *
 * Parameters:
 *   path - The device.
 *   baud - The speed of the setting.
 *
 * Returns: true if the board answered.
 */
static bool openBoard(const char* path, unsigned baud)
{
    static const uint8_t version[3] = {FRAME_START, 3U, CMD_VERSION};
    const unsigned       speeds[]   = {baud, 115200U, 460800U, 230400U, 921600U};
    uint8_t              f[256];

    for (size_t i = 0; i < sizeof(speeds) / sizeof(speeds[0]) && running; i++)
    {
        if (i > 0 && speeds[i] == baud)
            continue;
        fd = bridgeOpenSerial(path, speeds[i]);
        if (fd < 0)
            return false;
        rxLen = 0;
        for (int tries = 0; tries < 4; tries++)
        {
            uint64_t until = nowMs() + 400U;
            size_t   n;

            if (write(fd, version, sizeof(version)) != (ssize_t)sizeof(version))
                break;
            while ((n = readFrame(f, until)) > 0)
            {
                if (f[2] == CMD_VERSION && n > 4U)
                {
                    printf("Board: %.*s\n", (int)(n - 4U), (const char*)f + 4);
                    return true;
                }
            }
        }
        close(fd);
        fd = -1;
    }
    fprintf(stderr, "No answer from the board on %s. Is mmdvm_bridge stopped?\n", path);
    return false;
}

/*
 * tune()
 *
 * Puts the board in P25 mode on a receive frequency.
 *
 * Parameters:
 *   rx, tx - Frequencies in Hz.
 *
 * Returns: true if the board accepted it.
 */
static bool tune(uint32_t rx, uint32_t tx)
{
    uint8_t freq[17] = {FRAME_START, 17U, CMD_FREQ};
    /* simplex; only P25 enabled, and the mode the board is in: the same frame mmdvm_bridge sends */
    static const uint8_t config[26] =
    {
        FRAME_START, 26U, CMD_CONFIG, 0x80U, 0x08U, 10U, 4U, 0xFFU, 0U, 1U, 0U, 128U, 128U, 128U, 128U, 128U, 128U, 128U,
        128U, 4U, 128U, 128U, 5U, 5U, 128U, 5U
    };

    for (unsigned i = 0U; i < 4U; i++)
    {
        freq[4U + i]  = (uint8_t)(rx >> (8U * i));
        freq[8U + i]  = (uint8_t)(tx >> (8U * i));
        freq[13U + i] = (uint8_t)(tx >> (8U * i));
    }
    freq[12] = 255U;

    /* the frequency is used when the radio is set up, which the configuration does */
    return command(freq, sizeof(freq)) && command(config, sizeof(config));
}

static double ber(const Step* s)
{
    return s->bits > 0U ? 100.0 * s->errors / s->bits : 100.0;
}

/*
 * hearAt()
 *
 * Counts the P25 frames at one offset, and prints them.
 *
 * Parameters:
 *   s      - The step; its offset is set, the rest is filled in.
 *   rx, tx - The frequencies of the settings.
 *   wait   - How long to listen, in milliseconds.
 *
 * Returns: false if the board did not accept the frequency.
 */
static bool hearAt(Step* s, uint32_t rx, uint32_t tx, int wait)
{
    uint8_t  f[256];
    uint64_t from, until;
    size_t   n;

    s->frames = s->errors = s->bits = 0U;
    if (!tune((uint32_t)((int64_t)rx + s->offset), tx))
        return false;

    from  = nowMs() + SETTLE_MS;
    until = from + (uint64_t)wait;
    while ((n = readFrame(f, until)) > 0)
    {
        /* The flag in f[3] is 1 when the sync of the frame was seen.  A board that was following a call goes on for up to
           three frames after it was moved to another frequency; those have no sync and say nothing about this one. */
        if (nowMs() < from || n < 5U || f[3] != 1U)
            continue;
        if (f[2] == FRAME_P25_LDU && n >= 4U + LDU_BYTES)
        {
            s->frames++;
            s->errors += p25RegenerateLDU(f + 4, false);
            s->bits   += P25_FEC_BITS_PER_LDU;
        }
    }

    if (s->bits > 0U)
        printf("%+8d %8u %7.1f%%%s\n", s->offset, s->frames, ber(s), ber(s) >= UNREADABLE ? "  sync only" : "");
    else
        printf("%+8d %8u %8s\n", s->offset, s->frames, "-");
    fflush(stdout);
    return true;
}

/* Which of two steps heard the radio better */
static bool better(const Step* a, const Step* b)
{
    bool readA = a->frames > 0U && ber(a) < UNREADABLE;
    bool readB = b->frames > 0U && ber(b) < UNREADABLE;

    if (readA != readB)
        return readA;
    if (readA)
        return ber(a) < ber(b);
    return a->frames > b->frames;
}

static int byOffset(const void* a, const void* b)
{
    return ((const Step*)a)->offset - ((const Step*)b)->offset;
}

static void usage(const char* prog)
{
    fprintf(stderr, "Usage: %s [-m modem_name] [-r range_hz] [-t step_hz] [-w ms]\n"
                    "  -m  modem name in the database (default modem1)\n"
                    "  -r  how far to go on both sides of rxFrequency (default 3000)\n"
                    "  -t  size of a step (default 250)\n"
                    "  -w  time at each step (default 1100 ms)\n", prog);
}

int main(int argc, char** argv)
{
    char     name[32] = "modem1";
    char     port[32] = "", baud[16] = "", rxText[16] = "", txText[16] = "";
    char     path[64];
    int      range = 3000, step = 250, wait = 1100, opt, count = 0;
    Step     steps[MAX_STEPS];
    int      best = 0, high, low, fine, coarse;
    uint32_t rx, tx;

    while ((opt = getopt(argc, argv, "m:r:t:w:h")) != -1)
    {
        switch (opt)
        {
            case 'm': snprintf(name, sizeof(name), "%s", optarg); break;
            case 'r': range = atoi(optarg); break;
            case 't': step = atoi(optarg); break;
            case 'w': wait = atoi(optarg); break;
            default:  usage(argv[0]); return opt == 'h' ? 0 : 1;
        }
    }
    if (step < 10 || range < step || range > 10000 || 2 * (range / step) + 1 + 8 > MAX_STEPS || wait < 500 || wait > 10000)
    {
        usage(argv[0]);
        return 1;
    }
    if (access("/dev/mmdvm0", F_OK) == 0)
    {
        fprintf(stderr, "mmdvm_bridge is running (/dev/mmdvm0 exists). Stop it first: sudo systemctl stop modem-host mmdvm-bridge\n");
        return 1;
    }

    readHostConfigN(name, "config", "port", port, sizeof(port));
    readHostConfigN(name, "config", "baud", baud, sizeof(baud));
    readHostConfigN(name, "config", "rxFrequency", rxText, sizeof(rxText));
    readHostConfigN(name, "config", "txFrequency", txText, sizeof(txText));
    rx = (uint32_t)strtoul(rxText, NULL, 10);
    tx = (uint32_t)strtoul(txText, NULL, 10);
    if (port[0] == '\0' || rx == 0U || tx == 0U)
    {
        fprintf(stderr, "Could not read port, rxFrequency and txFrequency of %s from the database.\n", name);
        return 1;
    }

    signal(SIGINT, onSignal);
    signal(SIGTERM, onSignal);
    snprintf(path, sizeof(path), "/dev/%s", port);
    if (!openBoard(path, atoi(baud) > 0 ? (unsigned)atoi(baud) : 115200U))
        return 1;

    /* from the setting outwards, so a small offset is found at once */
    steps[count++].offset = 0;
    for (int o = step; o <= range; o += step)
    {
        steps[count++].offset = o;
        steps[count++].offset = -o;
    }

    printf("Receive frequency %u Hz. Key the radio on P25 now and keep it keyed for %d seconds.\n", rx, 4 + (count + 8) * (wait + 300) / 1000);
    for (int i = 3; i > 0 && running; i--)
        sleep(1);
    printf("%8s %8s %8s\n", "offset", "syncs", "errors");

    coarse = count;
    for (int i = 0; i < coarse && running; i++)
    {
        if (!hearAt(&steps[i], rx, tx, wait))
        {
            close(fd);
            return 1;
        }
        if (better(&steps[i], &steps[best]))
            best = i;
    }
    if (steps[best].frames == 0U)
    {
        close(fd);
        printf("\nNo P25 sync at any offset. If the radio was keyed on P25 all the time, the frequency is not the reason.\n");
        return 2;
    }

    /* closer around the best place; the offsets in between were not tried yet */
    fine = step / 5;
    printf("Closer around %+d Hz:\n", steps[best].offset);
    for (int k = 1, middle = steps[best].offset; k <= 4 && running; k++)
    {
        for (int sign = 1; sign >= -1 && running; sign -= 2)
        {
            steps[count].offset = middle + sign * k * fine;
            if (!hearAt(&steps[count], rx, tx, wait))
                break;
            if (better(&steps[count], &steps[best]))
                best = count;
            count++;
        }
    }
    close(fd);

    if (ber(&steps[best]) >= UNREADABLE)
    {
        printf("\nThe board heard P25 syncs near %+d Hz, but could not read the voice in any frame.%s\n", steps[best].offset,
               abs(steps[best].offset) >= range - step ? " That is at the end of the range: try a larger -r." : "");
        return 3;
    }

    /* the middle of the neighbouring offsets that are about as good as the best one */
    {
        Step top = steps[best];
        int  at  = 0;
        int  a, b;

        qsort(steps, (size_t)count, sizeof(steps[0]), byOffset);
        while (steps[at].offset != top.offset)
            at++;
        for (a = at; a > 0 && steps[a - 1].frames > 0U && ber(&steps[a - 1]) <= ber(&top) + 0.5; a--) {}
        for (b = at; b < count - 1 && steps[b + 1].frames > 0U && ber(&steps[b + 1]) <= ber(&top) + 0.5; b++) {}
        low  = steps[a].offset;
        high = steps[b].offset;
        printf("\nBest offset: %+d Hz (%.1f%% errors), rxFrequency %u\n", (high + low) / 2, ber(&top),
               (uint32_t)((int64_t)rx + (high + low) / 2));
    }
    return 0;
}
