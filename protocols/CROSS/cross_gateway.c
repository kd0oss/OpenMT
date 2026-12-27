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
 * DMR cross mode gateway: lets a DMR radio use YSF (DN) and NXDN reflectors.
 *
 * It stands between dmr_gateway and the networks.  dmr_gateway logs in here as
 * if this were a DMR master (settings BM_Address 127.0.0.1 and BM_Port 62040),
 * so dmr_host and dmr_gateway need no change:
 *
 *                                         mode DMR   --> the DMR master
 *   dmr_host <-> dmr_gateway <-> here --- mode YSF   --> a YSF reflector
 *                                         mode NXDN  --> an NXDN reflector
 *
 * In mode DMR the packets are passed on unchanged, both ways: the log in is
 * between dmr_gateway and the master.  In the other modes this program is the
 * master, and moves the voice bits from one mode to the other (cross_func.c).
 * No AMBE hardware is needed.
 *
 * The settings are in the database, module CROSS, and shown on the
 * Miscellaneous tab of the dashboard.  A change is used within a few seconds.
 *
 * Threads: main() does all the network traffic; dbThread() does the slow
 * database work (settings, link status).
 *
 * Not included: YSF full rate voice (VW), FCS rooms, text messages, and the
 * other direction (a YSF or NXDN radio on a DMR network).
 */

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <mysql.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <tools.h>
#include <unistd.h>

#include "../DMR/dmr_func.h"
#include "../NXDN/nxdn_func.h"
#include "cross_func.h"

#define VERSION "2026-12-25"

#define MODULE              "CROSS"
#define LISTEN_PORT         62040       /* + modem - 1, on 127.0.0.1 only              */
#define DMRD_LENGTH         55U         /* Homebrew voice or data packet               */
#define POLL_INTERVAL_MS    5000U       /* to the reflector                            */
#define LOST_TIMEOUT_MS     60000U      /* no answer to the polls                      */
#define CALL_TIMEOUT_MS     1500U       /* a call without packets is over              */
#define OTHER_CALL_MS       400U        /* the first of two callers is heard to its end */
#define BURST_MS            60U
#define QUEUE_BLOCKS        128U        /* voice for the radio, 20 ms each             */
#define PLAYOUT_BLOCKS      12U         /* collected before the radio is sent anything */
#define NET_SLOT            0U          /* entry of slotData[] used here               */

/* frame type bits of a DMRD packet */
#define HB_VOICE_SYNC       0x10U
#define HB_DATA             0x20U

typedef enum
{
    MODE_DMR,
    MODE_YSF,
    MODE_NXDN
} CrossMode;

typedef struct
{
    CrossMode          mode;
    char               name[20];        /* reflector as in the reflectors table        */
    struct sockaddr_in peer;            /* the master or the reflector                 */
    bool               ready;           /* its address is known                        */
    char               callsign[11];
    uint32_t           dmrId;           /* own id, also for callers that are not known */
    uint8_t            colorCode;
    uint32_t           talkGroup;       /* for calls to the radio                      */
    uint8_t            slot;
    uint16_t           nxdnTG;
    uint16_t           nxdnId;          /* own id                                      */
    uint8_t            nxdnRAN;
} Settings;

/* A call from the radio */
typedef struct
{
    bool         active;
    bool         sent;                  /* false: there is no way to pass it on        */
    uint32_t     stream;
    uint32_t     lastStream;
    uint64_t     endMs;
    uint64_t     lastMs;
    char         call[11];
    uint16_t     nxdnId;
    uint8_t      v[CROSS_YSF_BLOCKS][CROSS_VOICE];
    unsigned int n;
    unsigned int count;
} UpCall;

/* A call from the reflector */
typedef struct
{
    bool         active;
    bool         started;               /* the radio has been sent the first burst     */
    bool         over;                  /* the caller is done, the rest is sent        */
    char         who[12];
    uint32_t     src;
    uint32_t     dst;
    uint8_t      slot;
    uint32_t     stream;
    uint8_t      seq;
    unsigned int headers;
    unsigned int burst;                 /* next voice burst, 0 = A to 5 = F            */
    unsigned int count;                 /* YSF frame counter + 1, 0 = no frame yet     */
    uint64_t     firstMs;
    uint64_t     lastMs;
    uint64_t     nextMs;
    uint8_t      q[QUEUE_BLOCKS][CROSS_VOICE];
    unsigned int head;
    unsigned int n;
} DownCall;

static uint8_t modemId       = 1;
static char modemName[10]    = "modem1";
static bool debugM           = false;
static volatile sig_atomic_t running = 1;

static pthread_mutex_t setMutex = PTHREAD_MUTEX_INITIALIZER;
static Settings newSet;                 /* by dbThread(), taken over by main()         */
static bool newSetReady      = false;
static uint32_t saveTG       = 0;       /* for dbThread(): the radio's talk group      */
static uint8_t saveSlot      = 0;
static bool linked           = false;   /* for dbThread(): shown on the dashboard      */

static Settings set;
static int gwFd              = -1;      /* dmr_gateway                                 */
static int netFd             = -1;      /* the master or the reflector                 */
static struct sockaddr_in gwAddr;
static bool gwKnown          = false;
static bool gwLoggedIn       = false;
static uint8_t gwId[4];
static uint64_t pollMs       = 0;
static uint64_t answerMs     = 0;
static uint32_t passStream[2] = {0, 0}; /* calls of the master that go on, per slot    */
static uint32_t radioTG      = 0;       /* the last talk group and slot the radio used */
static uint8_t radioSlot     = 0;
static UpCall up;
static DownCall down;                   /* the call that is sent to the radio          */
static DownCall waiting;                /* the next one, while the end of it is sent   */
static DownCall* in          = &down;   /* the one that packets are taken for          */

/*
 * onSignal()
 *
 * Asks the program to end.
 *
 * Parameters:
 *   sig - The signal, not used.
 *
 * Returns: nothing.
 */
static void onSignal(int sig)
{
    (void)sig;
    running = 0;
}

/* ------------------------------------------------------------------------- */
/* Database                                                                  */
/* ------------------------------------------------------------------------- */

