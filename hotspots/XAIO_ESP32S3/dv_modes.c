/*
 * YSF, NXDN, P25 and DMR (simplex) for the hotspot.  See dv_modes.h.
 *
 * YSF and NXDN run on OpenMT's controls (ysf_func.c, nxdn_func.c).  P25 and DMR follow p25_host, p25gateway and dmr_host.
 */
#include "dv_modes.h"

#include <stdio.h>
#include <string.h>

bool dvModeBuilt(DvMode m)
{
    static const bool built[DV_COUNT] = { HS_YSF, HS_NXDN, HS_P25, HS_DMR };

    return m < DV_COUNT && built[m];
}

const char* dvModeName(DvMode m)
{
    static const char* const name[DV_COUNT] = { "YSF", "NXDN", "P25", "DMR" };

    return m < DV_COUNT ? name[m] : "?";
}

#if HS_DV

#include "dv_modem.h"
#include "dv_net.h"
#if HS_YSF
#include "ysf_dsp.h"
#include "ysf_func.h"
#endif
#if HS_NXDN
#include "nxdn_dsp.h"
#include "nxdn_func.h"
#endif
#if HS_P25
#include "p25_func.h"
#endif
#if HS_DMR
#include "dmr_func.h"
#include "fec_tools.h"
#include "dmr_fec.h"
#endif
#if HS_CROSS
#include "cross.h"
#endif

#define JITTER_MS       240U            /* collected before the transmitter is keyed */
#define JITTER_MAX_MS   500U
#define STARVE_MS       1000U           /* nothing from the network for this long ends the transmission */
#define NET_LOST_MS     1500U           /* the same for the call: no end came */
#define LINK_DEAD_MS    45000U

static DvPort   P;
static DvConfig C;
static bool     running[DV_COUNT];      /* on, and it has its memory */

/* DMR calls go to the network of another mode */
static bool routedTo(DvMode m)
{
    return running[DV_DMR] && ((HS_CROSS_YSF && C.dmrRoute == DMR_TO_YSF && m == DV_YSF) ||
                               (HS_CROSS_NXDN && C.dmrRoute == DMR_TO_NXDN && m == DV_NXDN));
}

static bool routed(void)
{
    return routedTo(DV_YSF) || routedTo(DV_NXDN);
}

bool dvNetOn(DvMode m)
{
    return m == DV_DMR ? running[DV_DMR] && !routed() : running[m] || routedTo(m);
}

static void say(const char* text)
{
    P.log(text);
}

static void sayCall(DvMode m, const char* what, const char* from, const char* to)
{
    char t[96];

    snprintf(t, sizeof(t), "[%s] %s: %s -> %s", dvModeName(m), what, from, to);
    say(t);
}

static void sayEnd(DvMode m, uint32_t errors, uint32_t bits)
{
    char t[64];

    P.heard(m, NULL, false);
    snprintf(t, sizeof(t), "[%s] End of the call, %.1f%% bit errors", dvModeName(m),
             bits > 0U ? 100.0 * (double)errors / (double)bits : 0.0);
    say(t);
}

/* ------------------------------------------------------------------------------------------------------------ */
/* Queues                                                                                                       */
/* ------------------------------------------------------------------------------------------------------------ */

/* frames for the radio: the loop writes, the radio task reads */
#define TXQ     32U

typedef struct
{
    uint8_t  mode;
    bool     eot;
    uint16_t len;
    uint16_t ms;
    uint8_t  data[216];
} TxItem;

static TxItem* txq;
static volatile uint8_t txHead, txTail;
static volatile uint32_t txFirstMs;     /* when the first frame of a transmission was queued */

static void txPush(DvMode m, const uint8_t* data, unsigned int len, unsigned int ms, bool eot)
{
    const uint8_t next = (uint8_t)((txHead + 1U) % TXQ);
    TxItem* t = &txq[txHead];

    if (next == txTail)
    {
        return;
    }
    if (txHead == txTail)
    {
        txFirstMs = P.ms();
    }
    t->mode = (uint8_t)m;
    t->eot = eot;
    t->len = (uint16_t)len;
    t->ms = (uint16_t)ms;
    memcpy(t->data, data, len);
    __sync_synchronize();
    txHead = next;
}

/* packets for the network: the receive task writes, the loop reads */
#define NETQ    48U

typedef struct
{
    uint8_t mode;
    uint8_t len;
    uint8_t data[155];
} NetItem;

static NetItem* netq;
static volatile uint8_t netHead, netTail;

static void netPush(DvMode m, const uint8_t* data, size_t len)
{
    const uint8_t next = (uint8_t)((netHead + 1U) % NETQ);

    if (next == netTail || len > sizeof(netq[0].data))
    {
        return;
    }
    netq[netHead].mode = (uint8_t)m;
    netq[netHead].len = (uint8_t)len;
    memcpy(netq[netHead].data, data, len);
    __sync_synchronize();
    netHead = next;
}

/* ------------------------------------------------------------------------------------------------------------ */
/* Links                                                                                                        */
/* ------------------------------------------------------------------------------------------------------------ */

typedef struct
{
    int          state;                 /* 0 = not linked, 1 to 3 = DMR login steps, 9 = linked */
    bool         resolved;
    uint32_t     tryMs, retryMs, rxMs, pollMs;
    unsigned int tries;
    char         why[72];
    uint8_t      salt[4];
} Link;

static Link links[DV_COUNT];

static bool netBuilt(DvMode m)
{
    static const bool built[DV_COUNT] = { HS_YSF && HS_YSF_REFLECTOR, HS_NXDN && HS_NXDN_REFLECTOR, HS_P25 && HS_P25_REFLECTOR,
                                          HS_DMR && HS_DMR_NETWORK };

    return built[m];
}

static uint16_t usualPort(DvMode m)
{
    static const uint16_t port[DV_COUNT] = { 42000U, 41400U, 41000U, 62031U };

    return C.mode[m].port != 0U ? C.mode[m].port : port[m];
}

static void padCall(uint8_t out[10])
{
    memset(out, ' ', 10);
    memcpy(out, C.callsign, strnlen(C.callsign, sizeof(C.callsign)));
}

/* The poll of a reflector is its link request as well; unlink: the opposite */
static void sendPoll(DvMode m, bool unlink)
{
    uint8_t p[24];
    size_t n = 0U;

    (void)unlink;
    (void)padCall;
#if HS_YSF && HS_YSF_REFLECTOR
    if (m == DV_YSF)
    {
        memcpy(p, unlink ? "YSFU" : "YSFP", 4);
        padCall(p + 4);
        n = 14U;
    }
#endif
#if HS_NXDN && HS_NXDN_REFLECTOR
    if (m == DV_NXDN)
    {
        n = nxPoll(C.callsign, C.nxdnTg, unlink, p);
    }
#endif
#if HS_P25 && HS_P25_REFLECTOR
    if (m == DV_P25)
    {
        p[0] = unlink ? 0xF1U : 0xF0U;
        padCall(p + 1);
        n = 11U;
    }
#endif
#if HS_DMR && HS_DMR_NETWORK
    if (m == DV_DMR)
    {
        n = unlink ? hbClose(C.dmrId, p) : hbPing(C.dmrId, p);
    }
#endif
    if (n > 0U)
    {
        P.send(m, p, n);
    }
    links[m].pollMs = P.ms();
}

static void linkDown(DvMode m, uint32_t retryMs, const char* why)
{
    links[m].state = 0;
    links[m].tryMs = P.ms();
    links[m].retryMs = retryMs;
    snprintf(links[m].why, sizeof(links[m].why), "%s", why);
}

static void linkUp(DvMode m)
{
    char t[96];

    links[m].state = 9;
    links[m].tries = 0U;
    links[m].rxMs = P.ms();
    links[m].pollMs = links[m].rxMs;
    snprintf(t, sizeof(t), "[%s] Linked to %s", dvModeName(m), C.mode[m].host);
    say(t);
}

static void linkTry(DvMode m)
{
    Link* l = &links[m];
    const DvModeCfg* c = &C.mode[m];

    l->tryMs = P.ms();
    l->retryMs = 5000U;
    l->state = 0;
    if (c->host[0] == '\0')
    {
        linkDown(m, 60000U, "no host is set");
        return;
    }
    if (m == DV_DMR && C.dmrId == 0U)
    {
        linkDown(m, 60000U, "no DMR id is set");
        return;
    }
    if (m == DV_NXDN && C.nxdnTg == 0U)
    {
        linkDown(m, 60000U, "no talk group is set");
        return;
    }
    if (!l->resolved || l->tries % 12U == 0U)
    {
        l->resolved = P.resolve(m, c->host);
        if (!l->resolved)
        {
            char t[72];

            snprintf(t, sizeof(t), "host %.40s was not found", c->host);
            linkDown(m, 15000U, t);
            return;
        }
    }
    l->tries++;
    if (l->tries <= 2U || l->tries % 12U == 0U)
    {
        char t[128];

        snprintf(t, sizeof(t), "[%s] Link request %u to %s port %u", dvModeName(m), l->tries, c->host, (unsigned int)usualPort(m));
        say(t);
    }
    snprintf(l->why, sizeof(l->why), l->tries > 1U ? "no answer from %.40s port %u" : "asking %.40s port %u", c->host,
             (unsigned int)usualPort(m));
#if HS_DMR && HS_DMR_NETWORK
    if (m == DV_DMR)
    {
        uint8_t p[8];

        l->state = 1;
        P.send(m, p, hbLogin(C.dmrId, p));
        return;
    }
#endif
    sendPoll(m, false);
}

