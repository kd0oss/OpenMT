/*
 * ircDDB client for D-STAR callsign routing (QuadNet).  See ircddb.h.
 *
 * Written from the protocol as ircDDBGateway and QnetGateway speak it.
 */
#include "ircddb.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* The user list can have thousands of gateways: external memory if the board has it switched on, otherwise the internal
   one down to what WiFi and the web page need */
#ifdef ESP_PLATFORM
#include <esp_heap_caps.h>
#define KEEP_FREE         45000U

static void* chunkAlloc(size_t n)
{
    void* p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);

    if (p == NULL && heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) > n + KEEP_FREE)
    {
        p = heap_caps_malloc(n, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    return p;
}
#else
static void* chunkAlloc(size_t n)
{
    return malloc(n);
}
#endif

#define CHANNEL           "#dstar"
#define NICK_WAIT_MS      5000U         /* time in which a nickname collision is reported */
#define LOGIN_MS          30000U
#define USERS_MS          200000U
#define PING_MS           30000U
#define DEAD_MS           95000U        /* nothing received: the connection is gone */
#define MAX_PARAMS        12

/* ---- text to send ---- */

static bool put(IrcDdb* d, const char* fmt, ...)
{
    const size_t room = sizeof(d->out) - d->outLen;
    va_list ap;

    va_start(ap, fmt);
    const int n = vsnprintf(d->out + d->outLen, room, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n + 2U >= room)
    {
        d->out[d->outLen] = '\0';               /* no room: the line is not sent */
        return false;
    }
    d->outLen += (size_t)n;
    d->out[d->outLen++] = '\r';
    d->out[d->outLen++] = '\n';
    return true;
}

size_t ircddbOutput(IrcDdb* d, char* out, size_t max)
{
    const size_t n = d->outLen < max ? d->outLen : max;

    memcpy(out, d->out, n);
    memmove(d->out, d->out + n, d->outLen - n);
    d->outLen -= n;
    return n;
}

/* ---- gateways ---- */

static IrcDdbGateway* at(const IrcDdb* d, size_t i)
{
    return &d->chunk[i / IRCDDB_CHUNK][i % IRCDDB_CHUNK];
}

/* "w1aw-2" -> name and number */
static bool splitNick(const char* nick, char call[7], uint8_t* num)
{
    const char* h = strchr(nick, '-');

    if (h == NULL || h - nick < 3 || h - nick > 7 || h[1] < '1' || h[1] > '4' || h[2] != '\0')
    {
        return false;
    }
    memset(call, 0, 7);
    for (const char* p = nick; p < h; p++)
    {
        call[p - nick] = (char)tolower((unsigned char)*p);
    }
    *num = (uint8_t)(h[1] - '0');
    return true;
}

/* The list is searched for every line of the user list, thousands of times: most entries differ in the first letters */
static inline bool sameCall(const IrcDdbGateway* g, const char call[7])
{
    return g->call[2] == call[2] && g->call[3] == call[3] && g->call[1] == call[1] && memcmp(g->call, call, 7) == 0;
}

static void gatewayLeave(IrcDdb* d, const char* nick)
{
    char call[7];
    uint8_t num;

    if (!splitNick(nick, call, &num))
    {
        return;
    }
    for (size_t i = 0; i < d->count; i++)
    {
        IrcDdbGateway* g = at(d, i);

        if ((g->tag & 7U) == num && sameCall(g, call))
        {
            *g = *at(d, --d->count);
            return;
        }
    }
}

static bool parseIp(const char* s, uint8_t ip[4])
{
    unsigned int a, b, c, e;
    char rest;

    if (sscanf(s, "%3u.%3u.%3u.%3u%c", &a, &b, &c, &e, &rest) != 4 || a > 255U || b > 255U || c > 255U || e > 255U)
    {
        return false;
    }
    ip[0] = (uint8_t)a;
    ip[1] = (uint8_t)b;
    ip[2] = (uint8_t)c;
    ip[3] = (uint8_t)e;
    return true;
}

static void gatewayJoin(IrcDdb* d, const char* nick, const char* host)
{
    char call[7];
    uint8_t num, ip[4];
    unsigned int order = 0;
    IrcDdbGateway* mine = NULL;

    if (!splitNick(nick, call, &num))
    {
        return;
    }
    if (!parseIp(host, ip))
    {
        gatewayLeave(d, nick);                  /* IPv6 or a hidden address: it cannot be called */
        return;
    }
    for (size_t k = 0; k * IRCDDB_CHUNK < d->count; k++)    /* a gateway can be there up to four times: the last one counts */
    {
        const size_t left = d->count - k * IRCDDB_CHUNK;
        IrcDdbGateway* g = d->chunk[k];
        IrcDdbGateway* const end = g + (left < IRCDDB_CHUNK ? left : IRCDDB_CHUNK);

        for (; g < end; g++)
        {
            if (!sameCall(g, call))
            {
                continue;
            }
            if ((g->tag & 7U) == num)
            {
                mine = g;
            }
            if ((unsigned int)(g->tag >> 3) >= order)
            {
                order = (g->tag >> 3) + 1U;
            }
        }
    }
    if (order > 31U)
    {
        for (size_t i = 0; i < d->count; i++)
        {
            if (sameCall(at(d, i), call))
            {
                at(d, i)->tag &= 7U;
            }
        }
        order = 1U;
    }
    if (mine == NULL)
    {
        const size_t c = d->count / IRCDDB_CHUNK;

        if (c >= IRCDDB_CHUNKS)
        {
            d->dropped++;
            return;
        }
        if (d->chunk[c] == NULL)
        {
            d->chunk[c] = (IrcDdbGateway*)chunkAlloc(IRCDDB_CHUNK * sizeof(IrcDdbGateway));
            if (d->chunk[c] == NULL)
            {
                d->dropped++;
                return;
            }
        }
        mine = at(d, d->count++);
        memcpy(mine->call, call, 7);
    }
    mine->tag = (uint8_t)(num | (order << 3));
    memcpy(mine->ip, ip, 4);
}

/* The name of the gateway of a repeater */
static bool gatewayName(const IrcDdb* d, const char rptr[8], char call[7])
{
    const char* name = rptr;

    for (size_t i = 0; i < d->aliases; i++)
    {
        if (memcmp(d->alias[i].repeater, rptr, 8) == 0)
        {
            name = d->alias[i].gateway;
        }
    }
    memset(call, 0, 7);
    for (size_t i = 0; i < 7U && name[i] != ' ' && name[i] != '\0'; i++)
    {
        call[i] = (char)tolower((unsigned char)name[i]);
    }
    return call[0] != '\0';
}

bool ircddbRoute(const IrcDdb* d, const char rptr[8], char gateway[8], uint8_t ip[4])
{
    char call[7];
    int best = -1;

    if (!gatewayName(d, rptr, call))
    {
        return false;
    }
    for (size_t i = 0; i < 7U; i++)
    {
        gateway[i] = call[i] != '\0' ? (char)toupper((unsigned char)call[i]) : ' ';
    }
    gateway[7] = 'G';
    for (size_t i = 0; i < d->count; i++)
    {
        const IrcDdbGateway* g = at(d, i);

        if (sameCall(g, call) && (int)(g->tag >> 3) > best)
        {
            best = g->tag >> 3;
            memcpy(ip, g->ip, 4);
        }
    }
    if (best < 0 && d->askOk && memcmp(d->askCall, call, 7) == 0)
    {
        best = 0;
        memcpy(ip, d->askIp, 4);
    }
    return best >= 0;
}

/* ---- database servers ---- */

static int serverIndex(const IrcDdb* d, const char* nick)
{
    for (int i = 0; i < (int)IRCDDB_SERVERS; i++)
    {
        if (d->srv[i][0] != '\0' && strcasecmp(d->srv[i], nick) == 0)
        {
            return i;
        }
    }
    return -1;
}

static bool isServer(const char* nick)
{
    return strncasecmp(nick, "s-", 2) == 0;
}

static void serverJoin(IrcDdb* d, const char* nick, bool op)
{
    int i = serverIndex(d, nick);

    for (int k = 0; i < 0 && k < (int)IRCDDB_SERVERS; k++)
    {
        if (d->srv[k][0] == '\0')
        {
            i = k;
        }
    }
    if (i >= 0)
    {
        snprintf(d->srv[i], sizeof(d->srv[i]), "%s", nick);
        d->srvOp[i] = op;
    }
}

static void serverLeave(IrcDdb* d, const char* nick)
{
    const int i = serverIndex(d, nick);

    if (i < 0)
    {
        return;
    }
    d->srv[i][0] = '\0';
    d->srvOp[i] = false;
    if (d->current == i)
    {
        d->current = -1;
    }
}

/* The next part of the repeater list; the answer ends with LIST_MORE or LIST_END */
static void askList(IrcDdb* d)
{
    if (strcmp(d->listTime, d->listAsked) == 0)
    {
        d->listBusy = false;                    /* nothing new came: it would go round for ever */
        return;
    }
    memcpy(d->listAsked, d->listTime, sizeof(d->listAsked));
    d->listBusy = put(d, "PRIVMSG %s :SENDLIST 1 %s", d->srv[d->current], d->listTime);
}

static void chooseServer(IrcDdb* d, uint32_t now)
{
    int pick = -1, rank = 0;

    for (int i = 0; i < (int)IRCDDB_SERVERS; i++)
    {
        int r;

        if (d->srv[i][0] == '\0' || !d->srvOp[i])
        {
            continue;
        }
        r = 1;
        if (d->best[0] != '\0' && strncasecmp(d->srv[i], d->best, 7) == 0)
        {
            r = strcasecmp(d->srv[i], d->best) == 0 ? 3 : 2;
        }
        if (r > rank)
        {
            rank = r;
            pick = i;
        }
    }
    if (pick < 0)
    {
        return;
    }
    d->current = pick;
    d->state = IRCDDB_READY;
    d->since = now;
    if (!d->listBusy)
    {
        d->listAsked[0] = '\0';
        askList(d);
    }
}

/* ---- database messages ---- */

static bool isKey(const char* s)
{
    size_t n = 0;

    for (; s[n] != '\0'; n++)
    {
        if (!isupper((unsigned char)s[n]) && !isdigit((unsigned char)s[n]) && s[n] != '_')
        {
            return false;
        }
    }
    return n == 8U;
}

static void blanks(char out[9], const char* key)
{
    for (size_t i = 0; i < 8U; i++)
    {
        out[i] = key[i] == '_' ? ' ' : key[i];
    }
    out[8] = '\0';
}

/* "[table] yyyy-mm-dd hh:mm:ss KEY_____ VALUE___ ..." */
static void update(IrcDdb* d, char* text)
{
    char* save = NULL;
    char* t = strtok_r(text, " ", &save);
    int table = 0;

    if (t != NULL && isdigit((unsigned char)t[0]) && t[1] == '\0')
    {
        table = t[0] - '0';
        t = strtok_r(NULL, " ", &save);
    }

    const char* date = t;
    const char* clock = strtok_r(NULL, " ", &save);
    const char* key = clock != NULL ? strtok_r(NULL, " ", &save) : NULL;
    const char* value = key != NULL ? strtok_r(NULL, " ", &save) : NULL;

    if (value == NULL || date == NULL || strlen(date) != 10U || strlen(clock) != 8U || !isKey(key) || !isKey(value))
    {
        return;
    }
    if (table == 0)
    {
        if (d->find[0] != '\0' && !d->findDone && strcmp(key, d->find) == 0)
        {
            blanks(d->findRptr, value);
            d->findOk = true;
            d->findDone = true;
        }
        return;
    }
    if (table != 1)
    {
        return;
    }

    char when[20], rptr[9], gw[9];
    size_t i;

    snprintf(when, sizeof(when), "%.10s %.8s", date, clock);
    if (strcmp(when, d->listTime) > 0)
    {
        memcpy(d->listTime, when, sizeof(d->listTime));
    }
    blanks(rptr, key);
    blanks(gw, value);
    for (i = 0; i < d->aliases && memcmp(d->alias[i].repeater, rptr, 8) != 0; i++)
    {
    }
    if (memcmp(rptr, gw, 7) == 0)
    {
        if (i < d->aliases)                     /* the names agree now */
        {
            d->alias[i] = d->alias[--d->aliases];
        }
        return;
    }
    if (i == d->aliases)
    {
        if (d->aliases == IRCDDB_ALIASES)
        {
            return;
        }
        d->aliases++;
    }
    memcpy(d->alias[i].repeater, rptr, 8);
    memcpy(d->alias[i].gateway, gw, 7);
    d->alias[i].zero = '\0';
}

static void fromServer(IrcDdb* d, char* text, bool channel)
{
    char* rest;

    if (channel)
    {
        update(d, text);
        return;
    }
    rest = strchr(text, ' ');
    if (rest != NULL)
    {
        *rest++ = '\0';
    }
    if (strcmp(text, "UPDATE") == 0 && rest != NULL)
    {
        update(d, rest);
    }
    else if (strcmp(text, "NOT_FOUND") == 0 && rest != NULL)
    {
        if (isdigit((unsigned char)rest[0]) && rest[1] == ' ')
        {
            rest += 2;
        }
        if (d->find[0] != '\0' && !d->findDone && strncmp(rest, d->find, 8) == 0)
        {
            d->findOk = false;
            d->findDone = true;
        }
    }
    else if (strcmp(text, "LIST_MORE") == 0 && d->listBusy && d->current >= 0)
    {
        askList(d);
    }
    else if (strcmp(text, "LIST_END") == 0)
    {
        d->listBusy = false;
    }
}

/* ---- IRC ---- */

static void newNick(IrcDdb* d)
{
    const char last = d->nick[0] != '\0' ? d->nick[strlen(d->nick) - 1U] : '0';

    do
    {
        d->rnd = d->rnd * 1103515245U + 12345U;
        snprintf(d->nick, sizeof(d->nick), "%s-%u", d->call, (unsigned int)((d->rnd >> 16) % 4U) + 1U);
    }
    while (d->nick[strlen(d->nick) - 1U] == last);
}

static void userLeft(IrcDdb* d, const char* nick)
{
    if (isServer(nick))
    {
        serverLeave(d, nick);
    }
    else
    {
        gatewayLeave(d, nick);
    }
}

/* An entry that belongs to the question of ircddbAsk() and not to the user list */
static bool isAsked(const IrcDdb* d, const char* nick)
{
    char call[7];
    uint8_t num;

    return d->askLeft > 0 && splitNick(nick, call, &num) && memcmp(call, d->askCall, 7) == 0;
}

static void handleLine(IrcDdb* d, char* s, uint32_t now)
{
    char* p[MAX_PARAMS];
    int n = 0;
    char* nick = NULL;
    char* host = NULL;

    if (*s == ':')
    {
        nick = s + 1;
        s = strchr(s, ' ');
        if (s == NULL)
        {
            return;
        }
        *s++ = '\0';
        host = strchr(nick, '@');
        if (host != NULL)
        {
            *host++ = '\0';
        }
        char* bang = strchr(nick, '!');
        if (bang != NULL)
        {
            *bang = '\0';
        }
    }
    while (*s != '\0' && n < MAX_PARAMS)        /* p[0] is the command */
    {
        while (*s == ' ')
        {
            s++;
        }
        if (*s == '\0')
        {
            break;
        }
        if (*s == ':' && n > 0)
        {
            p[n++] = s + 1;
            break;
        }
        p[n++] = s;
        s = strchr(s, ' ');
        if (s == NULL)
        {
            break;
        }
        *s++ = '\0';
    }
    if (n == 0)
    {
        return;
    }

    const char* cmd = p[0];

    if (strcmp(cmd, "PING") == 0)
    {
        put(d, "PONG :%s", n > 1 ? p[1] : "");
    }
    else if (strcmp(cmd, "433") == 0 && d->state == IRCDDB_NICK)
    {
        d->state = IRCDDB_RENICK;
        d->since = now;
    }
    else if (strcmp(cmd, "004") == 0 && (d->state == IRCDDB_LOGIN || d->state == IRCDDB_NICK))
    {
        d->best[0] = '\0';
        if (n > 2 && strncmp(p[2], "grp", 3) == 0)
        {
            snprintf(d->best, sizeof(d->best), "s-%.6s", p[2]);
        }
        put(d, "JOIN " CHANNEL);
        d->state = IRCDDB_JOIN;
        d->since = now;
    }
    else if (strcmp(cmd, "ERROR") == 0)
    {
        snprintf(d->why, sizeof(d->why), "%s", n > 1 ? p[1] : "closed by the server");
    }
    else if (strcmp(cmd, "JOIN") == 0 && n > 1 && nick != NULL && strcasecmp(p[1], CHANNEL) == 0)
    {
        if (strcasecmp(nick, d->nick) == 0)
        {
            if (d->state == IRCDDB_JOIN)
            {
                put(d, "WHO " CHANNEL " *");
                d->state = IRCDDB_USERS;
                d->since = now;
                d->lastPing = now;
            }
        }
        else if (isServer(nick))
        {
            serverJoin(d, nick, false);
        }
        else if (host != NULL)
        {
            gatewayJoin(d, nick, host);
        }
    }
    else if (strcmp(cmd, "352") == 0 && n > 7 && isAsked(d, p[6]))
    {
        d->askOk = parseIp(p[4], d->askIp) || d->askOk;
    }
    else if (strcmp(cmd, "315") == 0 && d->askLeft > 0)
    {
        d->askLeft--;
    }
    else if (strcmp(cmd, "352") == 0 && n > 7 && strcasecmp(p[2], CHANNEL) == 0)
    {
        if (isServer(p[6]))
        {
            serverJoin(d, p[6], strchr(p[7], '@') != NULL);
        }
        else
        {
            gatewayJoin(d, p[6], p[4]);
        }
    }
    else if (strcmp(cmd, "315") == 0 && d->state == IRCDDB_USERS)
    {
        chooseServer(d, now);
    }
    else if (strcmp(cmd, "MODE") == 0 && n > 3 && strcasecmp(p[1], CHANNEL) == 0)
    {
        for (int i = 1; p[2][0] != '\0' && p[2][i] != '\0' && i + 2 < n; i++)
        {
            const int k = serverIndex(d, p[i + 2]);

            if (p[2][i] == 'o' && k >= 0)
            {
                d->srvOp[k] = p[2][0] == '+';
                if (!d->srvOp[k] && d->current == k)
                {
                    d->current = -1;
                }
            }
        }
    }
    else if (strcmp(cmd, "PART") == 0 && nick != NULL && n > 1 && strcasecmp(p[1], CHANNEL) == 0)
    {
        userLeft(d, nick);
    }
    else if (strcmp(cmd, "QUIT") == 0 && nick != NULL)
    {
        userLeft(d, nick);
    }
    else if (strcmp(cmd, "KICK") == 0 && n > 2 && strcasecmp(p[1], CHANNEL) == 0)
    {
        if (strcasecmp(p[2], d->nick) == 0)
        {
            snprintf(d->why, sizeof(d->why), "removed from the channel");
            d->state = IRCDDB_OFF;
        }
        else
        {
            userLeft(d, p[2]);
        }
    }
    else if (strcmp(cmd, "PRIVMSG") == 0 && n > 2 && nick != NULL && isServer(nick))
    {
        if (strcasecmp(p[1], CHANNEL) == 0)
        {
            fromServer(d, p[2], true);
        }
        else if (strcasecmp(p[1], d->nick) == 0)
        {
            fromServer(d, p[2], false);
        }
    }
}

void ircddbFeed(IrcDdb* d, const char* data, size_t len, uint32_t now)
{
    if (len > 0U)
    {
        d->lastRx = now;
    }
    for (size_t i = 0; i < len; i++)
    {
        const char c = data[i];

        if (c == '\n' || c == '\r')
        {
            if (d->lineLen > 0U && !d->lineSkip)
            {
                d->line[d->lineLen] = '\0';
                handleLine(d, d->line, now);
            }
            d->lineLen = 0;
            d->lineSkip = false;
        }
        else if (d->lineLen + 1U < sizeof(d->line))
        {
            d->line[d->lineLen++] = c;
        }
        else
        {
            d->lineSkip = true;
        }
    }
}

/* ---- life of a connection ---- */

void ircddbInit(IrcDdb* d, const char* call, const char* version, uint32_t seed)
{
    size_t n = 0;

    for (size_t i = 0; i < IRCDDB_CHUNKS; i++)
    {
        free(d->chunk[i]);                      /* d must be zeroed before the first call */
    }
    memset(d, 0, sizeof(*d));
    for (; n < 7U && isalnum((unsigned char)call[n]); n++)
    {
        d->call[n] = (char)tolower((unsigned char)call[n]);
    }
    snprintf(d->version, sizeof(d->version), "%s", version);
    d->rnd = seed;
    d->current = -1;
}

void ircddbConnected(IrcDdb* d, uint32_t now)
{
    d->lineLen = 0;
    d->lineSkip = false;
    d->outLen = 0;
    d->count = 0;
    d->dropped = 0;
    d->aliases = 0;
    memset(d->srv, 0, sizeof(d->srv));
    memset(d->srvOp, 0, sizeof(d->srvOp));
    d->current = -1;
    d->listBusy = false;
    d->listAsked[0] = '\0';
    snprintf(d->listTime, sizeof(d->listTime), "2000-02-08 08:53:20");
    d->why[0] = '\0';
    d->find[0] = '\0';
    d->askLeft = 0;
    d->askOk = false;
    d->lastRx = now;
    d->lastPing = now;
    d->since = now;
    newNick(d);
    put(d, "PASS :");
    put(d, "NICK :%s", d->nick);
    d->state = IRCDDB_NICK;
}

void ircddbClosed(IrcDdb* d, const char* why)
{
    d->state = IRCDDB_OFF;
    d->current = -1;
    if (d->why[0] == '\0')
    {
        snprintf(d->why, sizeof(d->why), "%s", why);
    }
    if (d->find[0] != '\0' && !d->findDone)
    {
        d->findOk = false;
        d->findDone = true;
    }
    for (size_t i = 0; i < IRCDDB_CHUNKS; i++)
    {
        free(d->chunk[i]);
        d->chunk[i] = NULL;
    }
    d->count = 0;
    d->askLeft = 0;
}

static bool fail(IrcDdb* d, const char* why)
{
    if (d->why[0] == '\0')
    {
        snprintf(d->why, sizeof(d->why), "%s", why);
    }
    return false;
}

bool ircddbTick(IrcDdb* d, uint32_t now)
{
    const uint32_t age = now - d->since;

    switch (d->state)
    {
        case IRCDDB_OFF:
            return fail(d, "not connected");

        case IRCDDB_NICK:
            if (age >= NICK_WAIT_MS)
            {
                put(d, "USER %s 0 * :CIRCDDB:%s", d->call, d->version);
                d->state = IRCDDB_LOGIN;
                d->since = now;
            }
            break;

        case IRCDDB_RENICK:
            if (age >= NICK_WAIT_MS)
            {
                newNick(d);
                put(d, "NICK :%s", d->nick);
                d->state = IRCDDB_NICK;
                d->since = now;
            }
            break;

        case IRCDDB_LOGIN:
        case IRCDDB_JOIN:
            if (age >= LOGIN_MS)
            {
                return fail(d, d->state == IRCDDB_LOGIN ? "no answer to the login" : "the channel could not be joined");
            }
            break;

        case IRCDDB_USERS:
            if (age >= 20000U)                  /* normally chosen at the end of the user list */
            {
                chooseServer(d, now);
            }
            if (d->state == IRCDDB_USERS && age >= USERS_MS)
            {
                return fail(d, "no database server on the network");
            }
            break;

        case IRCDDB_READY:
            if (d->current < 0)
            {
                d->state = IRCDDB_USERS;        /* it left: look for another one */
                d->since = now;
                d->listBusy = false;
            }
            break;
    }
    if (d->state >= IRCDDB_USERS && now - d->lastPing >= PING_MS)
    {
        put(d, "PING :%s", d->nick);
        d->lastPing = now;
    }
    if (now - d->lastRx >= DEAD_MS)
    {
        return fail(d, "the server stopped answering");
    }
    return true;
}

bool ircddbReady(const IrcDdb* d)
{
    return d->state == IRCDDB_READY && d->current >= 0;
}

/* ---- requests ---- */

static void field(char* out, const char* in, size_t n)
{
    for (size_t i = 0; i < n; i++)
    {
        const unsigned char c = (unsigned char)in[i];

        out[i] = isupper(c) || isdigit(c) || c == '/' ? (char)c : '_';
    }
    out[n] = '\0';
}

bool ircddbFind(IrcDdb* d, const char user[8])
{
    if (!ircddbReady(d))
    {
        return false;
    }
    field(d->find, user, 8);
    d->findDone = false;
    d->findOk = false;
    return put(d, "PRIVMSG %s :FIND %s", d->srv[d->current], d->find);
}

bool ircddbAsk(IrcDdb* d, const char rptr[8])
{
    d->askOk = false;
    d->askLeft = 0;
    if (!ircddbReady(d) || !gatewayName(d, rptr, d->askCall))
    {
        return false;
    }
    for (int i = 1; i <= 4; i++)
    {
        if (put(d, "WHO %.7s-%d", d->askCall, i))
        {
            d->askLeft++;
        }
    }
    return d->askLeft > 0;
}

bool ircddbAsking(const IrcDdb* d)
{
    return ircddbReady(d) && d->askLeft > 0;
}

bool ircddbHeard(IrcDdb* d, const char* utc, const char my[8], const char suffix[4], const char ur[8], const char rpt1[8],
                 const char rpt2[8], const uint8_t flags[3], const char dest[8])
{
    char m[9], s[5], u[9], r1[9], r2[9], t[9];

    if (!ircddbReady(d))
    {
        return false;
    }
    field(m, my, 8);
    field(s, suffix, 4);
    field(u, ur, 8);
    field(r1, rpt1, 8);
    field(r2, rpt2, 8);
    field(t, dest, 8);
    return put(d, "PRIVMSG %s :UPDATE %s %s %s 0 %s %s %02X %02X %02X %s 00 %s", d->srv[d->current], utc, m, r1, r2, u,
               flags[0], flags[1], flags[2], s, t);
}

bool ircddbSoftware(IrcDdb* d, const char rptr[8], const char* text)
{
    char r[9];

    if (!ircddbReady(d))
    {
        return false;
    }
    field(r, rptr, 8);
    return put(d, "PRIVMSG %s :IRCDDB RPTRSW: %s %s", d->srv[d->current], r, text);
}