/*
 * dbLookup()
 *
 * Runs a query and gives the first column of the first row.
 *
 * Parameters:
 *   query - The query.  It must not contain text from outside that was not checked.
 *   value - Receives the text, empty if there is no row.
 *   size  - Size of value.
 *
 * Returns: true if a row was found.
 */
static bool dbLookup(const char* query, char* value, size_t size)
{
    char dbhost[128]     = "localhost";
    char passwd[128]     = "";
    unsigned int timeout = 2;
    bool found           = false;

    value[0] = '\0';
    readConfig("database", "host", dbhost);
    readConfig("database", "passwd", passwd);

    MYSQL* conn = mysql_init(NULL);
    if (conn == NULL)
        return false;

    mysql_options(conn, MYSQL_OPT_CONNECT_TIMEOUT, &timeout);
    mysql_options(conn, MYSQL_OPT_READ_TIMEOUT, &timeout);

    if (mysql_real_connect(conn, dbhost, dbUser(), passwd, "modem_host", 0, NULL, 0) != NULL && mysql_query(conn, query) == 0)
    {
        MYSQL_RES* result = mysql_store_result(conn);
        if (result != NULL)
        {
            MYSQL_ROW row = mysql_fetch_row(result);
            if (row != NULL && row[0] != NULL)
            {
                snprintf(value, size, "%s", row[0]);
                found = true;
            }
            mysql_free_result(result);
        }
    }
    else if (debugM)
        fprintf(stderr, "Database: %s\n", mysql_error(conn));

    mysql_close(conn);
    return found;
}

/*
 * cachedLookup()
 *
 * Looks up a caller, and remembers the last 64 answers so that a call does
 * not have to wait for the database again.
 *
 * Parameters:
 *   format - The query with one %s.
 *   key    - Text for the %s: letters and digits only.
 *   value  - Receives the answer, up to 11 characters, empty if there is none.
 *
 * Returns: nothing.
 */
static void cachedLookup(const char* format, const char* key, char value[12])
{
    static struct
    {
        const char* format;
        char        key[12];
        char        value[12];
        uint64_t    ms;
    } cache[64];
    static unsigned int next = 0;
    char query[200];

    for (unsigned int i = 0U; i < 64U; i++)
    {
        if (cache[i].format == format && strcmp(cache[i].key, key) == 0 && nowMs() - cache[i].ms < 3600000U)
        {
            strcpy(value, cache[i].value);
            return;
        }
    }

    snprintf(query, sizeof(query), format, key);
    dbLookup(query, value, 12);

    cache[next].format = format;
    snprintf(cache[next].key, sizeof(cache[next].key), "%s", key);
    snprintf(cache[next].value, sizeof(cache[next].value), "%s", value);
    cache[next].ms = nowMs();
    next = (next + 1U) % 64U;
}

static const char* const CALL_OF_DMR  = "SELECT Callsign FROM dmr_ids WHERE DMR_Id = %s LIMIT 1";
static const char* const DMR_OF_CALL  = "SELECT DMR_Id FROM dmr_ids WHERE Callsign = '%s' ORDER BY DMR_Id LIMIT 1";
static const char* const CALL_OF_NXDN = "SELECT Callsign FROM nxdn_ids WHERE NXDN_Id = %s LIMIT 1";
static const char* const NXDN_OF_CALL = "SELECT NXDN_Id FROM nxdn_ids WHERE Callsign = '%s' ORDER BY NXDN_Id LIMIT 1";

/*
 * plainCall()
 *
 * Copies the callsign at the start of a text: "KD0OSS-ND" and "KD0OSS/RICK"
 * give KD0OSS.
 *
 * Parameters:
 *   text - The text.
 *   size - Its length.
 *   out  - Receives the callsign in capitals, up to 10 characters.
 *
 * Returns: nothing.
 */
static void plainCall(const char* text, size_t size, char out[11])
{
    size_t n = 0;

    while (n < size && n < 10U && isalnum((unsigned char)text[n]))
    {
        out[n] = (char)toupper((unsigned char)text[n]);
        n++;
    }
    out[n] = '\0';
}

/*
 * settingNumber()
 *
 * Reads a setting that is a number.
 *
 * Parameters:
 *   module - Module of the setting.
 *   key    - Name of the setting.
 *
 * Returns: The number, 0 if the setting is empty or missing.
 */
static uint32_t settingNumber(const char* module, const char* key)
{
    char tmp[32] = "";

    readHostConfigN(modemName, module, key, tmp, sizeof(tmp));
    return (uint32_t)strtoul(tmp, NULL, 10);
}

/*
 * loadSettings()
 *
 * Reads the settings and looks up the address of the network.
 *
 * Parameters:
 *   s - Receives the settings.
 *
 * Returns: nothing.
 */
static void loadSettings(Settings* s)
{
    char tmp[80]  = "";
    char addr[81] = "";
    uint16_t port = 0;

    memset(s, 0x00, sizeof(*s));

    readHostConfigN(modemName, "main", "callsign", tmp, sizeof(tmp));
    plainCall(tmp, strlen(tmp), s->callsign);
    s->dmrId     = settingNumber("DMR", "ID");
    s->colorCode = (uint8_t)settingNumber("DMR", "colorCode");
    if (s->colorCode > 15U)
        s->colorCode = 1U;
    s->talkGroup = settingNumber(MODULE, "Radio_TG");
    s->slot      = settingNumber(MODULE, "Radio_Slot") == 1U ? 1U : 2U;
    s->nxdnId    = (uint16_t)settingNumber(MODULE, "NXDN_ID");
    s->nxdnRAN   = (uint8_t)(settingNumber(MODULE, "NXDN_RAN") & 0x3FU);

    readHostConfigN(modemName, MODULE, "Mode", tmp, sizeof(tmp));
    if (strcasecmp(tmp, "YSF") == 0)
        s->mode = MODE_YSF;
    else if (strcasecmp(tmp, "NXDN") == 0)
        s->mode = MODE_NXDN;
    else
    {
        s->mode = MODE_DMR;
        if (strcasecmp(tmp, "DMR") != 0)
            reportError(modemName, MODULE, "Mode must be DMR, YSF or NXDN, not \"%s\". DMR is used.", tmp);
    }

    if (s->mode == MODE_DMR)
    {
        snprintf(s->name, sizeof(s->name), "master");
        readHostConfigN(modemName, MODULE, "DMR_Address", addr, sizeof(addr));
        port = (uint16_t)settingNumber(MODULE, "DMR_Port");
    }
    else
    {
        const char* type = s->mode == MODE_YSF ? "YSF" : "NXDN";

        readHostConfigN(modemName, MODULE, s->mode == MODE_YSF ? "YSF_Reflector" : "NXDN_Reflector", tmp, sizeof(tmp));
        snprintf(s->name, sizeof(s->name), "%.19s", tmp);
        if (s->mode == MODE_NXDN)
            s->nxdnTG = (uint16_t)strtoul(tmp, NULL, 10);
        if (tmp[0] == '\0')
            reportError(modemName, MODULE, "No %s reflector is set.", type);
        else if (!findReflector(type, tmp, addr, &port))
        {
            addr[0] = '\0';
            reportError(modemName, MODULE, "%s reflector %s is not in the reflector list.", type, tmp);
        }
    }

    s->ready = addr[0] != '\0' && port != 0U && resolveAddress(addr, port, &s->peer);
    if (addr[0] != '\0' && !s->ready)
        reportError(modemName, MODULE, "Address %s port %u cannot be used.", addr, port);
}