static void linkService(DvMode m)
{
    Link* l = &links[m];
    const uint32_t now = P.ms();

    if (!dvNetOn(m) || !netBuilt(m) || !C.mode[m].link)
    {
        return;
    }
    if (l->state == 9)
    {
        if (now - l->rxMs > LINK_DEAD_MS)
        {
            linkDown(m, 5000U, "the other side stopped answering");
            say("[LINK] No answer any more, linking again");
        }
        else if (now - l->pollMs > 5000U)
        {
            sendPoll(m, false);
        }
    }
    else if (now - l->tryMs > l->retryMs)
    {
        linkTry(m);
    }
}

static void linkLeave(DvMode m)
{
    if (netBuilt(m) && links[m].resolved && (links[m].state != 0 || links[m].tries > 0U))
    {
        sendPoll(m, true);
    }
    links[m].state = 0;
}

static void linkStart(DvMode m)
{
    memset(&links[m], 0x00, sizeof(links[m]));
    linkDown(m, 500U, "connecting");
}

/* ------------------------------------------------------------------------------------------------------------ */
/* YSF                                                                                                          */
/* ------------------------------------------------------------------------------------------------------------ */
#if HS_YSF

static YsfRx*  ysfRx;
static YsfCtrl ysfCtrl;

static void ysfNet(void* ctx, const uint8_t* body, bool end)
{
    uint8_t p[155];

    (void)ctx;
    (void)end;
    memcpy(p, "YSFD", 4);
    memcpy(p + 4, body, 151);
    netPush(DV_YSF, p, sizeof(p));
}

static void ysfRf(void* ctx, const uint8_t* frame, bool eot)
{
    (void)ctx;
    txPush(DV_YSF, frame, YSF_FRAME_LENGTH_BYTES, 100U, eot);
}

static void ysfEvent(void* ctx, const YsfCall* c)
{
    char who[YSF_CALLSIGN_LENGTH + 1U];
    size_t n = 0U;

    (void)ctx;
    while (n < YSF_CALLSIGN_LENGTH && c->source[n] != ' ' && c->source[n] != '\0')
    {
        who[n] = c->source[n];
        n++;
    }
    who[n] = '\0';
    switch (c->event)
    {
        case YSF_EV_RF_START:
        case YSF_EV_RF_LATE:
            P.claim(DV_YSF, true);
            sayCall(DV_YSF, "From the radio", c->source, c->dest);
            P.heard(DV_YSF, n > 0U ? who : "?", false);
            break;
        case YSF_EV_NET_START:
            sayCall(DV_YSF, "From the network", c->source, c->dest);
            P.heard(DV_YSF, n > 0U ? who : "?", true);
            break;
        case YSF_EV_RF_END:
        case YSF_EV_RF_LOST:
        {
            char t[64];

            P.heard(DV_YSF, NULL, false);
            snprintf(t, sizeof(t), "[YSF] End of the call, %.1f s, %.1f%% bit errors", (double)c->seconds, (double)c->ber);
            say(t);
            break;
        }
        default:
            break;
    }
}

static void ysfFrame(void* ctx, const uint8_t* frame, bool lost)
{
    (void)ctx;
    ysfCtrlRf(&ysfCtrl, frame, lost);
    if (ysfCtrl.rfState != YSF_RF_LISTENING)
    {
        P.claim(DV_YSF, true);
    }
}

#endif

/* ------------------------------------------------------------------------------------------------------------ */
/* NXDN                                                                                                         */
/* ------------------------------------------------------------------------------------------------------------ */
#if HS_NXDN

static NxdnRx*  nxdnRx;
static NxdnCtrl nxdnCtrl;

static void nxdnNet(void* ctx, const uint8_t* data, uint8_t type)
{
    (void)ctx;
    (void)type;
#if HS_NXDN
    static NxCall call;
    uint8_t p[43];

    netPush(DV_NXDN, p, nxData(&call, C.nxdnTg, data, p));
#else
    (void)data;
#endif
}

static void nxdnRf(void* ctx, const uint8_t* frame, bool eot)
{
    (void)ctx;
    txPush(DV_NXDN, frame, NXDN_FRAME_LENGTH_BYTES, 80U, eot);
}

static void nxdnEvent(void* ctx, const NxdnCall* c)
{
    char from[12], to[12];

    (void)ctx;
    snprintf(from, sizeof(from), "%u", (unsigned int)c->src);
    snprintf(to, sizeof(to), "%s%u", c->group ? "TG " : "", (unsigned int)c->dst);
    switch (c->event)
    {
        case NXDN_EV_RF_START:
        case NXDN_EV_RF_LATE:
            P.claim(DV_NXDN, true);
            sayCall(DV_NXDN, "From the radio", from, to);
            P.heard(DV_NXDN, from, false);
            break;
        case NXDN_EV_NET_START:
            sayCall(DV_NXDN, "From the network", from, to);
            P.heard(DV_NXDN, from, true);
            break;
        case NXDN_EV_RF_END:
        case NXDN_EV_RF_LOST:
        {
            char t[64];

            P.heard(DV_NXDN, NULL, false);
            snprintf(t, sizeof(t), "[NXDN] End of the call, %.1f s, %.1f%% bit errors", (double)c->seconds, (double)c->ber);
            say(t);
            break;
        }
        default:
            break;
    }
}

static void nxdnFrame(void* ctx, const uint8_t* frame, bool lost)
{
    (void)ctx;
    nxdnCtrlRf(&nxdnCtrl, frame, lost);
    if (nxdnCtrl.rfState != NXDN_RF_LISTENING)
    {
        P.claim(DV_NXDN, true);
    }
}

#endif

/* ------------------------------------------------------------------------------------------------------------ */
/* P25                                                                                                          */
/* ------------------------------------------------------------------------------------------------------------ */
#if HS_P25

static P25Modem p25;
static bool     p25Call;                /* the call from the radio is on its way to the network */
static uint32_t p25Errs, p25Bits;

/* the call from the network */
static uint8_t* p25Ldu[2];              /* the records of LDU1 and LDU2, at the places p25gateway keeps them */
static bool     p25Net;
static uint32_t p25NetMs, p25Src, p25Dst;
static uint8_t  p25Lcf, p25Mfid;
static uint8_t  p25LastImbe[11];

static void p25Ids(char from[12], char to[12], uint32_t src, uint32_t dst, bool group)
{
    snprintf(from, 12, "%lu", (unsigned long)src);
    snprintf(to, 12, "%s%lu", group ? "TG " : "", (unsigned long)dst);
}

static void p25Record(const uint8_t* model, unsigned int len, const uint8_t* ldu, unsigned int imbe, unsigned int at, int n, uint32_t v)
{
    uint8_t r[24];

    memcpy(r, model, len);
    if (n == 3)
    {
        r[1] = (uint8_t)(v >> 16);
        r[2] = (uint8_t)(v >> 8);
        r[3] = (uint8_t)v;
    }
    else if (n == 2)
    {
        r[1] = (uint8_t)(v >> 8);
        r[2] = (uint8_t)v;
    }
    if (ldu != NULL)
    {
        audip25decode(ldu, r + at, imbe);
    }
    netPush(DV_P25, r, len);
}

/* An LDU as the nine records of the reflectors (p25gateway: writeLDU1(), writeLDU2()) */
static void p25SendLdu(const uint8_t* ldu, bool second)
{
    const uint32_t lsd = ((uint32_t)lowSpeedData_getLSD1() << 8) | lowSpeedData_getLSD2();

    if (!second)
    {
        const uint32_t dst = C.p25Tg != 0U && getLCF() == P25_LCF_GROUP ? C.p25Tg : getDstId();

        p25Record(REC62, 22U, ldu, 0U, 10U, 0, 0U);
        p25Record(REC63, 14U, ldu, 1U, 1U, 0, 0U);
        p25Record(REC64, 17U, ldu, 2U, 5U, 2, ((uint32_t)getLCF() << 8) | getMFId());
        p25Record(REC65, 17U, ldu, 3U, 5U, 3, dst);
        p25Record(REC66, 17U, ldu, 4U, 5U, 3, getSrcId());
        p25Record(REC67, 17U, ldu, 5U, 5U, 0, 0U);
        p25Record(REC68, 17U, ldu, 6U, 5U, 0, 0U);
        p25Record(REC69, 17U, ldu, 7U, 5U, 0, 0U);
        p25Record(REC6A, 16U, ldu, 8U, 4U, 2, lsd);
    }
    else
    {
        uint8_t mi[P25_MI_LENGTH_BYTES];

        getMI(mi);
        p25Record(REC6B, 22U, ldu, 0U, 10U, 0, 0U);
        p25Record(REC6C, 14U, ldu, 1U, 1U, 0, 0U);
        p25Record(REC6D, 17U, ldu, 2U, 5U, 3, ((uint32_t)mi[0] << 16) | ((uint32_t)mi[1] << 8) | mi[2]);
        p25Record(REC6E, 17U, ldu, 3U, 5U, 3, ((uint32_t)mi[3] << 16) | ((uint32_t)mi[4] << 8) | mi[5]);
        p25Record(REC6F, 17U, ldu, 4U, 5U, 3, ((uint32_t)mi[6] << 16) | ((uint32_t)mi[7] << 8) | mi[8]);
        p25Record(REC70, 17U, ldu, 5U, 5U, 3, ((uint32_t)getAlgId() << 16) | (getKId() & 0xFFFFU));
        p25Record(REC71, 17U, ldu, 6U, 5U, 0, 0U);
        p25Record(REC72, 17U, ldu, 7U, 5U, 0, 0U);
        p25Record(REC73, 16U, ldu, 8U, 4U, 2, lsd);
    }
}

