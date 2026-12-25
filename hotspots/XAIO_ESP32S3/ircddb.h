/*
 * ircDDB client for D-STAR callsign routing (QuadNet).
 *
 * ircDDB is an IRC channel: every gateway is logged in, so the channel's user list tells the address of each gateway,
 * and a database user ("s-...") answers where a station was heard last.
 *
 * No sockets here: the caller moves the bytes of the TCP connection.  All calls on one IrcDdb must come from one task,
 * or be protected by a lock.
 */
#ifndef IRCDDB_H
#define IRCDDB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define IRCDDB_CHUNK      256U      /* gateways per allocated block (3 KB) */
#define IRCDDB_CHUNKS     20U       /* at most 5120 gateways, 60 KB */
#define IRCDDB_SERVERS    8U
#define IRCDDB_ALIASES    96U
#define IRCDDB_OUT_BYTES  1024U

typedef enum
{
    IRCDDB_OFF = 0,         /* no connection */
    IRCDDB_NICK,            /* nickname sent, a collision would be reported now */
    IRCDDB_RENICK,          /* the nickname was taken, the next one follows */
    IRCDDB_LOGIN,           /* waiting for the welcome */
    IRCDDB_JOIN,            /* waiting for the channel */
    IRCDDB_USERS,           /* reading the user list */
    IRCDDB_READY            /* a database server is there: lookups work */
} IrcDdbState;

typedef struct
{
    char    call[7];        /* lower case, padded with zeros */
    uint8_t tag;            /* bits 0..2 the number behind the hyphen, bits 3..7 the order of arrival */
    uint8_t ip[4];
} IrcDdbGateway;

typedef struct
{
    char repeater[8];
    char gateway[7];
    char zero;
} IrcDdbAlias;

typedef struct
{
    IrcDdbState state;
    char        why[64];            /* the reason for the last disconnect */

    /* identity */
    char        call[8];            /* lower case */
    char        nick[12];
    char        version[40];
    uint32_t    rnd;

    /* received line */
    char        line[600];
    size_t      lineLen;
    bool        lineSkip;

    /* text to send */
    char        out[IRCDDB_OUT_BYTES];
    size_t      outLen;

    /* timers (ms) */
    uint32_t    since;              /* start of the state */
    uint32_t    lastRx;
    uint32_t    lastPing;

    /* gateways: name and address */
    IrcDdbGateway* chunk[IRCDDB_CHUNKS];
    size_t      count;
    size_t      dropped;            /* no memory for these */

    /* database servers */
    char        srv[IRCDDB_SERVERS][16];
    bool        srvOp[IRCDDB_SERVERS];
    int         current;            /* -1 = none */
    char        best[12];

    /* repeaters whose gateway has another name */
    IrcDdbAlias alias[IRCDDB_ALIASES];
    size_t      aliases;
    char        listTime[20];       /* newest entry of the repeater list */
    char        listAsked[20];
    bool        listBusy;

    /* the lookup that is running */
    char        find[9];            /* padded with '_'; empty = none */
    bool        findDone;
    bool        findOk;
    char        findRptr[9];        /* padded with blanks */

    /* the gateway that was asked for by name */
    char        askCall[7];
    int         askLeft;            /* answers still to come */
    bool        askOk;
    uint8_t     askIp[4];
} IrcDdb;

/* call: the callsign without module; seed: any random number */
void ircddbInit(IrcDdb* d, const char* call, const char* version, uint32_t seed);

void ircddbConnected(IrcDdb* d, uint32_t now);
void ircddbClosed(IrcDdb* d, const char* why);

/* Bytes from the server */
void ircddbFeed(IrcDdb* d, const char* data, size_t len, uint32_t now);

/* Timers.  False: the connection is of no use any more and must be closed (d->why says why). */
bool ircddbTick(IrcDdb* d, uint32_t now);

/* Bytes for the server: copies up to max and takes them out of the queue */
size_t ircddbOutput(IrcDdb* d, char* out, size_t max);

bool ircddbReady(const IrcDdb* d);

/* Asks where a station (8 characters) was heard last.  The answer: findDone, findOk, findRptr. */
bool ircddbFind(IrcDdb* d, const char user[8]);

/* Gateway of a repeater (8 characters, module last): its callsign "XXXXXX G" and address.  False: not on line. */
bool ircddbRoute(const IrcDdb* d, const char rptr[8], char gateway[8], uint8_t ip[4]);

/* Asks for the address of the gateway of a repeater that ircddbRoute() did not find (the user list may not have fitted
   into the memory).  When ircddbAsking() is false again, ircddbRoute() knows the answer. */
bool ircddbAsk(IrcDdb* d, const char rptr[8]);
bool ircddbAsking(const IrcDdb* d);

/* Tells the network that a station was heard here.  utc: "yyyy-mm-dd hh:mm:ss"; the fields have the header's widths. */
bool ircddbHeard(IrcDdb* d, const char* utc, const char my[8], const char suffix[4], const char ur[8], const char rpt1[8],
                 const char rpt2[8], const uint8_t flags[3], const char dest[8]);

/* Tells the network what this repeater is */
bool ircddbSoftware(IrcDdb* d, const char rptr[8], const char* text);

#ifdef __cplusplus
}
#endif

#endif