/*
 * dbThread()
 *
 * Reads the settings again when they were changed, stores the talk group
 * and slot of the radio, and keeps the dashboard up to date.
 *
 * Parameters:
 *   arg - Not used.
 *
 * Returns: Nothing useful.
 */
static void* dbThread(void* arg)
{
    uint64_t digest    = 0;
    bool first         = true;
    bool ready         = false;
    char shown[32]     = "?";
    unsigned int round = 0;

    (void)arg;
    while (running)
    {
        uint64_t d = digest;
        uint32_t tg;
        uint8_t slot;
        char status[32] = "";

        pthread_mutex_lock(&setMutex);
        tg       = saveTG;
        slot     = saveSlot;
        saveTG   = 0;
        saveSlot = 0;
        pthread_mutex_unlock(&setMutex);
        if (tg != 0U)
        {
            char tmp[12];

            snprintf(tmp, sizeof(tmp), "%u", tg);
            setHostConfig(modemName, MODULE, "Radio_TG", "misc", tmp);
            snprintf(tmp, sizeof(tmp), "%u", slot);
            setHostConfig(modemName, MODULE, "Radio_Slot", "misc", tmp);
        }

        /* an address that could not be found is tried again every 30 seconds */
        if ((hostConfigDigest(modemName, MODULE, &d) && (first || d != digest)) || (!ready && round % 15U == 14U))
        {
            Settings s;

            loadSettings(&s);
            digest = d;
            first  = false;
            ready  = s.ready;
            pthread_mutex_lock(&setMutex);
            newSet      = s;
            newSetReady = true;
            pthread_mutex_unlock(&setMutex);
        }

        pthread_mutex_lock(&setMutex);
        if (linked)
            snprintf(status, sizeof(status), "%s %s", newSet.mode == MODE_YSF ? "YSF" : (newSet.mode == MODE_NXDN ? "NXDN" : "DMR"), newSet.name);
        pthread_mutex_unlock(&setMutex);
        if (strcmp(status, shown) != 0)
        {
            clearReflLinkStatus(modemName, MODULE);
            if (status[0] != '\0')
                setReflectorStatus(modemName, MODULE, status, true);
            strcpy(shown, status);
        }

        /* the modem host empties the list when it starts */
        if (round % 5U == 0U)
        {
            char list[256] = "";

            if (readHostConfigN(modemName, "main", "gateways", list, sizeof(list)) && strstr(list, MODULE) == NULL)
                addGateway(modemName, "main", MODULE);
        }
        round++;

        for (unsigned int i = 0U; i < 20U && running; i++)
            delay(100000);
    }
    return NULL;
}

/* ------------------------------------------------------------------------- */
/* Sending                                                                   */
/* ------------------------------------------------------------------------- */

/*
 * toGateway(), toNetwork()
 *
 * Send a packet to dmr_gateway, and to the master or the reflector.
 *
 * Parameters:
 *   data   - The packet.
 *   length - Its length.
 *
 * Returns: nothing.
 */
static void toGateway(const void* data, size_t length)
{
    if (gwKnown && sendto(gwFd, data, length, 0, (struct sockaddr*)&gwAddr, sizeof(gwAddr)) < 0 && debugM)
        fprintf(stderr, "To dmr_gateway: %s\n", strerror(errno));
}

static void toNetwork(const void* data, size_t length)
{
    if (set.ready && sendto(netFd, data, length, 0, (struct sockaddr*)&set.peer, sizeof(set.peer)) < 0 && debugM)
        fprintf(stderr, "To the network: %s\n", strerror(errno));
}

/*
 * reflectorPoll()
 *
 * Sends the packet that makes and keeps the link to the reflector, or the one
 * that ends it.
 *
 * Parameters:
 *   unlink - true to end the link.
 *
 * Returns: nothing.
 */
static void reflectorPoll(bool unlink)
{
    char p[24];

    if (set.mode == MODE_YSF)
    {
        snprintf(p, sizeof(p), "YSF%c%-10.10s", unlink ? 'U' : 'P', set.callsign);
        toNetwork(p, 14U);
    }
    else if (set.mode == MODE_NXDN)
    {
        snprintf(p, sizeof(p), "NXDN%c%-10.10s", unlink ? 'U' : 'P', set.callsign);
        p[15] = (char)(set.nxdnTG >> 8);
        p[16] = (char)(set.nxdnTG & 0xFFU);
        toNetwork(p, 17U);
    }
}

/*
 * sendBurst()
 *
 * Sends one burst of the call from the reflector to dmr_gateway.
 *
 * Parameters:
 *   type  - Frame type bits of the DMRD packet.
 *   burst - The 33 byte burst.
 *
 * Returns: nothing.
 */