static void p25RfEnd(void)
{
    if (p25Call)
    {
        p25Record(REC80, 17U, NULL, 0U, 0U, 0, 0U);
        sayEnd(DV_P25, p25Errs, p25Bits);
    }
    p25Call = false;
}

static void p25OnLost(void* ctx)
{
    (void)ctx;
    p25RfEnd();
}

static void p25OnFrame(void* ctx, unsigned int duid, uint8_t* frame, unsigned int len)
{
    (void)ctx;
    (void)len;
    if (duid == P25_DUID_TDU || duid == P25_DUID_TDULC)
    {
        p25RfEnd();
        return;
    }
    P.claim(DV_P25, true);
    if (duid == P25_DUID_LDU1)
    {
        const bool ok = decodeLDU1(frame);

        p25Errs += p25RegenerateLDU(frame, true);
        p25Bits += P25_FEC_BITS_PER_LDU;
        lowSpeedData_process(frame);
        if (!p25Call && ok && getSrcId() != 0U)
        {
            char from[12], to[12];

            p25Call = true;
            p25Errs = 0U;
            p25Bits = 0U;
            p25Ids(from, to, getSrcId(), getDstId(), getLCF() == P25_LCF_GROUP);
            sayCall(DV_P25, "From the radio", from, to);
            P.heard(DV_P25, from, false);
        }
        if (p25Call)
        {
            p25SendLdu(frame, false);
        }
    }
    else if (duid == P25_DUID_LDU2 && p25Call)
    {
        (void)decodeLDU2(frame);
        p25Errs += p25RegenerateLDU(frame, true);
        p25Bits += P25_FEC_BITS_PER_LDU;
        lowSpeedData_process(frame);
        p25SendLdu(frame, true);
    }
}

static void p25Air(uint8_t* f, unsigned int len, uint8_t duid, unsigned int ms)
{
    addSync(f);
    encodeNID(f, duid);
    addBusyBits(f, len * 8U, duid == P25_DUID_TERM, duid != P25_DUID_TERM);
    txPush(DV_P25, f, len, ms, duid == P25_DUID_TERM);
}

static void p25NetLc(void)
{
    uint8_t mi[P25_MI_LENGTH_BYTES];

    memset(mi, 0x00, sizeof(mi));
    p25Reset();
    resetNID(C.p25Nac);
    setLCF(p25Lcf);
    setMFId(p25Mfid);
    setSrcId(p25Src);
    setDstId(p25Dst);
    setMI(mi);
    setAlgId(P25_ALGO_UNENCRYPT);
    setKId(0U);
}

static void p25NetEnd(void)
{
    uint8_t f[P25_TERM_FRAME_LENGTH_BYTES];

    if (!p25Net)
    {
        return;
    }
    p25Net = false;
    memset(f, 0x00, sizeof(f));
    resetNID(C.p25Nac);
    p25Air(f, sizeof(f), P25_DUID_TERM, 15U);
    memset(p25Ldu[0], 0x00, 218);
    memset(p25Ldu[1], 0x00, 218);
}

static void p25NetLdu(bool second)
{
    static const uint8_t place[9] = { 0U, 25U, 50U, 75U, 100U, 125U, 150U, 175U, 200U };
    static const uint8_t voice[9] = { 10U, 26U, 55U, 80U, 105U, 130U, 155U, 180U, 204U };
    uint8_t* d = p25Ldu[second ? 1 : 0];
    uint8_t f[P25_LDU_FRAME_LENGTH_BYTES];
    bool any = false;

    for (unsigned int i = 0U; i < 9U; i++)
    {
        any = any || d[place[i]] != 0U;
    }
    if (!any)
    {
        return;
    }
    if (!p25Net)
    {
        char from[12], to[12];

        if (second || d[75] == 0U || d[100] == 0U)
        {
            memset(d, 0x00, 218);       /* a call starts with an LDU1, which says who is calling */
            return;
        }
        p25Lcf = d[51];
        p25Mfid = d[52];
        p25Dst = ((uint32_t)d[76] << 16) | ((uint32_t)d[77] << 8) | d[78];
        p25Src = ((uint32_t)d[101] << 16) | ((uint32_t)d[102] << 8) | d[103];
        p25Net = true;
        memcpy(p25LastImbe, P25_NULL_IMBE, sizeof(p25LastImbe));
        p25Ids(from, to, p25Src, p25Dst, p25Lcf == P25_LCF_GROUP);
        sayCall(DV_P25, "From the network", from, to);
        P.heard(DV_P25, from, true);

        p25NetLc();
        memset(f, 0x00, P25_HDR_FRAME_LENGTH_BYTES);
        encodeHeader(f);
        p25Air(f, P25_HDR_FRAME_LENGTH_BYTES, P25_DUID_HEADER, 82U);
    }

    p25NetLc();
    memset(f, 0x00, sizeof(f));
    if (second)
    {
        encodeLDU2(f);
    }
    else
    {
        encodeLDU1(f);
    }
    for (unsigned int i = 0U; i < 9U; i++)
    {
        if (d[place[i]] != 0U)
        {
            memcpy(p25LastImbe, d + voice[i], sizeof(p25LastImbe));
        }
        audip25encode(f, p25LastImbe, i);       /* a lost record repeats the voice before it */
    }
    lowSpeedData_setLSD1(d[201]);
    lowSpeedData_setLSD2(d[202]);
    lowSpeedData_encode1(f);
    p25Air(f, sizeof(f), second ? P25_DUID_LDU2 : P25_DUID_LDU1, 180U);
    memset(d, 0x00, 218);
}

static void p25NetPacket(const uint8_t* r, size_t len)
{
    static const uint8_t place[9] = { 0U, 25U, 50U, 75U, 100U, 125U, 150U, 175U, 200U };
    static const uint8_t size[9] = { 22U, 14U, 17U, 17U, 17U, 17U, 17U, 17U, 16U };

    if (r[0] == 0x80U)
    {
        p25NetLdu(false);
        p25NetLdu(true);
        p25NetEnd();
        return;
    }
    if (r[0] < 0x62U || r[0] > 0x73U)
    {
        return;
    }

    const unsigned int second = r[0] >= 0x6BU ? 1U : 0U;
    const unsigned int i = r[0] - (second != 0U ? 0x6BU : 0x62U);

    if (len < size[i])
    {
        return;
    }
    p25NetMs = P.ms();
    p25NetLdu(second == 0U);                    /* the last records of the LDU before were lost */
    memcpy(p25Ldu[second] + place[i], r, size[i]);
    if (i == 8U)
    {
        p25NetLdu(second != 0U);
    }
}

#endif

/* ------------------------------------------------------------------------------------------------------------ */
/* DMR                                                                                                          */
/* ------------------------------------------------------------------------------------------------------------ */
#if HS_DMR

#define DMR_RF          0U              /* entries of OpenMT's slotData[]: the call from the radio */
#define DMR_NET         2U              /* and the one from the network */

static DmrModem     dmr;
static bool         dmrKnown;           /* the call from the radio: who is calling whom is known */
static uint32_t     dmrSrc, dmrDst, dmrStream;
static bool         dmrGroup;
static uint8_t      dmrSeq;
static uint32_t     dmrErrs, dmrBits;
static unsigned int dmrBad;             /* voice bursts in a row with too many errors to be voice */

static bool         dmrNet;             /* the call from the network */
static uint32_t     dmrNetStream, dmrNetMs, dmrNetEnded;
static unsigned int dmrNetNext;         /* the voice burst that should come next, 0 = A */
static uint32_t     dmrTalkGroup;       /* the last talk group the radio called, 0 = none yet */

#if HS_CROSS
static void crossOut(unsigned int kind, const uint8_t burst[33]);
#endif

static void dmrIds(char from[12], char to[12], uint32_t src, uint32_t dst, bool group)
{
    snprintf(from, 12, "%lu", (unsigned long)src);
    snprintf(to, 12, "%s%lu", group ? "TG " : "", (unsigned long)dst);
}

static void dmrToNet(unsigned int kind, const uint8_t burst[33])
{
#if HS_DMR
    uint8_t p[55];

#if HS_CROSS
    if (routed())
    {
        crossOut(kind, burst);
        return;
    }
#endif
    netPush(DV_DMR, p, hbBurst(C.dmrId, dmrSeq++, dmrSrc, dmrDst, dmrGroup, 2U, kind, dmrStream, burst, p));
#else
    (void)kind;
    (void)burst;
#endif
}

/* A burst with the link control of an entry: voice header or terminator */
static void dmrLcBurst(uint8_t burst[33], unsigned char type, uint8_t entry)
{
    memset(burst, 0x00, 33);
    DMRFullLC_encode(burst, type, entry);
    DMRSlotType_encode(C.dmrCc, type, burst);
    addDMRDataSync(burst, false);
}