static void sendBurst(uint8_t type, const uint8_t* burst)
{
    uint8_t p[DMRD_LENGTH];

    memset(p, 0x00, sizeof(p));
    memcpy(p, "DMRD", 4);
    p[4]  = down.seq++;
    p[5]  = (down.src >> 16) & 0xFFU;
    p[6]  = (down.src >> 8) & 0xFFU;
    p[7]  = down.src & 0xFFU;
    p[8]  = (down.dst >> 16) & 0xFFU;
    p[9]  = (down.dst >> 8) & 0xFFU;
    p[10] = down.dst & 0xFFU;
    memcpy(p + 11, gwId, 4);
    p[15] = (uint8_t)(type | (down.slot == 2U ? 0x80U : 0x00U));
    p[16] = (down.stream >> 24) & 0xFFU;
    p[17] = (down.stream >> 16) & 0xFFU;
    p[18] = (down.stream >> 8) & 0xFFU;
    p[19] = down.stream & 0xFFU;
    memcpy(p + 20, burst, 33);
    toGateway(p, sizeof(p));
}

/*
 * sendLC()
 *
 * Sends the burst that starts or ends a call for the radio.
 *
 * Parameters:
 *   type - DT_VOICE_LC_HEADER or DT_TERMINATOR_WITH_LC.
 *
 * Returns: nothing.
 */
static void sendLC(uint8_t type)
{
    uint8_t burst[33];

    memset(burst, 0x00, sizeof(burst));
    DMRFullLC_encode(burst, type, NET_SLOT);
    DMRSlotType_encode(set.colorCode, type, burst);
    addDMRDataSync(burst, true);
    sendBurst(HB_DATA | type, burst);
}

/*
 * setLC()
 *
 * Makes the link control of the call from the reflector.
 *
 * Parameters: none.
 *
 * Returns: nothing.
 */
static void setLC(void)
{
    slotData[NET_SLOT].options = 0U;
    DMRLC_setPF(false, NET_SLOT);
    DMRLC_setFLCO(FLCO_GROUP, NET_SLOT);
    DMRLC_setFID(FID_ETSI, NET_SLOT);
    DMRLC_setSrcId(down.src, NET_SLOT);
    DMRLC_setDstId(down.dst, NET_SLOT);
    DMREmbeddedData_setLC(NET_SLOT);
}

/* ------------------------------------------------------------------------- */
/* From the reflector to the radio                                           */
/* ------------------------------------------------------------------------- */

/*
 * downStop()
 *
 * Ends the call for the radio at once.  dmr_gateway takes no new call before
 * it has seen the end of the last one, so the end is always sent.  A call that
 * was waiting is next.
 *
 * Parameters: none.
 *
 * Returns: nothing.
 */
static void downStop(void)
{
    if (down.active && down.headers > 0U)
        sendLC(DT_TERMINATOR_WITH_LC);
    if (down.active)
        logMsg("End of the call from %s", down.who);
    down.active = false;
    in          = &down;

    if (waiting.active)
    {
        down           = waiting;
        waiting.active = false;
        setLC();
    }
}

/*
 * downTalk()
 *
 * Queues a voice block for the radio.
 *
 * Parameters:
 *   v - The block.
 *
 * Returns: nothing.
 */
static void downTalk(const uint8_t* v)
{
    if (in->n == QUEUE_BLOCKS)
    {
        /* far behind: a second is dropped */
        in->head = (in->head + 48U) % QUEUE_BLOCKS;
        in->n -= 48U;
    }
    memcpy(in->q[(in->head + in->n) % QUEUE_BLOCKS], v, CROSS_VOICE);
    in->n++;
}

/*
 * downCall()
 *
 * Says that a packet of a caller came in, and starts a call for the radio if
 * it is a new one.
 *
 * Parameters:
 *   who    - The caller: a callsign (YSF) or an NXDN id.
 *   begins - true for the packet that starts a call.
 *
 * Returns: true if the packet belongs to the call that is sent to the radio.
 */
static bool downCall(const char* who, bool begins)
{
    static uint64_t busyMs = 0;
    const uint64_t now     = nowMs();
    char call[12]          = "";
    char id[12]            = "";

    if (in->active && !in->over && strcmp(who, in->who) == 0)
    {
        in->lastMs = now;
        return true;
    }
    if (in->active && !in->over && now - in->lastMs < OTHER_CALL_MS)
        return false;
    /* late packets of the call that is over */
    if (!begins && in->over && strcmp(who, in->who) == 0 && now - in->lastMs < OTHER_CALL_MS)
        return false;
    if (up.active || !gwLoggedIn)
    {
        if (now - busyMs > CALL_TIMEOUT_MS)
            logMsg("%s is not sent to the radio: %s", who, up.active ? "it is transmitting" : "dmr_gateway is not logged in");
        busyMs = now;
        return false;
    }
    /* a caller who stopped without an end is over now; two calls that wait
       for their end are one too many */
    in->over = true;
    if (in == &waiting)
        downStop();
    in = down.active ? &waiting : &down;

    if (set.mode == MODE_NXDN)
        cachedLookup(CALL_OF_NXDN, who, call);
    else
        snprintf(call, sizeof(call), "%s", who);
    plainCall(call, strlen(call), call);
    if (call[0] != '\0')
        cachedLookup(DMR_OF_CALL, call, id);

    memset(in, 0x00, sizeof(*in));
    snprintf(in->who, sizeof(in->who), "%s", who);
    in->src = (uint32_t)strtoul(id, NULL, 10);
    if (in->src == 0U)
        in->src = set.mode == MODE_NXDN ? (uint32_t)strtoul(who, NULL, 10) : set.dmrId;
    in->dst     = radioTG != 0U ? radioTG : set.talkGroup;
    in->slot    = radioSlot != 0U ? radioSlot : set.slot;
    in->stream  = ((uint32_t)random() ^ (uint32_t)now) | 1U;
    in->firstMs = nowMs();
    in->lastMs  = in->firstMs;
    in->active  = true;
    if (in == &down)
        setLC();
    logMsg("%s call from %s %s, to the radio as %u -> TG %u, slot %u", set.mode == MODE_NXDN ? "NXDN" : "YSF", who, call,
           in->src, in->dst, in->slot);
    return true;
}