static void dmrRfStart(bool late)
{
    uint8_t b[33];
    char from[12], to[12];

    dmrSrc = DMRLC_getSrcId(DMR_RF);
    dmrDst = DMRLC_getDstId(DMR_RF);
    dmrGroup = DMRLC_getFLCO(DMR_RF) == FLCO_GROUP;
    dmrStream = P.random() | 1U;
    dmrSeq = 0U;
    dmrBad = 0U;
    dmrErrs = 0U;
    dmrBits = 0U;
    dmrKnown = true;
    if (dmrGroup)
    {
        dmrTalkGroup = dmrDst;
    }
    dmrIds(from, to, dmrSrc, dmrDst, dmrGroup);
    sayCall(DV_DMR, late ? "From the radio, joined late" : "From the radio", from, to);
    P.heard(DV_DMR, from, false);
    dmrLcBurst(b, DT_VOICE_LC_HEADER, DMR_RF);
    dmrToNet(HB_DATA + DT_VOICE_LC_HEADER, b);
}

static void dmrRfEnd(void)
{
    if (dmrKnown)
    {
        uint8_t b[33];

        dmrLcBurst(b, DT_TERMINATOR_WITH_LC, DMR_RF);
        dmrToNet(HB_DATA + DT_TERMINATOR_WITH_LC, b);
        sayEnd(DV_DMR, dmrErrs, dmrBits);
    }
    dmrKnown = false;
}

static void dmrOnLost(void* ctx)
{
    (void)ctx;
    dmrRfEnd();
}

static bool dmrOnBurst(void* ctx, int kind, unsigned int index, uint8_t* burst)
{
    unsigned int errors;

    (void)ctx;
    if (kind == 1)
    {
        uint8_t cc = 0U, type = 0U, lc[12];

        DMRSlotType_decode(burst, &cc, &type);
        if (cc != C.dmrCc)
        {
            return dmr.active;
        }
        if (type == DT_VOICE_LC_HEADER)
        {
            if (!DMRFullLC_decode(burst, DT_VOICE_LC_HEADER, lc, DMR_RF))
            {
                return dmr.active;
            }
            if (!dmrKnown)
            {
                DMRLC_decode(lc, DMR_RF);
                if (DMRLC_getFLCO(DMR_RF) != FLCO_GROUP && DMRLC_getFLCO(DMR_RF) != FLCO_USER_USER)
                {
                    return false;
                }
                dmrRfStart(false);
            }
            P.claim(DV_DMR, true);
            return true;
        }
        if (type == DT_TERMINATOR_WITH_LC)
        {
            dmrRfEnd();
            return false;
        }
        return dmr.active && dmrKnown;          /* control and data bursts are not passed on */
    }

    errors = dmrFecErrors(burst, true);
    dmrErrs += errors;
    dmrBits += DMR_FEC_BITS_PER_BURST;
    if (errors > 15U)
    {
        if (!dmr.active || ++dmrBad >= 4U)
        {
            dmrRfEnd();
            return false;
        }
    }
    else
    {
        dmrBad = 0U;
    }
    if (!dmrKnown && index >= 1U && index <= 4U)
    {
        /* joined late: the link control comes round in the bursts B to E */
        DMREMB_decode(burst, DMR_RF);
        if (getColorCode(DMR_RF) == C.dmrCc && DMREmbeddedData_decode(burst, getLCSS(DMR_RF), DMR_RF))
        {
            uint8_t lc[9];

            if (DMREmbeddedData_getRawData(lc, DMR_RF))
            {
                DMRLC_decode(lc, DMR_RF);
                if ((DMRLC_getFLCO(DMR_RF) == FLCO_GROUP || DMRLC_getFLCO(DMR_RF) == FLCO_USER_USER) && DMRLC_getSrcId(DMR_RF) != 0U)
                {
                    dmrRfStart(true);
                }
            }
        }
    }
    if (dmrKnown)
    {
        P.claim(DV_DMR, true);
        dmrToNet(index == 0U ? HB_VOICE_SYNC : index, burst);
    }
    return true;
}

static void dmrNetEnd(void)
{
    uint8_t b[33];

    if (!dmrNet)
    {
        return;
    }
    dmrNet = false;
    dmrNetEnded = dmrNetStream;
    dmrLcBurst(b, DT_TERMINATOR_WITH_LC, DMR_NET);
    txPush(DV_DMR, b, 33U, 60U, true);
}

#if HS_DMR

/* via, who: the mode the call comes from and the caller there, NULL for a call of the DMR network */
static void dmrNetStart(const HbBurst* h, DvMode via, const char* who)
{
    uint8_t b[33];
    char from[12], to[12];

    slotData[DMR_NET].options = 0U;
    DMRLC_setPF(false, DMR_NET);
    DMRLC_setFLCO(h->group ? FLCO_GROUP : FLCO_USER_USER, DMR_NET);
    DMRLC_setFID(FID_ETSI, DMR_NET);
    DMRLC_setSrcId(h->src, DMR_NET);
    DMRLC_setDstId(h->dst, DMR_NET);
    DMREmbeddedData_setLC(DMR_NET);
    dmrNet = true;
    dmrNetStream = h->stream;
    dmrNetNext = 0U;
    dmrIds(from, to, h->src, h->dst, h->group);
    sayCall(via, who != NULL ? "From the network, for DMR" : "From the network", who != NULL ? who : from, to);
    P.heard(via, who != NULL ? who : from, true);
    dmrLcBurst(b, DT_VOICE_LC_HEADER, DMR_NET);
    txPush(DV_DMR, b, 33U, 60U, false);
    txPush(DV_DMR, b, 33U, 60U, false);
}

static void dmrNetVoice(const uint8_t* voice, unsigned int n)
{
    uint8_t b[33];

    memcpy(b, voice, 33);
    (void)dmrFecErrors(b, true);
    if (n == 0U)
    {
        addDMRAudioSync(b, false);
    }
    else
    {
        const uint8_t lcss = DMREmbeddedData_getData(b, (unsigned char)n, DMR_NET);

        setColorCode(C.dmrCc, DMR_NET);
        setPI(false, DMR_NET);
        setLCSS(lcss, DMR_NET);
        DMREMB_encode(b, DMR_NET);
    }
    txPush(DV_DMR, b, 33U, 60U, false);
    dmrNetNext = (n + 1U) % 6U;
}

static void dmrNetPacket(const uint8_t* p, size_t len)
{
    HbBurst h;
    unsigned int n;

    if (!hbParseBurst(p, len, &h))
    {
        return;
    }
    if (dmrNet && h.stream != dmrNetStream)
    {
        if (P.ms() - dmrNetMs < 400U)
        {
            return;                             /* two calls at once: the first one is heard to its end */
        }
        dmrNetEnd();
    }
    if (!dmrNet && h.stream == dmrNetEnded)
    {
        return;                                 /* what follows the end of a call (terminators are repeated) */
    }
    if ((h.kind & HB_DATA) != 0U)
    {
        const unsigned int type = h.kind & 0x0FU;

        if (type == DT_VOICE_LC_HEADER)
        {
            if (!dmrNet)
            {
                dmrNetStart(&h, DV_DMR, NULL);
            }
            dmrNetMs = P.ms();
        }
        else if (type == DT_TERMINATOR_WITH_LC)
        {
            dmrNetEnd();
        }
        return;                                 /* text messages and control bursts are not sent */
    }

    n = (h.kind & HB_VOICE_SYNC) != 0U ? 0U : h.kind & 0x0FU;
    if (n > 5U)
    {
        return;
    }
    if (!dmrNet)
    {
        dmrNetStart(&h, DV_DMR, NULL);
        dmrNetNext = n;
    }
    dmrNetMs = P.ms();

    /* lost packets: silence in their place keeps the bursts in their order */
    for (unsigned int gap = 0U; dmrNetNext != n && gap < 5U; gap++)
    {
        dmrNetVoice(DMR_SILENCE_DATA + 2, dmrNetNext);
    }
    dmrNetVoice(h.burst, n);
}

#endif

/* ---- a DMR radio on a YSF or NXDN reflector: the voice is moved from one wrapping to the other ---- */
#if HS_CROSS

static struct
{
    uint8_t      v[5][CROSS_VOICE];     /* voice that does not fill a frame yet */
    unsigned int n;
    unsigned int count;                 /* frames of this call */
    bool         on;
} xOut, xIn;

static char     xFrom[12];              /* who is calling on the reflector */
static uint32_t xOverMs, xWideMs;
#if HS_CROSS_NXDN
static uint16_t xNxFrom;                /* the caller inside the NXDN frames, which a bridge can have right with a fixed packet header */
static struct
{
    uint8_t      l3[9];                 /* the call message that the voice frames repeat, 18 bits in each of four */
    unsigned int part;                  /* the one that comes next */
    uint16_t     start;                 /* the caller in the message at the start of the call, 0 = missed */
    uint16_t     last;                  /* the caller read last from the voice frames */
    bool         told;
} xNx;
#endif

static void xOutFrame(void)
{
#if HS_CROSS_YSF
    if (C.dmrRoute == DMR_TO_YSF)
    {
        uint8_t p[155];
        char call[11];

        snprintf(call, sizeof(call), "%-10.10s", C.callsign);
        crossYsfPacket(CROSS_YSF_VOICE, call, xOut.count, xOut.v, p);
        netPush(DV_YSF, p, sizeof(p));
    }
#endif
#if HS_CROSS_NXDN
    if (C.dmrRoute == DMR_TO_NXDN)
    {
        uint8_t d[33];

        crossNxdnVoice((xOut.count - 1U) % 4U, C.nxdnRan, C.nxdnId, C.nxdnTg, xOut.v, d);
        nxdnNet(NULL, d, 0U);
    }
#endif
    xOut.count++;
    xOut.n = 0U;
}

static void xOutEdge(bool end)
{
#if HS_CROSS_YSF
    if (C.dmrRoute == DMR_TO_YSF)
    {
        uint8_t p[155];
        char call[11];

        snprintf(call, sizeof(call), "%-10.10s", C.callsign);
        crossYsfPacket(end ? CROSS_YSF_END : CROSS_YSF_HEADER, call, xOut.count, NULL, p);
        netPush(DV_YSF, p, sizeof(p));
    }
#endif
#if HS_CROSS_NXDN
    if (C.dmrRoute == DMR_TO_NXDN)
    {
        uint8_t d[33];

        crossNxdnHeader(end, C.nxdnRan, C.nxdnId, C.nxdnTg, d);
        nxdnNet(NULL, d, 0U);
    }
#endif
    xOut.count++;
}

/* A burst from the radio */
static void crossOut(unsigned int kind, const uint8_t burst[33])
{
    const unsigned int full = C.dmrRoute == DMR_TO_YSF ? 5U : 4U;

    if (kind == HB_DATA + DT_VOICE_LC_HEADER)
    {
        xOut.n = 0U;
        xOut.count = 0U;
        xOut.on = C.dmrRoute != DMR_TO_NXDN || C.nxdnId != 0U;
        if (!xOut.on)
        {
            say("[DMR] Not passed on: enter your NXDN ID on the DMR tab");
            return;
        }
        xOutEdge(false);
        return;
    }
    if (!xOut.on)
    {
        return;
    }
    if (kind == HB_DATA + DT_TERMINATOR_WITH_LC)
    {
        if (xOut.n > 0U)
        {
            while (xOut.n < full)
            {
                memcpy(xOut.v[xOut.n++], CROSS_SILENCE, CROSS_VOICE);
            }
            xOutFrame();
        }
        xOutEdge(true);
        xOut.on = false;
        return;
    }
    if ((kind & HB_DATA) == 0U)
    {
        uint8_t v[3][CROSS_VOICE];

        crossFromDmr(burst, v);
        for (unsigned int i = 0U; i < 3U; i++)
        {
            memcpy(xOut.v[xOut.n++], v[i], CROSS_VOICE);
            if (xOut.n == full)
            {
                xOutFrame();
            }
        }
    }
}

/* Voice for the radio */
static void xInVoice(const uint8_t v[CROSS_VOICE])
{
    memcpy(xIn.v[xIn.n++], v, CROSS_VOICE);
    if (xIn.n == 3U)
    {
        uint8_t b[33];

        memset(b, 0x00, sizeof(b));
        crossToDmr(xIn.v, b);
        dmrNetVoice(b, dmrNetNext);
        xIn.n = 0U;
    }
}

static void xInEnd(void)
{
    if (dmrNet)
    {
        /* DMR ends at the end of a superframe */
        while (xIn.n != 0U || dmrNetNext != 0U)
        {
            xInVoice(CROSS_SILENCE);
        }
        dmrNetEnd();
    }
    xOverMs = P.ms();
}

/* A call begins, or goes on.  false: these packets belong to a call that is not sent.  who tells the calls apart, shown is
   the caller */
static bool xInCall(DvMode m, const char* who, const char* shown, uint32_t id, bool begins)
{
    HbBurst h;

    if (dmrNet)
    {
        if (strcmp(who, xFrom) == 0)
        {
            dmrNetMs = P.ms();
            return true;
        }
        if (P.ms() - dmrNetMs < 400U)
        {
            return false;                       /* two calls at once: the first one is heard to its end */
        }
        xInEnd();
    }
    else if (!begins && strcmp(who, xFrom) == 0 && P.ms() - xOverMs < 300U)
    {
        return false;                           /* a late packet of the call that is over */
    }
    snprintf(xFrom, sizeof(xFrom), "%s", who);
    memset(&h, 0x00, sizeof(h));
    h.src = id;
    h.dst = dmrTalkGroup != 0U ? dmrTalkGroup : C.dmrTg;
    h.group = true;
    h.stream = P.random() | 1U;
    dmrNetStart(&h, m, shown);
    dmrNetMs = P.ms();
    xIn.n = 0U;
    xIn.count = 0U;
    return true;
}

#if HS_CROSS_YSF
static void crossInYsf(const uint8_t* p)
{
    uint8_t v[5][CROSS_VOICE];
    char who[12];
    size_t n = 0U;
    const CrossYsf kind = crossYsfParse(p, v);
    const unsigned int count = p[34] >> 1;

    while (n < 10U && p[14 + n] > ' ' && p[14 + n] < 0x7FU)
    {
        who[n] = (char)p[14 + n];
        n++;
    }
    who[n] = '\0';
    if (n == 0U)
    {
        snprintf(who, sizeof(who), "?");
    }
    if (kind == CROSS_YSF_OVER)
    {
        if (dmrNet && strcmp(who, xFrom) == 0)
        {
            xInEnd();
        }
        return;
    }
    if (kind == CROSS_YSF_WIDE)
    {
        if (!dmrNet)
        {
            if (xWideMs == 0U || P.ms() - xWideMs > 3000U)
            {
                char t[80];

                snprintf(t, sizeof(t), "[YSF] %s talks in the wide mode (VW), which DMR cannot carry", who);
                say(t);
                P.heard(DV_YSF, who, true);
            }
            xWideMs = P.ms() | 1U;
        }
        return;
    }
    if (kind == CROSS_YSF_BAD || !xInCall(DV_YSF, who, who, C.dmrYsfId, kind == CROSS_YSF_START))
    {
        return;
    }
    if (kind == CROSS_YSF_TALK)
    {
        /* silence for up to three lost frames keeps the time */
        const unsigned int lost = xIn.count != 0U ? (count - (xIn.count - 1U) - 1U) & 0x7FU : 0U;

        if (lost == 127U)
        {
            return;                             /* the same packet again */
        }
        for (unsigned int i = 0U; i < 5U * lost && lost <= 3U; i++)
        {
            xInVoice(CROSS_SILENCE);
        }
        for (unsigned int i = 0U; i < 5U; i++)
        {
            xInVoice(v[i]);
        }
        xIn.count = count + 1U;
    }
}
#endif

#if HS_CROSS_NXDN
/* The caller that the voice frames repeat, 0 = not known yet.  Taken when it was the same twice */
static uint16_t xNxVoiceId(const uint8_t d[33])
{
    const unsigned int part = 3U - (d[1] >> 6);
    uint16_t id, was;

    if (part != xNx.part)
    {
        xNx.part = 0U;
        if (part != 0U)
        {
            return 0U;
        }
    }
    for (unsigned int i = 0U; i < 18U; i++)
    {
        DMR_FEC_WRITE(xNx.l3, part * 18U + i, DMR_FEC_READ(d, 16U + i));
    }
    xNx.part = (part + 1U) % 4U;
    if (part != 3U || (xNx.l3[0] & 0x3FU) != 0x01U)
    {
        return 0U;
    }
    id = (uint16_t)((xNx.l3[3] << 8) | xNx.l3[4]);
    was = xNx.last;
    xNx.last = id;
    return id == was ? id : 0U;
}

static void crossInNxdn(const uint8_t* p)
{
    uint8_t v[4][CROSS_VOICE];
    char who[12], shown[12];
    uint16_t src = (uint16_t)((p[5] << 8) | p[6]);
    const CrossNxdn kind = crossNxdnParse(p + 10, v);

    snprintf(who, sizeof(who), "%u", (unsigned int)src);
    if (kind == CROSS_NXDN_OVER)
    {
        if (dmrNet && strcmp(who, xFrom) == 0)
        {
            xInEnd();
        }
        return;
    }
    if (kind == CROSS_NXDN_OTHER)
    {
        return;
    }
    snprintf(shown, sizeof(shown), "%s", who);
    if (kind == CROSS_NXDN_START)
    {
        const uint16_t inner = (uint16_t)((p[18] << 8) | p[19]);

        if (inner != 0U)
        {
            if (dmrNet && strcmp(who, xFrom) == 0 && inner != xNxFrom)
            {
                xInEnd();                       /* the next caller, without an end of the last one */
            }
            snprintf(shown, sizeof(shown), "%u", (unsigned int)inner);
            src = inner;
        }
    }
    {
        const bool was = dmrNet;
        const uint32_t stream = dmrNetStream;

        if (!xInCall(DV_NXDN, who, shown, src != 0U ? src : 1U, kind == CROSS_NXDN_START))
        {
            return;
        }
        if (!was || stream != dmrNetStream)
        {
            xNxFrom = src;                      /* a new call */
            memset(&xNx, 0x00, sizeof(xNx));
            xNx.start = kind == CROSS_NXDN_START ? src : 0U;
        }
    }
    if (kind == CROSS_NXDN_TALK)
    {
        const uint16_t id = xNxVoiceId(p + 10);

        if (id != 0U && (!xNx.told || id != xNxFrom))
        {
            char t[96];

            snprintf(t, sizeof(t), "[NXDN] Caller in the packets %s, at the start %u, in the voice %u", who, (unsigned int)xNx.start,
                     (unsigned int)id);
            say(t);
            xNx.told = true;
        }
        if (id != 0U && id != xNxFrom)
        {
            /* the call goes on under the ID of the voice */
            snprintf(shown, sizeof(shown), "%u", (unsigned int)id);
            xInEnd();
            (void)xInCall(DV_NXDN, who, shown, id, true);
            xNxFrom = id;
        }
    }
    for (unsigned int i = 0U; i < 4U && kind == CROSS_NXDN_TALK; i++)
    {
        xInVoice(v[i]);
    }
}
#endif