/*
 * downTick()
 *
 * Sends the next burst to the radio when it is time: one every 60 ms, so
 * the 80 and 100 ms steps of the reflector and the network's jitter do not
 * reach the radio.
 *
 * Parameters: none.
 *
 * Returns: nothing.
 */
static void downTick(void)
{
    const uint64_t now = nowMs();
    uint8_t v[CROSS_DMR_BLOCKS][CROSS_VOICE];
    uint8_t burst[33];

    if (!down.active)
        return;

    if (!down.over && now - down.lastMs > CALL_TIMEOUT_MS)
    {
        logMsg("The call from %s stopped without an end", down.who);
        down.over = true;
    }
    if (!down.started)
    {
        if (down.n == 0U && down.over)
        {
            downStop();
            return;
        }
        if (down.n < PLAYOUT_BLOCKS && !down.over && now - down.firstMs < CALL_TIMEOUT_MS)
            return;
        down.started = true;
        down.nextMs  = now;
    }
    if (now < down.nextMs)
        return;
    down.nextMs = now - down.nextMs > 500U ? now + BURST_MS : down.nextMs + BURST_MS;

    if (down.headers < 2U)
    {
        sendLC(DT_VOICE_LC_HEADER);
        down.headers++;
        return;
    }
    if (down.over && down.n == 0U && down.burst == 0U)
    {
        downStop();
        return;
    }

    /* what is missing is silence: late packets, or the rest of the last superframe */
    for (unsigned int i = 0U; i < CROSS_DMR_BLOCKS; i++)
    {
        if (down.n >= CROSS_DMR_BLOCKS - i || (down.over && down.n > 0U))
        {
            memcpy(v[i], down.q[down.head], CROSS_VOICE);
            down.head = (down.head + 1U) % QUEUE_BLOCKS;
            down.n--;
        }
        else
            memcpy(v[i], CROSS_SILENCE, CROSS_VOICE);
    }

    memset(burst, 0x00, sizeof(burst));
    crossToDmr(v, burst);
    if (down.burst == 0U)
        addDMRAudioSync(burst, true);
    else
    {
        const uint8_t lcss = DMREmbeddedData_getData(burst, (uint8_t)down.burst, NET_SLOT);

        setColorCode(set.colorCode, NET_SLOT);
        setPI(false, NET_SLOT);
        setLCSS(lcss, NET_SLOT);
        DMREMB_encode(burst, NET_SLOT);
    }
    sendBurst(down.burst == 0U ? HB_VOICE_SYNC : (uint8_t)down.burst, burst);
    down.burst = (down.burst + 1U) % 6U;
}

/*
 * fromYsf()
 *
 * Handles a data packet of the YSF reflector.
 *
 * Parameters:
 *   p - The 155 byte packet.
 *
 * Returns: nothing.
 */
static void fromYsf(const uint8_t* p)
{
    static uint64_t wideMs = 0;
    uint8_t v[CROSS_YSF_BLOCKS][CROSS_VOICE];
    const unsigned int count = p[34] >> 1;
    const CrossKind kind     = crossYsfParse(p, v);
    char who[11];

    plainCall((const char*)p + 14, 10U, who);
    if (who[0] == '\0')
        strcpy(who, "UNKNOWN");

    if (kind == CROSS_OVER)
    {
        if (in->active && strcmp(who, in->who) == 0)
        {
            in->over   = true;
            in->lastMs = nowMs();
        }
        return;
    }
    if (kind == CROSS_WIDE)
    {
        if (nowMs() - wideMs > 3000U)
            logMsg("%s talks in full rate voice (VW), which cannot be sent to a DMR radio", who);
        wideMs = nowMs();
        return;
    }
    if (kind == CROSS_BAD || !downCall(who, kind == CROSS_START) || kind != CROSS_TALK)
        return;

    /* silence for up to three lost frames keeps the time */
    const unsigned int lost = in->count != 0U ? (count - in->count) & 0x7FU : 0U;

    if (lost == 127U)
        return;                             /* the same packet again */
    for (unsigned int i = 0U; lost <= 3U && i < CROSS_YSF_BLOCKS * lost; i++)
        downTalk(CROSS_SILENCE);
    for (unsigned int i = 0U; i < CROSS_YSF_BLOCKS; i++)
        downTalk(v[i]);
    in->count = count + 1U;
}

/*
 * fromNxdn()
 *
 * Handles a data packet of the NXDN reflector.  The caller is taken from the
 * message that starts the call if there is one: some bridges do not keep the
 * packet header up to date.
 *
 * Parameters:
 *   p - The 43 byte packet.
 *
 * Returns: nothing.
 */
static void fromNxdn(const uint8_t* p)
{
    static uint16_t outer = 0, inner = 0;
    uint8_t v[CROSS_NXDN_BLOCKS][CROSS_VOICE];
    const CrossKind kind = crossNxdnParse(p + 10, v);
    const uint16_t src   = (uint16_t)((p[5] << 8) | p[6]);
    char who[12];

    if (kind == CROSS_BAD)
        return;
    if (kind == CROSS_START)
    {
        outer = src;
        inner = (uint16_t)((p[18] << 8) | p[19]);
    }
    snprintf(who, sizeof(who), "%u", src == outer && inner != 0U ? inner : src);

    if (kind == CROSS_OVER)
    {
        if (in->active && strcmp(who, in->who) == 0)
        {
            in->over   = true;
            in->lastMs = nowMs();
        }
        return;
    }
    if (!downCall(who, kind == CROSS_START) || kind != CROSS_TALK)
        return;
    for (unsigned int i = 0U; i < CROSS_NXDN_BLOCKS; i++)
        downTalk(v[i]);
}

/* ------------------------------------------------------------------------- */
/* From the radio to the reflector                                           */
/* ------------------------------------------------------------------------- */

/*
 * upSend()
 *
 * Sends one packet of the radio's call to the reflector.
 *
 * Parameters:
 *   kind - CROSS_START, CROSS_TALK (the blocks in up.v) or CROSS_OVER.
 *
 * Returns: nothing.
 */