static void crossIn(DvMode m, const uint8_t* p)
{
    (void)m;
    (void)p;
#if HS_CROSS_YSF
    if (m == DV_YSF)
    {
        crossInYsf(p);
    }
#endif
#if HS_CROSS_NXDN
    if (m == DV_NXDN)
    {
        crossInNxdn(p);
    }
#endif
}

#endif

#endif

/* ------------------------------------------------------------------------------------------------------------ */
/* Receive task                                                                                                 */
/* ------------------------------------------------------------------------------------------------------------ */

static volatile int rfOwner = -1;       /* the mode of the call that is being received */

static bool rfBusy(int m)
{
    if (!running[m])
    {
        return false;
    }
    switch (m)
    {
#if HS_YSF
        case DV_YSF:
            return ysfRx->tracking && !ysfRx->prov;
#endif
#if HS_NXDN
        case DV_NXDN:
            return nxdnRx->tracking && !nxdnRx->prov;
#endif
#if HS_P25
        case DV_P25:
            return p25.active;
#endif
#if HS_DMR
        case DV_DMR:
            return dmr.active;
#endif
        default:
            return false;
    }
}

static void rxReset(int except)
{
#if HS_YSF
    if (running[DV_YSF] && except != DV_YSF)
    {
        if (ysfCtrl.rfState != YSF_RF_LISTENING)
        {
            ysfCtrlRf(&ysfCtrl, NULL, true);
        }
        ysfRxReset(ysfRx);
    }
#endif
#if HS_NXDN
    if (running[DV_NXDN] && except != DV_NXDN)
    {
        if (nxdnCtrl.rfState != NXDN_RF_LISTENING)
        {
            nxdnCtrlRf(&nxdnCtrl, NULL, true);
        }
        nxdnRxReset(nxdnRx);
    }
#endif
#if HS_P25
    if (running[DV_P25] && except != DV_P25)
    {
        p25RfEnd();
        p25mReset(&p25);
    }
#endif
#if HS_DMR
    if (running[DV_DMR] && except != DV_DMR)
    {
        dmrRfEnd();
        dmrmReset(&dmr);
    }
#endif
}

void dvRxReset(void)
{
    P.lock();
    rxReset(-1);
    rfOwner = -1;
    P.unlock();
}

bool dvRxActive(void)
{
    return rfOwner >= 0;
}

void dvRx(const int16_t* s, unsigned int count)
{
    const int only = rfOwner;           /* while a call is received the other receivers rest */
    int owner = -1;

    P.lock();
#if HS_YSF
    if (running[DV_YSF] && (only < 0 || only == DV_YSF))
    {
        ysfRxSamples(ysfRx, s, count);
    }
#endif
#if HS_NXDN
    if (running[DV_NXDN] && (only < 0 || only == DV_NXDN))
    {
        nxdnRxSamples(nxdnRx, s, count);
    }
#endif
#if HS_P25
    if (running[DV_P25] && (only < 0 || only == DV_P25))
    {
        p25mSamples(&p25, s, count);
    }
#endif
#if HS_DMR
    if (running[DV_DMR] && (only < 0 || only == DV_DMR))
    {
        dmrmSamples(&dmr, s, count);
    }
#endif
    for (int m = 0; m < DV_COUNT && owner < 0; m++)
    {
        if (rfBusy(m))
        {
            owner = m;
        }
    }
    if (owner != rfOwner)
    {
        rxReset(owner);
        rfOwner = owner;
    }
    P.unlock();
}

/* ------------------------------------------------------------------------------------------------------------ */
/* Loop                                                                                                         */
/* ------------------------------------------------------------------------------------------------------------ */

static void applyCalls(void)
{
#if HS_YSF
    ysfCtrlSetCallsign(&ysfCtrl, C.callsign);
#endif
#if HS_NXDN
    nxdnCtrl.ran = C.nxdnRan;
#endif
#if HS_P25
    p25.nac = C.p25Nac;
#endif
}

/* The memory and the start state of a mode; it keeps the memory when it is switched off */
static void modeOn(DvMode m)
{
    bool ok = false;

    if (running[m])
    {
        return;
    }
#if HS_YSF
    if (m == DV_YSF)
    {
        static YsfRx rx;

        if (rx.y == NULL)
        {
            rx.y = (float*)P.alloc(YSF_RX_RING * sizeof(float));
        }
        ok = rx.y != NULL;
        if (ok)
        {
            ysfRx = &rx;
            ysfRxInit(ysfRx, ysfFrame, NULL, YSF_SHAPE_RRC);
            ysfCtrlInit(&ysfCtrl);
            ysfCtrl.sendNet = ysfNet;
            ysfCtrl.sendRf = ysfRf;
            ysfCtrl.event = ysfEvent;
        }
    }
#endif
#if HS_NXDN
    if (m == DV_NXDN)
    {
        static NxdnRx rx;

        if (rx.y == NULL)
        {
            rx.y = (float*)P.alloc(NXDN_RX_RING * sizeof(float));
        }
        ok = rx.y != NULL;
        if (ok)
        {
            nxdnRx = &rx;
            nxdnRxInit(nxdnRx, nxdnFrame, NULL, NXDN_SHAPE_RRC);
            nxdnCtrlInit(&nxdnCtrl);
            nxdnCtrl.sendNet = nxdnNet;
            nxdnCtrl.sendRf = nxdnRf;
            nxdnCtrl.event = nxdnEvent;
        }
    }
#endif
#if HS_P25
    if (m == DV_P25)
    {
        static int16_t* ring;

        if (ring == NULL)
        {
            ring = (int16_t*)P.alloc(P25M_RING * sizeof(int16_t));
        }
        if (ring != NULL && p25Ldu[0] == NULL)
        {
            p25Ldu[0] = (uint8_t*)P.alloc(2U * 218U);
            p25Ldu[1] = p25Ldu[0] != NULL ? p25Ldu[0] + 218 : NULL;
        }
        ok = ring != NULL && p25Ldu[0] != NULL;
        if (ok)
        {
            memset(p25Ldu[0], 0x00, 2U * 218U);
            p25mInit(&p25, ring, C.p25Nac, p25OnFrame, p25OnLost, NULL);
            p25Reset();
            resetNID(C.p25Nac);
        }
    }
#endif
#if HS_DMR
    if (m == DV_DMR)
    {
        static int16_t* ring;

        if (ring == NULL)
        {
            ring = (int16_t*)P.alloc(DMRM_RING * sizeof(int16_t));
        }
        ok = ring != NULL;
        if (ok)
        {
            dmrmInit(&dmr, ring, dmrOnBurst, dmrOnLost, NULL);
        }
    }
#endif
    if (ok && txq == NULL)
    {
        txq = (TxItem*)P.alloc(TXQ * sizeof(TxItem));
    }
    if (ok && netq == NULL)
    {
        netq = (NetItem*)P.alloc(NETQ * sizeof(NetItem));
    }
    running[m] = ok && txq != NULL && netq != NULL;
    if (!running[m] && dvModeBuilt(m))
    {
        char t[80];

        snprintf(t, sizeof(t), "[%s] Not enough memory: switch on PSRAM in the Tools menu", dvModeName(m));
        say(t);
    }
}

void dvBegin(const DvPort* port, const DvConfig* cfg)
{
    P = *port;
    C = *cfg;
    for (int m = 0; m < DV_COUNT; m++)
    {
        linkStart((DvMode)m);
        if (C.mode[m].on && dvModeBuilt((DvMode)m))
        {
            modeOn((DvMode)m);
        }
    }
    applyCalls();
}

void dvConfigure(const DvConfig* n)
{
    const bool call = strcmp(n->callsign, C.callsign) != 0;
    bool change[DV_COUNT];

    P.lock();
    for (int m = 0; m < DV_COUNT; m++)
    {
        const DvModeCfg *a = &n->mode[m], *b = &C.mode[m];

        change[m] = call || a->on != b->on || strcmp(a->host, b->host) != 0 || a->port != b->port;
    }
    change[DV_NXDN] = change[DV_NXDN] || n->nxdnTg != C.nxdnTg;
    change[DV_DMR] = change[DV_DMR] || n->dmrId != C.dmrId || n->dmrCc != C.dmrCc || strcmp(n->dmrPass, C.dmrPass) != 0 ||
                     n->rxHz != C.rxHz || n->txHz != C.txHz;
    if (n->dmrRoute != C.dmrRoute || n->mode[DV_DMR].on != C.mode[DV_DMR].on)
    {
        change[DV_YSF] = change[DV_YSF] || n->dmrRoute == DMR_TO_YSF || C.dmrRoute == DMR_TO_YSF;
        change[DV_NXDN] = change[DV_NXDN] || n->dmrRoute == DMR_TO_NXDN || C.dmrRoute == DMR_TO_NXDN;
        change[DV_DMR] = true;
    }
    for (int m = 0; m < DV_COUNT; m++)
    {
        if (change[m] && dvNetOn((DvMode)m))
        {
            linkLeave((DvMode)m);
        }
    }
    rxReset(-1);
    rfOwner = -1;
#if HS_DMR
    if (change[DV_DMR])
    {
        dmrNetEnd();                            /* a call that is being sent ends in order */
        dmrTalkGroup = 0U;
    }
    if (n->dmrTg != C.dmrTg)
    {
        dmrTalkGroup = 0U;                      /* set on the web page */
    }
#endif
    C = *n;
    for (int m = 0; m < DV_COUNT; m++)
    {
        if (!C.mode[m].on || !dvModeBuilt((DvMode)m))
        {
            running[m] = false;
        }
        else
        {
            modeOn((DvMode)m);
        }
        if (change[m])
        {
            linkStart((DvMode)m);
        }
    }
    applyCalls();
    P.unlock();
}

uint32_t dvTalkGroup(void)
{
#if HS_CROSS
    return routed() ? dmrTalkGroup : 0U;
#else
    return 0U;
#endif
}

void dvLink(DvMode m, bool on)
{
    P.lock();
    linkLeave(m);
    C.mode[m].link = on;
    linkStart(m);
    P.unlock();
}

/* What a link needs is set, and the network of the mode is built in */
bool dvCanLink(DvMode m)
{
    return dvNetOn(m) && netBuilt(m) && C.mode[m].host[0] != '\0' && (m != DV_DMR || C.dmrId != 0U) &&
           (m != DV_NXDN || C.nxdnTg != 0U);
}

bool dvLinked(DvMode m)
{
    return dvNetOn(m) && links[m].state == 9;
}

void dvStatus(DvMode m, char* out, size_t size)
{
    if (!C.mode[m].on && !routedTo(m))
    {
        snprintf(out, size, "Off");
    }
    else if (m == DV_DMR && routed())
    {
        const bool toYsf = C.dmrRoute == DMR_TO_YSF;

        snprintf(out, size, "Not used, calls go to the %s reflector%s", toYsf ? "YSF" : "NXDN",
                 !toYsf && C.nxdnId == 0U ? ". Enter your NXDN ID on the DMR tab" : "");
    }
    else if (!running[m] && !routedTo(m))
    {
        snprintf(out, size, "Not enough memory: switch on PSRAM and load the sketch again");
    }
    else if (!netBuilt(m))
    {
        snprintf(out, size, "Built without its network");
    }
    else if (links[m].state == 9)
    {
        snprintf(out, size, "Linked to %s", C.mode[m].host);
    }
    else if (!C.mode[m].link)
    {
        snprintf(out, size, "Unlinked");
    }
    else
    {
        snprintf(out, size, "Not linked: %s", links[m].why);
    }
}

#if HS_DMR && HS_DMR_NETWORK
/* The login: request, salt, key, accepted, settings, accepted */
static void hbLoginStep(const uint8_t* p, size_t len)
{
    Link* l = &links[DV_DMR];
    static uint8_t out[302];

    if (len >= 6U && memcmp(p, "MSTNAK", 6) == 0)
    {
        if (l->state == 2)
        {
            linkDown(DV_DMR, 60000U, "refused: wrong password, or the DMR id is not registered there");
        }
        else if (l->state != 0)
        {
            linkDown(DV_DMR, 15000U, "refused by the network (DMR id?)");
        }
        say("[DMR] The network refused");
        return;
    }
    if (len >= 5U && memcmp(p, "MSTCL", 5) == 0)
    {
        linkDown(DV_DMR, 15000U, "the network closed the link");
        return;
    }
    if (len < 6U || memcmp(p, "RPTACK", 6) != 0)
    {
        return;
    }
    l->tryMs = P.ms();
    l->retryMs = 10000U;
    if (l->state == 1 && len >= 10U)
    {
        memcpy(l->salt, p + 6, 4);
        l->state = 2;
        snprintf(l->why, sizeof(l->why), "sending the password");
        P.send(DV_DMR, out, hbKey(C.dmrId, l->salt, C.dmrPass, out));
    }
    else if (l->state == 2)
    {
        const HbStation s = { C.callsign, C.rxHz, C.txHz, C.dmrCc };

        l->state = 3;
        snprintf(l->why, sizeof(l->why), "sending the settings");
        P.send(DV_DMR, out, hbConfig(C.dmrId, &s, out));
    }
    else if (l->state == 3)
    {
        linkUp(DV_DMR);
    }
}
#endif

/* A packet with a call from the network (or from the echo test).  The lock is held. */
static bool isData(DvMode m, const uint8_t* p, size_t len)
{
    switch (m)
    {
        case DV_YSF:
            return len == 155U && memcmp(p, "YSFD", 4) == 0;
        case DV_NXDN:
            return len == 43U && memcmp(p, "NXDND", 5) == 0;
        case DV_P25:
            return len > 11U;
        case DV_DMR:
            return len >= 53U && memcmp(p, "DMRD", 4) == 0;
        default:
            return false;
    }
}

static void netData(DvMode m, const uint8_t* p, size_t len)
{
    (void)len;
    if (rfOwner >= 0 || !P.claim(routedTo(m) ? DV_DMR : m, false))
    {
        return;
    }
#if HS_CROSS
    if (routedTo(m))
    {
        crossIn(m, p);
        return;
    }
#endif
#if HS_YSF
    if (m == DV_YSF)
    {
        ysfCtrlNet(&ysfCtrl, p + 4);
    }
#endif
#if HS_NXDN
    if (m == DV_NXDN)
    {
        uint8_t d[NXDN_NET_DATA_LENGTH];

        memset(d, 0x00, sizeof(d));
        memcpy(d, p + 10, 33);
        nxdnCtrlNet(&nxdnCtrl, d);
    }
#endif
#if HS_P25
    if (m == DV_P25)
    {
        p25NetPacket(p, len);
    }
#endif
#if HS_DMR
    if (m == DV_DMR)
    {
        dmrNetPacket(p, len);
    }
#endif
}

/* ---- echo test: what would go to the network is kept, and comes back as if the network had sent it ---- */
#define ECHO_ITEMS      1600U           /* 30 s; P25 has the most packets, 50 a second */
#define ECHO_WAIT_MS    1200U           /* from the last packet of the call to the answer */
#define ECHO_OFF_MS     600000U         /* without a call it switches itself off */

typedef struct
{
    uint32_t ms;
    NetItem  item;
} EchoItem;

static EchoItem*    echoBuf;
static bool         echoOn;
static bool         echoPlay;
static unsigned int echoCount, echoPos;
static uint32_t     echoMs;             /* recording: time of the last packet; playing: of the start */

static void echoStore(const NetItem* i)
{
    const uint32_t now = P.ms();

    if (echoPlay)
    {
        echoPlay = false;               /* the radio talks again: a new recording */
        echoCount = 0U;
    }
    echoMs = now;
    if (echoCount < ECHO_ITEMS)
    {
        echoBuf[echoCount].ms = now;
        echoBuf[echoCount].item = *i;
        echoCount++;
    }
}

static void echoService(void)
{
    const uint32_t now = P.ms();
    char t[80];

    if (!echoOn)
    {
        return;
    }
    if (!echoPlay)
    {
        if (echoCount == 0U)
        {
            if (now - echoMs > ECHO_OFF_MS)
            {
                echoOn = false;
                say("[ECHO] Switched off: no call for 10 minutes");
            }
            return;
        }
        if (now - echoMs < ECHO_WAIT_MS || rfOwner >= 0)
        {
            return;
        }
        snprintf(t, sizeof(t), "[ECHO] Playing %.1f s of %s", (double)(echoBuf[echoCount - 1U].ms - echoBuf[0].ms) / 1000.0,
                 dvModeName((DvMode)echoBuf[0].item.mode));
        say(t);
        echoPlay = true;
        echoPos = 0U;
        echoMs = now;
    }
    P.lock();
    while (echoPos < echoCount && now - echoMs >= echoBuf[echoPos].ms - echoBuf[0].ms)
    {
        const NetItem* i = &echoBuf[echoPos++].item;

        if (dvNetOn((DvMode)i->mode) && isData((DvMode)i->mode, i->data, i->len))
        {
            netData((DvMode)i->mode, i->data, i->len);
        }
    }
    P.unlock();
    if (echoPos >= echoCount)
    {
        echoPlay = false;
        echoCount = 0U;
        echoMs = now;
    }
}

bool dvEcho(bool on)
{
    if (on && echoBuf == NULL)
    {
        echoBuf = (EchoItem*)P.alloc(ECHO_ITEMS * sizeof(EchoItem));
    }
    echoOn = on && echoBuf != NULL;
    echoPlay = false;
    echoCount = 0U;
    echoMs = P.ms();

    return echoOn == on;
}

bool dvEchoOn(void)
{
    return echoOn;
}

void dvEchoStatus(char* out, size_t size)
{
    snprintf(out, size, "%s", !echoOn ? "Off" : (echoPlay ? "Playing" : (echoCount > 0U ? "Recording" : "On, waiting for a call")));
}