static void upSend(CrossKind kind)
{
    if (set.mode == MODE_YSF)
    {
        uint8_t p[CROSS_YSF_PACKET];
        char gateway[11], source[11];

        snprintf(gateway, sizeof(gateway), "%-10.10s", set.callsign);
        snprintf(source, sizeof(source), "%-10.10s", up.call);
        crossYsfPacket(kind, gateway, source, up.count, up.v, p);
        toNetwork(p, sizeof(p));
    }
    else
    {
        uint8_t p[43];

        memcpy(p, "NXDND", 5);
        p[5] = (up.nxdnId >> 8) & 0xFFU;
        p[6] = up.nxdnId & 0xFFU;
        p[7] = (set.nxdnTG >> 8) & 0xFFU;
        p[8] = set.nxdnTG & 0xFFU;
        p[9] = (uint8_t)(0x01U | (kind == CROSS_START ? 0x04U : 0x00U) | (kind == CROSS_OVER ? 0x08U : 0x00U));
        if (kind == CROSS_TALK)
            crossNxdnVoice((up.count - 1U) % 4U, set.nxdnRAN, up.nxdnId, set.nxdnTG, up.v, p + 10);
        else
            crossNxdnHeader(kind == CROSS_OVER, set.nxdnRAN, up.nxdnId, set.nxdnTG, p + 10);
        toNetwork(p, sizeof(p));
    }
    up.count++;
}

/*
 * upStop()
 *
 * Ends the call from the radio.
 *
 * Parameters: none.
 *
 * Returns: nothing.
 */
static void upStop(void)
{
    const unsigned int full = set.mode == MODE_YSF ? CROSS_YSF_BLOCKS : CROSS_NXDN_BLOCKS;

    if (!up.active)
        return;
    if (up.sent)
    {
        if (up.n > 0U)
        {
            while (up.n < full)
                memcpy(up.v[up.n++], CROSS_SILENCE, CROSS_VOICE);
            upSend(CROSS_TALK);
        }
        upSend(CROSS_OVER);
        logMsg("End of the call from the radio");
    }
    up.active     = false;
    up.lastStream = up.stream;
    up.endMs      = nowMs();
}

/*
 * upStart()
 *
 * Starts a call from the radio on the reflector.
 *
 * Parameters:
 *   src    - DMR id of the radio.
 *   stream - Stream id of the call.
 *
 * Returns: nothing.
 */
static void upStart(uint32_t src, uint32_t stream)
{
    char id[12], call[12];

    waiting.active = false;
    downStop();                             /* the radio cannot hear it now */

    snprintf(id, sizeof(id), "%u", src);
    cachedLookup(CALL_OF_DMR, id, call);
    memset(&up, 0x00, sizeof(up));
    plainCall(call, strlen(call), up.call);
    if (up.call[0] == '\0')
        strcpy(up.call, set.callsign);
    up.active = true;
    up.sent   = set.ready;
    up.stream = stream;
    up.lastMs = nowMs();

    if (set.mode == MODE_NXDN)
    {
        cachedLookup(NXDN_OF_CALL, up.call, id);
        up.nxdnId = (uint16_t)strtoul(id, NULL, 10);
        if (up.nxdnId == 0U)
            up.nxdnId = set.nxdnId;
        if (up.nxdnId == 0U)
        {
            up.sent = false;
            reportError(modemName, MODULE, "%s has no NXDN id: enter one as NXDN_ID.", up.call);
        }
    }
    if (up.sent)
    {
        logMsg("Call from the radio: %u %s, to %s %s", src, up.call, set.mode == MODE_YSF ? "YSF" : "NXDN", set.name);
        upSend(CROSS_START);
    }
    else
        logMsg("Call from the radio %u is not passed on", src);
}

/*
 * fromRadio()
 *
 * Handles a voice or data packet of dmr_gateway in the modes YSF and NXDN.
 *
 * Parameters:
 *   p - The DMRD packet.
 *
 * Returns: nothing.
 */