void dvReceive(DvMode m, const uint8_t* p, size_t len)
{
    Link* l = &links[m];

    if (!dvNetOn(m) || !C.mode[m].link || len == 0U)
    {
        return;
    }
    P.lock();
    l->rxMs = P.ms();
    if (isData(m, p, len))
    {
        if (netBuilt(m) && l->state == 9 && !echoOn)
        {
            netData(m, p, len);
        }
    }
#if HS_YSF && HS_YSF_REFLECTOR
    else if (m == DV_YSF)
    {
        if (len >= 14U && memcmp(p, "YSFP", 4) == 0 && l->state != 9)
        {
            linkUp(m);
        }
    }
#endif
#if HS_NXDN && HS_NXDN_REFLECTOR
    else if (m == DV_NXDN)
    {
        if (len == 17U && memcmp(p, "NXDNP", 5) == 0 && l->state != 9)
        {
            linkUp(m);
        }
    }
#endif
#if HS_P25 && HS_P25_REFLECTOR
    else if (m == DV_P25)
    {
        if (len == 11U && p[0] == 0xF0U && l->state != 9)
        {
            linkUp(m);
        }
    }
#endif
#if HS_DMR && HS_DMR_NETWORK
    else if (m == DV_DMR)
    {
        hbLoginStep(p, len);
    }
#endif
    P.unlock();
}

void dvLoop(void)
{
    static uint32_t last;
    const uint32_t now = P.ms();

    if (netq != NULL)
    {
        while (netTail != netHead)
        {
            const NetItem* i = &netq[netTail];

            if (echoOn)
            {
                echoStore(i);
            }
            else if (links[i->mode].state == 9 && C.mode[i->mode].link)
            {
                P.send((DvMode)i->mode, i->data, i->len);
            }
            __sync_synchronize();
            netTail = (uint8_t)((netTail + 1U) % NETQ);
        }
    }
    echoService();
    if (now - last < 20U)
    {
        return;
    }
    P.lock();
#if HS_YSF
    if (running[DV_YSF])
    {
        ysfCtrlClock(&ysfCtrl, now - last);
    }
#endif
#if HS_NXDN
    if (running[DV_NXDN])
    {
        nxdnCtrlClock(&nxdnCtrl, now - last);
    }
#endif
#if HS_P25
    if (p25Net && P.ms() - p25NetMs > NET_LOST_MS)
    {
        p25NetEnd();
    }
#endif
#if HS_DMR
    if (dmrNet && P.ms() - dmrNetMs > NET_LOST_MS)      /* not "now": a packet may have come since then */
    {
        dmrNetEnd();
    }
#endif
    last = now;
    P.unlock();
    for (int m = 0; m < DV_COUNT; m++)
    {
        linkService((DvMode)m);
    }
}

/* ------------------------------------------------------------------------------------------------------------ */
/* Radio task: transmitter                                                                                      */
/* ------------------------------------------------------------------------------------------------------------ */

#if HS_DMR
/* What fills the 60 ms period behind a burst (MMDVM's CDMRDMOTX), and the bytes in front of a transmission */
static const uint8_t DMR_FILL[39] = {
    0x63U, 0xEAU, 0x00U, 0x76U, 0x6CU, 0x76U, 0xC4U, 0x52U, 0xC8U, 0x78U, 0x09U, 0x2DU, 0xB8U,
    0x79U, 0x27U, 0x57U, 0x9BU, 0x31U, 0xBCU, 0x3EU, 0xEAU, 0x45U, 0xC3U, 0x30U, 0x49U, 0x17U,
    0x93U, 0xAEU, 0x8BU, 0x6DU, 0xA4U, 0xA5U, 0xADU, 0xA2U, 0xF1U, 0x35U, 0xB5U, 0x3CU, 0x1EU };
#endif

typedef enum
{
    TX_PREAMBLE = 0,
    TX_FRAME,
    TX_FILL,
    TX_WAIT,                            /* nothing is queued */
    TX_FLUSH,
    TX_DONE
} TxStage;

static struct
{
    DvMode         mode;
    TxStage        stage;
    PulseTx        pulse;
    const uint8_t* data;
    unsigned int   len, pos, dibit;
    unsigned int   left;                /* symbols of the preamble or the flush */
    bool           eot;
    bool           own;                 /* data is the queue's item: give it back */
    unsigned int   starved;             /* symbols without anything to send */
    unsigned int   baud;
    float          buf[10];
    unsigned int   bufPos;
    uint8_t        idle[33];
} tx;

bool dvTxReady(void)
{
    uint8_t i = txTail;
    unsigned int ms = 0U;

    if (txq == NULL || txHead == i)
    {
        return false;
    }
    __sync_synchronize();
    for (; i != txHead; i = (uint8_t)((i + 1U) % TXQ))
    {
        ms += txq[i].ms;
        if (txq[i].eot)
        {
            return true;
        }
    }

    const uint32_t first = txFirstMs;       /* read before the clock: the other core may set it in between */

    return ms >= JITTER_MS || P.ms() - first > JITTER_MAX_MS;
}

void dvTxDrop(void)
{
    txTail = txHead;
}

DvMode dvTxStart(void)
{
    static const uint16_t preambleMs[DV_COUNT] = { 250U, 100U, 200U, 360U };
    static const PulseKind kind[DV_COUNT] = { PULSE_YSF, PULSE_NXDN, PULSE_P25, PULSE_DMR };

    tx.mode = (DvMode)txq[txTail].mode;
    pulseInit(&tx.pulse, kind[tx.mode]);
    tx.baud = tx.mode == DV_NXDN ? 2400U : 4800U;
    tx.left = (preambleMs[tx.mode] * tx.baud / 1000U) & ~3U;
    tx.stage = TX_PREAMBLE;
    tx.starved = 0U;
    tx.bufPos = tx.pulse.sps;
    tx.own = false;
#if HS_DMR
    memcpy(tx.idle, DMR_IDLE_DATA + 2, sizeof(tx.idle));
    DMRSlotType_encode(C.dmrCc, DT_IDLE, tx.idle);
    addDMRDataSync(tx.idle, false);
#endif
    return tx.mode;
}

static void txLoad(const uint8_t* data, unsigned int len, TxStage stage)
{
    tx.data = data;
    tx.len = len;
    tx.pos = 0U;
    tx.dibit = 0U;
    tx.stage = stage;
}

/* The next thing to send: a queued frame, or what the mode does without one */
static void txNext(void)
{
    if (tx.own)
    {
        tx.own = false;
        __sync_synchronize();
        txTail = (uint8_t)((txTail + 1U) % TXQ);
    }
    if (tx.eot && tx.stage != TX_PREAMBLE)
    {
        tx.stage = TX_FLUSH;
        tx.left = tx.pulse.span + 1U;
        return;
    }
    if (txTail != txHead && txq[txTail].mode == (uint8_t)tx.mode)
    {
        __sync_synchronize();
        tx.eot = txq[txTail].eot;
        tx.own = true;
        tx.starved = 0U;
        txLoad(txq[txTail].data, txq[txTail].len, TX_FRAME);
        return;
    }
    if (tx.starved > STARVE_MS * tx.baud / 1000U || txTail != txHead)
    {
        tx.stage = TX_FLUSH;
        tx.left = tx.pulse.span + 1U;
        return;
    }
#if HS_DMR
    if (tx.mode == DV_DMR)
    {
        tx.starved += 288U;
        txLoad(tx.idle, sizeof(tx.idle), TX_FRAME);
        return;
    }
#endif
    tx.stage = TX_WAIT;
}

static int txSymbol(void)
{
    for (;;)
    {
        switch (tx.stage)
        {
            case TX_PREAMBLE:
                if (tx.left == 0U)
                {
                    tx.eot = false;
                    txNext();
                    break;
                }
                tx.left--;
                /* bytes of 0x77 (+3 -3), DMR: 0x5F (+3 +3 -3 -3) */
                return tx.mode == DV_DMR ? ((tx.left & 2U) != 0U ? 3 : -3) : ((tx.left & 1U) != 0U ? 3 : -3);

            case TX_FRAME:
            case TX_FILL:
                if (tx.pos == tx.len)
                {
#if HS_DMR
                    if (tx.mode == DV_DMR && tx.stage == TX_FRAME && !tx.eot)
                    {
                        const bool own = tx.own;

                        txLoad(DMR_FILL, sizeof(DMR_FILL), TX_FILL);
                        tx.own = own;
                        break;
                    }
#endif
                    txNext();
                    break;
                }
                else
                {
                    const int s = pulseDibit(tx.data[tx.pos] >> (6U - 2U * tx.dibit));

                    if (++tx.dibit == 4U)
                    {
                        tx.dibit = 0U;
                        tx.pos++;
                    }
                    return s;
                }

            case TX_WAIT:
                tx.starved++;
                txNext();
                if (tx.stage == TX_WAIT)
                {
                    return 0;
                }
                break;

            case TX_FLUSH:
                if (tx.left == 0U)
                {
                    tx.stage = TX_DONE;
                }
                else
                {
                    tx.left--;
                }
                return 0;

            default:
                return 0;
        }
    }
}

bool dvTxSamples(float* hz, unsigned int count)
{
    if (tx.stage == TX_DONE)
    {
        return false;
    }
    for (unsigned int i = 0U; i < count; i++)
    {
        if (tx.bufPos >= tx.pulse.sps)
        {
            pulseSymbol(&tx.pulse, txSymbol(), tx.buf);
            tx.bufPos = 0U;
        }
        hz[i] = tx.buf[tx.bufPos++];
    }
    return true;
}

#endif