static void fromRadio(const uint8_t* p)
{
    const uint8_t type    = p[15] & 0x3FU;
    const uint32_t src    = ((uint32_t)p[5] << 16) | ((uint32_t)p[6] << 8) | p[7];
    const uint32_t dst    = ((uint32_t)p[8] << 16) | ((uint32_t)p[9] << 8) | p[10];
    const uint32_t stream = ((uint32_t)p[16] << 24) | ((uint32_t)p[17] << 16) | ((uint32_t)p[18] << 8) | p[19];
    const bool voice      = (type & HB_DATA) == 0U;

    if (type == (HB_DATA | DT_TERMINATOR_WITH_LC))
    {
        upStop();
        return;
    }
    if (!voice && type != (HB_DATA | DT_VOICE_LC_HEADER))
        return;                             /* text messages and the like */

    if (!up.active)
    {
        /* what follows the end of a call */
        if (voice && stream == up.lastStream && nowMs() - up.endMs < OTHER_CALL_MS)
            return;
        upStart(src, stream);
    }
    up.lastMs = nowMs();
    if (!voice)
        return;

    /* calls to the radio go out where it called last.  Only the voice packets
       of dmr_gateway say rightly whether it is a group call. */
    if ((p[15] & 0x40U) == 0U && dst != 0U)
    {
        const uint8_t slot = (p[15] & 0x80U) != 0U ? 2U : 1U;

        if (dst != radioTG || slot != radioSlot)
        {
            radioTG   = dst;
            radioSlot = slot;
            if (dst != set.talkGroup || slot != set.slot)
            {
                pthread_mutex_lock(&setMutex);
                saveTG   = dst;
                saveSlot = slot;
                pthread_mutex_unlock(&setMutex);
            }
        }
    }

    if (up.sent)
    {
        const unsigned int full = set.mode == MODE_YSF ? CROSS_YSF_BLOCKS : CROSS_NXDN_BLOCKS;
        uint8_t v[CROSS_DMR_BLOCKS][CROSS_VOICE];

        crossFromDmr(p + 20, v);
        for (unsigned int i = 0U; i < CROSS_DMR_BLOCKS; i++)
        {
            memcpy(up.v[up.n++], v[i], CROSS_VOICE);
            if (up.n == full)
            {
                upSend(CROSS_TALK);
                up.n = 0U;
            }
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Network traffic                                                           */
/* ------------------------------------------------------------------------- */

/*
 * fromGateway()
 *
 * Handles a packet of dmr_gateway: passes it on to the master, or answers it
 * as a master does.  Any password is taken, as only programs on this computer
 * can reach the port.
 *
 * Parameters:
 *   p      - The packet.
 *   length - Its length.
 *   from   - Where it came from.
 *
 * Returns: nothing.
 */
static void fromGateway(const uint8_t* p, size_t length, const struct sockaddr_in* from)
{
    const bool data = length >= DMRD_LENGTH && memcmp(p, "DMRD", 4) == 0;
    uint8_t answer[11];

    gwAddr  = *from;
    gwKnown = true;
    if (data)
        memcpy(gwId, p + 11, 4);
    else if (length >= 11U && memcmp(p, "RPTPING", 7) == 0)
        memcpy(gwId, p + 7, 4);
    else if (length >= 8U && memcmp(p, "RPT", 3) == 0)
        memcpy(gwId, p + 4, 4);
    else
        return;

    /* dmr_gateway has to log in again after a change of the mode, and when
       this program was started again */
    if (memcmp(p, "RPTL", 4) == 0)
        gwLoggedIn = true;
    else if (!gwLoggedIn)
    {
        memcpy(answer, "MSTNAK", 6);
        memcpy(answer + 6, gwId, 4);
        toGateway(answer, 10U);
        return;
    }

    if (set.mode == MODE_DMR)
    {
        toNetwork(p, length);
        return;
    }
    if (data)
    {
        fromRadio(p);
        return;
    }
    if (memcmp(p, "RPTPING", 7) == 0)
    {
        memcpy(answer, "MSTPONG", 7);
        memcpy(answer + 7, gwId, 4);
        toGateway(answer, 11U);
        return;
    }
    if (length >= 9U && memcmp(p, "RPTCL", 5) == 0)
    {
        gwLoggedIn = false;
        return;
    }
    memcpy(answer, "RPTACK", 6);
    memcpy(answer + 6, gwId, 4);            /* for RPTL: the salt, any number will do */
    toGateway(answer, 10U);
}

/*
 * fromNetwork()
 *
 * Handles a packet of the master or the reflector.
 *
 * Parameters:
 *   p      - The packet.
 *   length - Its length.
 *
 * Returns: nothing.
 */
static void fromNetwork(const uint8_t* p, size_t length)
{
    answerMs = nowMs();

    if (set.mode == MODE_DMR)
    {
        if (length >= DMRD_LENGTH && memcmp(p, "DMRD", 4) == 0)
        {
            const unsigned int slot = (p[15] & 0x80U) != 0U ? 1U : 0U;

            if ((p[15] & 0x3FU) == (HB_DATA | DT_VOICE_LC_HEADER))
            {
                passStream[slot] = 1U;
                down.src = ((uint32_t)p[5] << 16) | ((uint32_t)p[6] << 8) | p[7];
                down.dst = ((uint32_t)p[8] << 16) | ((uint32_t)p[9] << 8) | p[10];
            }
            else if ((p[15] & 0x3FU) == (HB_DATA | DT_TERMINATOR_WITH_LC))
                passStream[slot] = 0U;
        }
        else if (length >= 6U && memcmp(p, "MSTNAK", 6) == 0)
            answerMs = 0;
        toGateway(p, length);
    }
    else if (set.mode == MODE_YSF)
    {
        if (length == CROSS_YSF_PACKET && memcmp(p, "YSFD", 4) == 0)
            fromYsf(p);
    }
    else if (length == 43U && memcmp(p, "NXDND", 5) == 0)
        fromNxdn(p);
}

/*
 * leaveNetwork()
 *
 * Ends the calls and the link before the settings change or the program ends.
 *
 * Parameters: none.
 *
 * Returns: nothing.
 */
static void leaveNetwork(void)
{
    if (set.mode == MODE_DMR)
    {
        /* dmr_gateway needs the end of a call that the master is sending */
        for (unsigned int slot = 0U; slot < 2U; slot++)
        {
            if (passStream[slot] != 0U)
            {
                down.slot = (uint8_t)(slot + 1U);
                setLC();
                sendLC(DT_TERMINATOR_WITH_LC);
                passStream[slot] = 0U;
            }
        }
        if (gwLoggedIn)
        {
            uint8_t p[9];

            memcpy(p, "RPTCL", 5);
            memcpy(p + 5, gwId, 4);
            toNetwork(p, sizeof(p));
        }
    }
    else
    {
        upStop();
        waiting.active = false;
        downStop();
        reflectorPoll(true);
    }
}

/*
 * newSettings()
 *
 * Takes over changed settings.  If the network changed, the old one is left
 * and, when a DMR master is involved, dmr_gateway is made to log in again.
 *
 * Parameters:
 *   s - The settings.
 *
 * Returns: nothing.
 */
static void newSettings(const Settings* s)
{
    static bool first  = true;
    const bool master  = s->mode == MODE_DMR || set.mode == MODE_DMR;
    const bool changed = first || s->mode != set.mode || s->ready != set.ready || strcmp(s->name, set.name) != 0 ||
                         memcmp(&s->peer, &set.peer, sizeof(s->peer)) != 0 || strcmp(s->callsign, set.callsign) != 0;

    if (s->talkGroup != set.talkGroup || s->slot != set.slot)
    {
        radioTG   = 0;                      /* typed in on the dashboard, or just stored */
        radioSlot = 0;
    }
    if (!changed)
    {
        set = *s;
        return;
    }
    if (!first)
        leaveNetwork();
    set      = *s;
    pollMs   = 0;
    answerMs = 0;
    if (!first && master && gwLoggedIn)
    {
        uint8_t p[10];

        gwLoggedIn = false;
        memcpy(p, "MSTNAK", 6);
        memcpy(p + 6, gwId, 4);
        toGateway(p, sizeof(p));
    }
    first = false;
    logMsg("Mode %s: %s, %s port %u%s", set.mode == MODE_YSF ? "YSF" : (set.mode == MODE_NXDN ? "NXDN" : "DMR"), set.name,
           inet_ntoa(set.peer.sin_addr), ntohs(set.peer.sin_port), set.ready ? "" : " (not usable)");
}

/*
 * openSocket()
 *
 * Opens a UDP socket.
 *
 * Parameters:
 *   address - Address to listen on, in network order.
 *   port    - Port to listen on, 0 for any.
 *
 * Returns: The socket, or -1.
 */
static int openSocket(uint32_t address, uint16_t port)
{
    struct sockaddr_in addr;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);

    if (fd < 0)
        return -1;
    memset(&addr, 0x00, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = address;
    addr.sin_port        = htons(port);
    if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0)
    {
        close(fd);
        return -1;
    }
    return fd;
}

/*
 * main()
 *
 * Program entry.  Parses the command line (-m modem number 1 to 10; -d daemon;
 * -x debug; -v version; -s, -u, -p, -c database), adds the settings that are
 * missing and then handles the network traffic until it is stopped.
 *
 * Parameters:
 *   argc - Number of command line arguments.
 *   argv - Command line arguments.
 *
 * Returns: 0 on exit, 1 on an error.
 */
int main(int argc, char** argv)
{
    bool daemon = false;
    pthread_t dbid;
    int c;

    while ((c = getopt(argc, argv, ":m:s:u:p:c:dxv")) != -1)
    {
        switch (c)
        {
            case 'm':
                modemId = (uint8_t)atoi(optarg);
                if (modemId < 1 || modemId > 10)
                {
                    fprintf(stderr, "Invalid modem number.\n");
                    return 1;
                }
                snprintf(modemName, sizeof(modemName), "modem%u", modemId);
                break;
            case 's':
            case 'u':
            case 'p':
            case 'c':
                dbOption(c, optarg);        /* database server, user, password, configuration file */
                break;
            case 'd':
                daemon = true;
                break;
            case 'x':
                debugM = true;
                break;
            case 'v':
                fprintf(stdout, "Cross_Gateway: version " VERSION "\n");
                return 0;
            default:
                fprintf(stderr, "Usage: Cross_Gateway [-m modem_number (1-10)] [-s dbserver] [-u dbuser] [-p dbpassword] [-c configfile] [-d] [-v] [-x]\n");
                return 1;
        }
    }

    if (daemon)
    {
        pid_t pid = fork();

        if (pid < 0)
            return 1;
        if (pid > 0)
            return 0;
        setsid();
        umask(0);
    }

    setvbuf(stdout, NULL, _IOLBF, 0);
    srandom((unsigned int)time(NULL) ^ (unsigned int)getpid());
    mysql_library_init(0, NULL, NULL);
    signal(SIGINT, onSignal);
    signal(SIGTERM, onSignal);

    gwFd  = openSocket(htonl(INADDR_LOOPBACK), (uint16_t)(LISTEN_PORT + modemId - 1));
    netFd = openSocket(htonl(INADDR_ANY), 0);
    if (gwFd < 0 || netFd < 0)
    {
        reportError(modemName, MODULE, "Cannot open UDP port %d: %s", LISTEN_PORT + modemId - 1, strerror(errno));
        return 1;
    }

    {
        static const HostConfigDefault defaults[] = {
            {"Mode",           "misc", "DMR"},
            {"DMR_Address",    "misc", ""},
            {"DMR_Port",       "misc", "62031"},
            {"YSF_Reflector",  "misc", ""},
            {"NXDN_Reflector", "misc", ""},
            {"NXDN_ID",        "misc", ""},
            {"NXDN_RAN",       "misc", "1"},
            {"Radio_TG",       "misc", "9"},
            {"Radio_Slot",     "misc", "2"}
        };
        addHostConfigDefaults(modemName, MODULE, defaults, sizeof(defaults) / sizeof(defaults[0]));
    }

    if (pthread_create(&dbid, NULL, &dbThread, NULL) != 0)
    {
        reportError(modemName, MODULE, "Can't create the database thread");
        return 1;
    }

    while (running)
    {
        struct pollfd fds[2] = {{gwFd, POLLIN, 0}, {netFd, POLLIN, 0}};
        struct sockaddr_in from;
        socklen_t fromLength;
        uint8_t p[512];
        ssize_t n;

        poll(fds, 2, 5);

        pthread_mutex_lock(&setMutex);
        if (newSetReady)
        {
            const Settings s = newSet;

            newSetReady = false;
            pthread_mutex_unlock(&setMutex);
            newSettings(&s);
        }
        else
            pthread_mutex_unlock(&setMutex);

        fromLength = sizeof(from);
        while ((n = recvfrom(gwFd, p, sizeof(p), MSG_DONTWAIT, (struct sockaddr*)&from, &fromLength)) >= 0)
        {
            if (n >= 4)
                fromGateway(p, (size_t)n, &from);
        }
        fromLength = sizeof(from);
        while ((n = recvfrom(netFd, p, sizeof(p), MSG_DONTWAIT, (struct sockaddr*)&from, &fromLength)) >= 0)
        {
            if (n >= 4 && set.ready && from.sin_addr.s_addr == set.peer.sin_addr.s_addr && from.sin_port == set.peer.sin_port)
                fromNetwork(p, (size_t)n);
        }

        downTick();
        if (up.active && nowMs() - up.lastMs > CALL_TIMEOUT_MS)
            upStop();
        if (set.mode != MODE_DMR && set.ready && nowMs() - pollMs >= POLL_INTERVAL_MS)
        {
            pollMs = nowMs();
            reflectorPoll(false);
        }

        {
            const bool now = set.ready && answerMs != 0U && nowMs() - answerMs < LOST_TIMEOUT_MS && (set.mode != MODE_DMR || gwLoggedIn);

            if (now != linked)
            {
                logMsg("%s", now ? "Linked" : "Not linked");
                pthread_mutex_lock(&setMutex);
                linked = now;
                pthread_mutex_unlock(&setMutex);
            }
        }
    }

    leaveNetwork();
    pthread_join(dbid, NULL);
    clearReflLinkStatus(modemName, MODULE);
    delGateway(modemName, "main", MODULE);
    close(gwFd);
    close(netFd);
    fprintf(stderr, "Cross Gateway terminated.\n");
    return 0;
}
