/* net.c - "local wireless" play over the Internet, without Nintendo's servers.
 *
 * The game's local wireless mode talks to two services: ldn:u (find / create / join a local network) and bsd:u
 * (BSD sockets, used by the game's netcode over that network). Both are emulated here on top of a room server
 * (tools/room_server.py): every player's runtime connects to the room with TCP, the room gives each player a
 * virtual address 169.254.11.N, keeps the list of open networks, and relays the game's packets between players.
 *
 * Settings (environment): SSBU_ROOM=host[:port] (default port 41414), SSBU_NICK=<name shown to others>.
 * Without SSBU_ROOM the services still work but no other player can be found.
 *
 * Room protocol: frames of u32 length (type byte + payload), u8 type, payload. Little-endian.
 *   client -> room: 1 HELLO(u32 version, char nick[33], u32 game build: 0 = 1.0.0, 13 = 13.0.5)  2 SCAN(u64 local communication id, 0 = any)
 *                   3 CREATE(NetworkInfo)  4 UPDATE(NetworkInfo)  5 DESTROY  6 CONNECT(u32 host ip, char nick[33], u16 ver)
 *                   7 DISCONNECT  8 DATA(u32 src ip, u16 src port, u32 dst ip, u16 dst port, u8 proto, bytes)  9 REJECT(u32 ip)
 *   room -> client: 1 WELCOME(u32 ip, u32 mask, u8 mac[6])  2 SCAN_RESULT(u32 n, n x NetworkInfo)  3 NETINFO(NetworkInfo)
 *                   4 CONNECT_RESULT(u32 0 = ok)  5 DISCONNECTED(u32 reason)  8 DATA (as above)
 * Addresses inside ldn structures are host-order u32 (169.254.11.2 = 0xA9FE0B02); sockaddr ports/addresses are big-endian. */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "services.h"
#include "recomp.h"

#define DEF(var, nm, ...) static ServiceDef var = {nm, NULL, {__VA_ARGS__, {0, NULL}}}
static uint32_t ok(Service *s, IpcReq *r) { return 0; }

#define ROOM_VERSION 1
#define LDN_RESULT(desc) (((desc) << 9) | 203)
#define LDN_BAD_STATE    LDN_RESULT(32)
#define LDN_CONNECT_FAIL LDN_RESULT(64)
#define NETINFO_SIZE 0x480

static IpcBuf *in_buf(IpcReq *r, int i)  { if (r->na > i && r->a[i].size) return &r->a[i]; if (r->nx > i) return &r->x[i]; return NULL; }
static IpcBuf *out_buf(IpcReq *r, int i) { if (r->nb > i && r->b[i].size) return &r->b[i]; if (r->nc > i) return &r->c[i]; return NULL; }

/* ---------------------------------------------------------------- shared state */
static CRITICAL_SECTION g_lock; static CONDITION_VARIABLE g_cv; static int g_lock_ready;
static void net_lock_init(void) { if (!g_lock_ready) { InitializeCriticalSection(&g_lock); InitializeConditionVariable(&g_cv); g_lock_ready = 1; } }

static SOCKET g_room = INVALID_SOCKET; static CRITICAL_SECTION g_send_lock;
static uint32_t g_ip = 0xA9FE0B00 | 0xFE, g_mask = 0xFFFFFF00;   /* until the room assigns one */
static uint8_t g_mac[6] = {2, 0, 0, 0, 11, 0xFE};
static char g_nick[33] = "Joueur";

/* ldn */
enum { LDN_NONE, LDN_INIT, LDN_AP, LDN_AP_CREATED, LDN_STATION, LDN_STATION_CONNECTED, LDN_ERROR };
static int g_ldn_state; static uint32_t g_ldn_event;
static uint8_t g_netinfo[NETINFO_SIZE], g_netinfo_seen[NETINFO_SIZE];
static uint8_t g_adv[0x180]; static uint16_t g_adv_size;
static uint16_t g_disconnect_reason;
static uint8_t *g_scan; static uint32_t g_scan_n; static int g_scan_done;
static int g_connect_done, g_connect_res;

/* sockets */
typedef struct Pkt { struct Pkt *next; uint32_t src_ip; uint16_t src_port; uint32_t n; uint8_t data[]; } Pkt;
typedef struct Sock { int used, type, nonblock; uint16_t port; uint32_t peer_ip; uint16_t peer_port; Pkt *head, *tail; uint32_t queued; } Sock;
#define NSOCK 64
static Sock g_sock[NSOCK]; static uint16_t g_next_port = 49152;

static void ldn_signal(void) { if (g_ldn_event) event_signal(g_ldn_event); }

/* ---------------------------------------------------------------- room connection */
static int room_send(uint8_t type, const void *a, uint32_t na, const void *b, uint32_t nb) {
    if (g_room == INVALID_SOCKET) return -1;
    uint8_t hdr[5]; uint32_t len = 1 + na + nb; memcpy(hdr, &len, 4); hdr[4] = type;
    EnterCriticalSection(&g_send_lock);
    int ok1 = send(g_room, (const char *)hdr, 5, 0) == 5 && (!na || send(g_room, a, (int)na, 0) == (int)na) && (!nb || send(g_room, b, (int)nb, 0) == (int)nb);
    LeaveCriticalSection(&g_send_lock);
    return ok1 ? 0 : -1;
}
static int recv_all(SOCKET s, uint8_t *p, uint32_t n) { while (n) { int k = recv(s, (char *)p, (int)n, 0); if (k <= 0) return -1; p += k; n -= (uint32_t)k; } return 0; }

static Sock *sock_by_port(uint16_t port, int type) {
    for (int i = 0; i < NSOCK; i++) if (g_sock[i].used && g_sock[i].port == port && g_sock[i].type == type) return &g_sock[i];
    return NULL;
}
static void deliver(uint32_t src_ip, uint16_t src_port, uint16_t dst_port, uint8_t proto, const uint8_t *d, uint32_t n) {   /* g_lock held */
    Sock *s = sock_by_port(dst_port, proto == 17 ? 2 : 1);
    if (!s || s->queued > 512) return;
    Pkt *p = malloc(sizeof(Pkt) + n); p->next = NULL; p->src_ip = src_ip; p->src_port = src_port; p->n = n; memcpy(p->data, d, n);
    if (s->tail) s->tail->next = p; else s->head = p;
    s->tail = p; s->queued++;
}

static DWORD WINAPI room_thread(LPVOID arg) {
    uint8_t *buf = malloc(1 << 20);
    for (;;) {
        uint32_t len; if (recv_all(g_room, (uint8_t *)&len, 4) || len == 0 || len > (1 << 20) || recv_all(g_room, buf, len)) break;
        uint8_t type = buf[0], *p = buf + 1; uint32_t n = len - 1;
        EnterCriticalSection(&g_lock);
        switch (type) {
        case 1: if (n >= 14) { memcpy(&g_ip, p, 4); memcpy(&g_mask, p + 4, 4); memcpy(g_mac, p + 8, 6);
                    klog("net: room welcome, my address %u.%u.%u.%u", g_ip >> 24, g_ip >> 16 & 255, g_ip >> 8 & 255, g_ip & 255); } break;
        case 2: { uint32_t k = n >= 4 ? *(uint32_t *)p : 0; if (4 + (uint64_t)k * NETINFO_SIZE > n) k = 0;
                  free(g_scan); g_scan = k ? malloc((size_t)k * NETINFO_SIZE) : NULL; if (k) memcpy(g_scan, p + 4, (size_t)k * NETINFO_SIZE);
                  g_scan_n = k; g_scan_done = 1; break; }
        case 3: if (n >= NETINFO_SIZE) { memcpy(g_netinfo, p, NETINFO_SIZE); ldn_signal(); } break;
        case 4: g_connect_res = n >= 4 ? (int)*(uint32_t *)p : -1; g_connect_done = 1; break;
        case 5: g_disconnect_reason = n >= 4 ? (uint16_t)*(uint32_t *)p : 1;
                if (g_ldn_state == LDN_STATION_CONNECTED) g_ldn_state = LDN_STATION;
                klog("net: disconnected from the network (reason %u)", g_disconnect_reason); ldn_signal(); break;
        case 8: if (n >= 13) { uint32_t sip, dip; uint16_t sp, dp; memcpy(&sip, p, 4); memcpy(&sp, p + 4, 2); memcpy(&dip, p + 6, 4); memcpy(&dp, p + 10, 2);
                    deliver(sip, sp, dp, p[12], p + 13, n - 13); } break;
        }
        WakeAllConditionVariable(&g_cv);
        LeaveCriticalSection(&g_lock);
    }
    klog("net: room connection lost");
    EnterCriticalSection(&g_lock);
    closesocket(g_room); g_room = INVALID_SOCKET;
    if (g_ldn_state == LDN_STATION_CONNECTED) { g_ldn_state = LDN_STATION; g_disconnect_reason = 1; ldn_signal(); }
    g_scan_done = g_connect_done = 1; g_connect_res = -1;
    WakeAllConditionVariable(&g_cv);
    LeaveCriticalSection(&g_lock);
    free(buf);
    return 0;
}

static void room_connect(void) {
    if (g_room != INVALID_SOCKET) return;
    const char *e = getenv("SSBU_ROOM"), *nk = getenv("SSBU_NICK");
    if (nk && *nk) { strncpy(g_nick, nk, 32); g_nick[32] = 0; }
    if (!e || !*e) { static int said; if (!said++) klog("net: no room (set SSBU_ROOM=host:port to play with friends)"); return; }
    char host[256]; strncpy(host, e, 255); host[255] = 0; const char *port = "41414";
    char *c = strrchr(host, ':'); if (c) { *c = 0; port = c + 1; }
    WSADATA wd; WSAStartup(MAKEWORD(2, 2), &wd);
    struct addrinfo hints = {0}, *ai = NULL; hints.ai_family = AF_INET; hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &hints, &ai) || !ai) { klog("net: room %s: address not found", e); return; }
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (connect(s, ai->ai_addr, (int)ai->ai_addrlen)) { klog("net: room %s: cannot connect (error %d)", e, WSAGetLastError()); closesocket(s); freeaddrinfo(ai); return; }
    freeaddrinfo(ai);
    int one = 1; setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
    g_room = s;
    uint8_t hello[4 + 33 + 4]; uint32_t v = ROOM_VERSION, gv = GAMEVER; memcpy(hello, &v, 4); memcpy(hello + 4, g_nick, 33); memcpy(hello + 37, &gv, 4);
    room_send(1, hello, sizeof hello, NULL, 0);
    /* wait for the address before going on (the game asks for it right after) */
    CreateThread(NULL, 0, room_thread, NULL, 0, NULL);
    EnterCriticalSection(&g_lock);
    for (int i = 0; i < 30 && (g_ip & 255) == 0xFE && g_room != INVALID_SOCKET; i++) SleepConditionVariableCS(&g_cv, &g_lock, 100);
    LeaveCriticalSection(&g_lock);
    klog("net: room %s joined as \"%s\"", e, g_nick);
}

/* ---------------------------------------------------------------- ldn:u (IUserLocalCommunicationService) */
/* NetworkInfo: 0x00 NetworkId (IntentId 0x10: u64 local communication id, u16 pad, u16 scene id, u32 pad; SessionId 0x10)
 *              0x20 CommonNetworkInfo: bssid[6], ssid {u8 len, char[33]}, u16 channel, u8 link level, u8 network type, u32 pad
 *              0x50 LdnNetworkInfo: security parameter[0x10], u16 security mode, u8 accept policy, u8 version, u8 pad[2],
 *                   u8 node count max, u8 node count, NodeInfo[8] (0x40 each), u16 pad, u16 advertise size, u8 advertise[0x180],
 *                   u8 pad[0x8C], u64 authentication id
 * NodeInfo: u32 ipv4, mac[6], s8 node id, u8 connected, char user name[33], u8 pad, s16 local communication version, u8 pad[0x10] */
#define NI_LDN 0x50
#define NI_NODES (NI_LDN + 0x18)
#define NI_ADV_SIZE (NI_LDN + 0x21A)
#define NI_ADV (NI_LDN + 0x21C)

static uint32_t ldn_state(Service *s, IpcReq *r) { ROUT(uint32_t, 0, (uint32_t)g_ldn_state); return 0; }
static int in_network(void) { return g_ldn_state == LDN_AP_CREATED || g_ldn_state == LDN_STATION_CONNECTED; }
static uint32_t ldn_netinfo(Service *s, IpcReq *r) {
    if (!in_network()) return LDN_BAD_STATE;
    IpcBuf *o = out_buf(r, 0); if (!o) return 0;
    EnterCriticalSection(&g_lock); memcpy(g_mem + o->addr, g_netinfo, o->size < NETINFO_SIZE ? o->size : NETINFO_SIZE); LeaveCriticalSection(&g_lock);
    return 0;
}
static uint32_t ldn_ipv4(Service *s, IpcReq *r) {
    ROUT(uint32_t, 0, g_ip); ROUT(uint32_t, 4, g_mask); return 0;
}
static uint32_t ldn_reason(Service *s, IpcReq *r) { ROUT(uint16_t, 0, g_disconnect_reason); return 0; }
static uint32_t ldn_secparam(Service *s, IpcReq *r) {
    if (!in_network()) return LDN_BAD_STATE;
    EnterCriticalSection(&g_lock); memcpy(r->out, g_netinfo + NI_LDN, 0x10); memcpy(r->out + 0x10, g_netinfo + 0x10, 0x10); LeaveCriticalSection(&g_lock);
    r->out_size = 0x20; return 0;
}
static uint32_t ldn_netconfig(Service *s, IpcReq *r) {   /* IntentId, u16 channel, u8 node count max, u8 pad, u16 version, pad[0xA] */
    if (!in_network()) return LDN_BAD_STATE;
    memset(r->out, 0, 0x20);
    EnterCriticalSection(&g_lock);
    memcpy(r->out, g_netinfo, 0x10); memcpy(r->out + 0x10, g_netinfo + 0x20 + 6 + 34, 2);
    r->out[0x12] = g_netinfo[NI_LDN + 0x16]; memcpy(r->out + 0x14, g_netinfo + NI_NODES + 0x3E, 2);
    LeaveCriticalSection(&g_lock);
    r->out_size = 0x20; return 0;
}
static uint32_t ldn_attach_event(Service *s, IpcReq *r) {
    if (!g_ldn_event) g_ldn_event = event_create("ldn state change", 0);
    out_copy(r, g_ldn_event); return 0;
}
/* GetNetworkInfoLatestUpdate: NetworkInfo + per-node change (u8 0 none, 1 connected, 2 disconnected, then 7 pad bytes) */
static uint32_t ldn_netinfo_update(Service *s, IpcReq *r) {
    if (!in_network()) return LDN_BAD_STATE;
    IpcBuf *o = out_buf(r, 0), *u = out_buf(r, 1);
    EnterCriticalSection(&g_lock);
    if (o) memcpy(g_mem + o->addr, g_netinfo, o->size < NETINFO_SIZE ? o->size : NETINFO_SIZE);
    if (u) {
        uint32_t cnt = (uint32_t)(u->size / 8); if (cnt > 8) cnt = 8;
        memset(g_mem + u->addr, 0, u->size);
        for (uint32_t i = 0; i < cnt; i++) {
            uint8_t now = g_netinfo[NI_NODES + i * 0x40 + 11], was = g_netinfo_seen[NI_NODES + i * 0x40 + 11];
            uint32_t ip_now, ip_was; memcpy(&ip_now, g_netinfo + NI_NODES + i * 0x40, 4); memcpy(&ip_was, g_netinfo_seen + NI_NODES + i * 0x40, 4);
            g_mem[u->addr + i * 8] = (now && (!was || ip_now != ip_was)) ? 1 : (!now && was) ? 2 : 0;
        }
    }
    memcpy(g_netinfo_seen, g_netinfo, NETINFO_SIZE);
    LeaveCriticalSection(&g_lock);
    return 0;
}

/* Scan(u16 channel, pad, ScanFilter 0x60) -> u32 count; out buffer: NetworkInfo[]. ScanFilter: NetworkId 0x20, u32 network type,
 * bssid[6], ssid 0x22, pad[0x10], u32 flags (1 = local communication id, 2 = session id, 4 = network type, 8 = bssid, 0x10 = ssid,
 * 0x20 = scene id, 0x40 = intent id) */
static uint32_t ldn_scan(Service *s, IpcReq *r) {
    IpcBuf *o = out_buf(r, 0);
    uint32_t cap = o ? (uint32_t)(o->size / NETINFO_SIZE) : 0, n = 0;
    const uint8_t *f = r->in_size >= 8 + 0x60 ? r->in + 8 : NULL;
    uint64_t lcid = 0; uint32_t flags = 0;
    if (f) { memcpy(&flags, f + 0x5C, 4); if (flags & 1) memcpy(&lcid, f, 8); }
    if (g_room != INVALID_SOCKET) {
        EnterCriticalSection(&g_lock);
        g_scan_done = 0; room_send(2, &lcid, 8, NULL, 0);
        for (int i = 0; i < 20 && !g_scan_done; i++) SleepConditionVariableCS(&g_cv, &g_lock, 50);
        for (uint32_t i = 0; i < g_scan_n && n < cap; i++) {
            const uint8_t *ni = g_scan + (size_t)i * NETINFO_SIZE;
            if ((flags & 0x20) && memcmp(ni + 10, f + 10, 2)) continue;   /* scene id */
            memcpy(g_mem + o->addr + (size_t)n * NETINFO_SIZE, ni, NETINFO_SIZE); n++;
        }
        LeaveCriticalSection(&g_lock);
    }
    static int logged; if (logged++ < 6 || n) klog("ldn: Scan(lcid %016llx, flags %#x) -> %u network(s)", (unsigned long long)lcid, flags, n);
    ROUT(uint32_t, 0, n); return 0;
}
static uint32_t ldn_open_ap(Service *s, IpcReq *r)  { g_ldn_state = LDN_AP; ldn_signal(); return 0; }
static uint32_t ldn_close_ap(Service *s, IpcReq *r) { if (g_ldn_state == LDN_AP_CREATED) room_send(5, NULL, 0, NULL, 0); g_ldn_state = LDN_INIT; ldn_signal(); return 0; }
static uint32_t ldn_open_st(Service *s, IpcReq *r)  { g_ldn_state = LDN_STATION; ldn_signal(); return 0; }
static uint32_t ldn_close_st(Service *s, IpcReq *r) { if (g_ldn_state == LDN_STATION_CONNECTED) room_send(7, NULL, 0, NULL, 0); g_ldn_state = LDN_INIT; ldn_signal(); return 0; }

static void fill_node(uint8_t *node, int id, const char *name, uint16_t ver) {
    memset(node, 0, 0x40);
    memcpy(node, &g_ip, 4); memcpy(node + 4, g_mac, 6); node[10] = (uint8_t)id; node[11] = 1;
    strncpy((char *)node + 12, name, 32); memcpy(node + 0x2E, &ver, 2);
}
/* CreateNetwork(SecurityConfig 0x44, UserConfig 0x30, pad 4, NetworkConfig 0x20) */
static uint32_t ldn_create(Service *s, IpcReq *r) {
    if (g_ldn_state != LDN_AP) return LDN_BAD_STATE;
    const uint8_t *sec = r->in, *user = r->in + 0x44, *cfg = r->in + 0x78;
    EnterCriticalSection(&g_lock);
    uint8_t *ni = g_netinfo; memset(ni, 0, NETINFO_SIZE);
    memcpy(ni, cfg, 0x10);                                               /* intent id */
    for (int i = 0; i < 16; i++) ni[0x10 + i] = (uint8_t)rand();        /* session id */
    memcpy(ni + 0x20, g_mac, 6);
    ni[0x26] = 32; for (int i = 0; i < 32; i++) ni[0x27 + i] = "0123456789abcdef"[rand() & 15];
    uint16_t ch; memcpy(&ch, cfg + 0x10, 2); if (!ch) ch = 6; memcpy(ni + 0x48, &ch, 2);
    ni[0x4A] = 3; ni[0x4B] = 2;                                          /* link level, network type ldn */
    for (int i = 0; i < 16; i++) ni[NI_LDN + i] = (uint8_t)rand();      /* security parameter */
    memcpy(ni + NI_LDN + 0x10, sec, 2);                                  /* security mode */
    ni[NI_LDN + 0x13] = 3;
    ni[NI_LDN + 0x16] = cfg[0x12] ? cfg[0x12] : 8; ni[NI_LDN + 0x17] = 1;
    uint16_t ver; memcpy(&ver, cfg + 0x14, 2);
    fill_node(ni + NI_NODES, 0, (const char *)user, ver);
    memcpy(ni + NI_ADV_SIZE, &g_adv_size, 2); memcpy(ni + NI_ADV, g_adv, g_adv_size);
    memset(g_netinfo_seen, 0, NETINFO_SIZE);
    g_ldn_state = LDN_AP_CREATED;
    room_send(3, ni, NETINFO_SIZE, NULL, 0);
    LeaveCriticalSection(&g_lock);
    uint64_t lcid; memcpy(&lcid, cfg, 8);
    klog("ldn: CreateNetwork(lcid %016llx, scene %u, max %u players, version %u) as \"%s\"%s", (unsigned long long)lcid,
         *(uint16_t *)(cfg + 10), cfg[0x12], ver, (const char *)user, g_room == INVALID_SOCKET ? " (no room: nobody can join)" : "");
    ldn_signal();
    return 0;
}
static uint32_t ldn_destroy(Service *s, IpcReq *r) {
    if (g_ldn_state == LDN_AP_CREATED) { room_send(5, NULL, 0, NULL, 0); g_ldn_state = LDN_AP; ldn_signal(); klog("ldn: DestroyNetwork"); }
    return 0;
}
static uint32_t ldn_set_adv(Service *s, IpcReq *r) {
    IpcBuf *b = in_buf(r, 0); if (!b) return 0;
    EnterCriticalSection(&g_lock);
    g_adv_size = (uint16_t)(b->size < sizeof g_adv ? b->size : sizeof g_adv); memcpy(g_adv, g_mem + b->addr, g_adv_size);
    if (g_ldn_state == LDN_AP_CREATED) {
        memcpy(g_netinfo + NI_ADV_SIZE, &g_adv_size, 2); memset(g_netinfo + NI_ADV, 0, sizeof g_adv); memcpy(g_netinfo + NI_ADV, g_adv, g_adv_size);
        room_send(4, g_netinfo, NETINFO_SIZE, NULL, 0);
    }
    LeaveCriticalSection(&g_lock);
    return 0;
}
static uint32_t ldn_accept_policy(Service *s, IpcReq *r) {
    EnterCriticalSection(&g_lock);
    g_netinfo[NI_LDN + 0x12] = RIN(uint8_t, 0);
    if (g_ldn_state == LDN_AP_CREATED) room_send(4, g_netinfo, NETINFO_SIZE, NULL, 0);
    LeaveCriticalSection(&g_lock);
    return 0;
}
static uint32_t ldn_reject(Service *s, IpcReq *r) { uint32_t ip = RIN(uint32_t, 0); room_send(9, &ip, 4, NULL, 0); return 0; }
/* Connect(SecurityConfig 0x44, UserConfig 0x30, u32 local communication version, u32 option; in buffer NetworkInfo) */
static uint32_t ldn_connect(Service *s, IpcReq *r) {
    if (g_ldn_state != LDN_STATION) return LDN_BAD_STATE;
    IpcBuf *b = in_buf(r, 0); if (!b || b->size < NETINFO_SIZE) return LDN_CONNECT_FAIL;
    const uint8_t *ni = g_mem + b->addr;
    uint8_t msg[4 + 33 + 2] = {0}; memcpy(msg, ni + NI_NODES, 4); strncpy((char *)msg + 4, (const char *)r->in + 0x44, 32);
    uint16_t ver = (uint16_t)RIN(uint32_t, 0x74); memcpy(msg + 37, &ver, 2);
    uint32_t host; memcpy(&host, msg, 4);
    EnterCriticalSection(&g_lock);
    g_connect_done = 0; g_connect_res = -1;
    if (room_send(6, msg, sizeof msg, NULL, 0) == 0)
        for (int i = 0; i < 60 && !g_connect_done; i++) SleepConditionVariableCS(&g_cv, &g_lock, 50);
    int res = g_connect_done ? g_connect_res : -1;
    if (res == 0) { g_ldn_state = LDN_STATION_CONNECTED; memset(g_netinfo_seen, 0, NETINFO_SIZE); }
    LeaveCriticalSection(&g_lock);
    klog("ldn: Connect to %u.%u.%u.%u -> %s", host >> 24, host >> 16 & 255, host >> 8 & 255, host & 255, res == 0 ? "connected" : "failed");
    if (res) return LDN_CONNECT_FAIL;
    ldn_signal();
    return 0;
}
static uint32_t ldn_disconnect(Service *s, IpcReq *r) {
    if (g_ldn_state == LDN_STATION_CONNECTED) { room_send(7, NULL, 0, NULL, 0); g_ldn_state = LDN_STATION; ldn_signal(); klog("ldn: Disconnect"); }
    return 0;
}
static uint32_t ldn_initialize(Service *s, IpcReq *r) {
    net_lock_init(); room_connect();
    g_ldn_state = LDN_INIT; klog("ldn: Initialize (cmd %u)", r->cmd);
    return 0;
}
static uint32_t ldn_finalize(Service *s, IpcReq *r) { ldn_close_ap(s, r); ldn_close_st(s, r); g_ldn_state = LDN_NONE; return 0; }

DEF(ldn_user, "ldn:IUserLocalCommunicationService",
    {0, ldn_state}, {1, ldn_netinfo}, {2, ldn_ipv4}, {3, ldn_reason}, {4, ldn_secparam}, {5, ldn_netconfig},
    {100, ldn_attach_event}, {101, ldn_netinfo_update}, {102, ldn_scan}, {103, ldn_scan}, {104, ok},
    {200, ldn_open_ap}, {201, ldn_close_ap}, {202, ldn_create}, {204, ldn_destroy}, {205, ldn_reject}, {206, ldn_set_adv},
    {207, ldn_accept_policy}, {208, ok}, {209, ok},
    {300, ldn_open_st}, {301, ldn_close_st}, {302, ldn_connect}, {304, ldn_disconnect},
    {400, ldn_initialize}, {401, ldn_finalize}, {402, ldn_initialize});
static uint32_t ldn_create_service(Service *s, IpcReq *r) { out_obj(r, service_new(ldn_user.name, &ldn_user)); return 0; }
DEF(ldn_def, "ldn:u", {0, ldn_create_service});

/* ---------------------------------------------------------------- bsd:u (virtual sockets on the room network) */
/* errno values are Linux ones (EAGAIN 11, EBADF 9, EINVAL 22, EMFILE 24, EOPNOTSUPP 95): the game treats 35 (FreeBSD EAGAIN)
 * as fatal. O_NONBLOCK 0x800 (Linux), MSG_DONTWAIT 0x80 (FreeBSD); POLLIN 1, POLLPRI 2, POLLOUT 4.
 * sockaddr_in: u8 len, u8 family (2), u16 port BE, u32 addr BE. */
#define E_AGAIN 11
#define E_BADF 9
#define E_INVAL 22
#define E_MFILE 24
#define E_OPNOTSUPP 95
#define O_NONBLOCK_ 0x800
#define FD_BASE 3
static uint32_t bsd_ret(IpcReq *r, int32_t ret, uint32_t err) { ROUT(int32_t, 0, ret); ROUT(uint32_t, 4, err); return 0; }
static Sock *fd_sock(int fd) { int i = fd - FD_BASE; return i >= 0 && i < NSOCK && g_sock[i].used ? &g_sock[i] : NULL; }
static uint32_t be32(uint32_t v) { return ntohl(v); }
static int g_bsd_log = 40;
#define BLOG(...) do { if (g_bsd_log > 0) { g_bsd_log--; klog(__VA_ARGS__); } } while (0)

static void autobind(Sock *k);
static uint32_t bsd_register(Service *s, IpcReq *r) { net_lock_init(); ROUT(int32_t, 0, 0); return 0; }
static uint32_t bsd_socket(Service *s, IpcReq *r) {
    int dom = RIN(int32_t, 0), type = RIN(int32_t, 4), proto = RIN(int32_t, 8);
    EnterCriticalSection(&g_lock);
    int i = 0; while (i < NSOCK && g_sock[i].used) i++;
    if (i < NSOCK) { memset(&g_sock[i], 0, sizeof(Sock)); g_sock[i].used = 1; g_sock[i].type = (type & 0xF) == 2 ? 2 : 1; }
    LeaveCriticalSection(&g_lock);
    BLOG("bsd: Socket(domain %d, type %#x, proto %d) -> %d", dom, type, proto, i < NSOCK ? i + FD_BASE : -1);
    return i < NSOCK ? bsd_ret(r, i + FD_BASE, 0) : bsd_ret(r, -1, E_MFILE);
}
static int read_addr(IpcBuf *b, uint32_t *ip, uint16_t *port) {
    if (!b || b->size < 8) return -1;
    const uint8_t *a = g_mem + b->addr; uint16_t p; uint32_t v; memcpy(&p, a + 2, 2); memcpy(&v, a + 4, 4);
    *port = ntohs(p); *ip = be32(v); return 0;
}
static uint32_t write_addr(IpcBuf *b, uint32_t ip, uint16_t port) {
    if (!b || b->size < 16) return 0;
    uint8_t *a = g_mem + b->addr; memset(a, 0, 16); a[0] = 16; a[1] = 2;
    uint16_t p = htons(port); uint32_t v = htonl(ip); memcpy(a + 2, &p, 2); memcpy(a + 4, &v, 4); return 16;
}
static uint32_t bsd_bind(Service *s, IpcReq *r) {
    Sock *k = fd_sock(RIN(int32_t, 0)); if (!k) return bsd_ret(r, -1, E_BADF);
    uint32_t ip = 0; uint16_t port = 0; read_addr(in_buf(r, 0), &ip, &port);
    EnterCriticalSection(&g_lock);
    k->port = port; autobind(k); port = k->port;
    LeaveCriticalSection(&g_lock);
    BLOG("bsd: Bind(%d, %u.%u.%u.%u:%u)", RIN(int32_t, 0), ip >> 24, ip >> 16 & 255, ip >> 8 & 255, ip & 255, port);
    return bsd_ret(r, 0, 0);
}
static int port_taken(uint16_t port, const Sock *k) {
    for (int i = 0; i < NSOCK; i++) if (&g_sock[i] != k && g_sock[i].used && g_sock[i].port == port && g_sock[i].type == k->type) return 1;
    return 0;
}
static void autobind(Sock *k) {   /* g_lock held */
    while (!k->port) { uint16_t p = g_next_port++; if (g_next_port < 49152) g_next_port = 49152; if (!port_taken(p, k)) k->port = p; }
}
static uint32_t bsd_connect(Service *s, IpcReq *r) {
    Sock *k = fd_sock(RIN(int32_t, 0)); if (!k) return bsd_ret(r, -1, E_BADF);
    read_addr(in_buf(r, 0), &k->peer_ip, &k->peer_port);
    EnterCriticalSection(&g_lock); autobind(k); LeaveCriticalSection(&g_lock);
    BLOG("bsd: Connect(%d, type %d, %u.%u.%u.%u:%u)", RIN(int32_t, 0), k->type, k->peer_ip >> 24, k->peer_ip >> 16 & 255, k->peer_ip >> 8 & 255, k->peer_ip & 255, k->peer_port);
    return bsd_ret(r, 0, 0);
}
static int is_broadcast(uint32_t ip) { return ip == 0xFFFFFFFF || (ip & ~g_mask) == ~g_mask; }
static int32_t do_send(Sock *k, uint32_t ip, uint16_t port, const uint8_t *d, uint32_t n) {
    EnterCriticalSection(&g_lock);
    autobind(k);
    uint8_t proto = k->type == 2 ? 17 : 6;
    if (ip == g_ip || (ip >> 24) == 127) deliver(g_ip, k->port, port, proto, d, n), WakeAllConditionVariable(&g_cv);
    LeaveCriticalSection(&g_lock);
    if (ip != g_ip && (ip >> 24) != 127) {
        uint8_t h[13]; uint16_t sp = k->port; memcpy(h, &g_ip, 4); memcpy(h + 4, &sp, 2); memcpy(h + 6, &ip, 4); memcpy(h + 10, &port, 2); h[12] = proto;
        room_send(8, h, 13, d, n);
    }
    return (int32_t)n;
}
static uint32_t bsd_sendto(Service *s, IpcReq *r) {
    int fd = RIN(int32_t, 0); Sock *k = fd_sock(fd); if (!k) return bsd_ret(r, -1, E_BADF);
    IpcBuf *d = in_buf(r, 0); uint32_t ip = k->peer_ip; uint16_t port = k->peer_port;
    if (r->cmd == 11) read_addr(in_buf(r, 1), &ip, &port);
    static int logged; if (logged++ < 10) BLOG("bsd: SendTo(%d, %llu bytes -> %u.%u.%u.%u:%u)%s", fd, (unsigned long long)(d ? d->size : 0),
                                               ip >> 24, ip >> 16 & 255, ip >> 8 & 255, ip & 255, port, is_broadcast(ip) ? " broadcast" : "");
    if (!d) return bsd_ret(r, 0, 0);
    return bsd_ret(r, do_send(k, ip, port, g_mem + d->addr, (uint32_t)d->size), 0);
}
static int wait_ms(int ms) {   /* g_lock held; returns 0 on timeout */
    return SleepConditionVariableCS(&g_cv, &g_lock, ms < 0 ? INFINITE : (DWORD)ms) ? 1 : 0;
}
static uint32_t bsd_recvfrom(Service *s, IpcReq *r) {
    int fd = RIN(int32_t, 0); uint32_t flags = r->cmd != 25 && r->in_size >= 8 ? RIN(uint32_t, 4) : 0; Sock *k = fd_sock(fd); if (!k) return bsd_ret(r, -1, E_BADF);
    IpcBuf *d = out_buf(r, 0), *a = r->cmd == 9 ? out_buf(r, 1) : NULL;
    EnterCriticalSection(&g_lock);
    while (!k->head && !k->nonblock && !(flags & 0x80)) wait_ms(1000);
    Pkt *p = k->head;
    if (p) { k->head = p->next; if (!k->head) k->tail = NULL; k->queued--; }
    LeaveCriticalSection(&g_lock);
    if (!p) return bsd_ret(r, -1, E_AGAIN);
    uint32_t n = d && p->n > d->size ? (uint32_t)d->size : p->n;
    if (d) memcpy(g_mem + d->addr, p->data, n);
    uint32_t al = write_addr(a, p->src_ip, p->src_port);
    static int logged; if (logged++ < 10) BLOG("bsd: RecvFrom(%d) <- %u bytes from %u.%u.%u.%u:%u", fd, p->n, p->src_ip >> 24, p->src_ip >> 16 & 255, p->src_ip >> 8 & 255, p->src_ip & 255, p->src_port);
    free(p);
    bsd_ret(r, (int32_t)n, 0); ROUT(uint32_t, 8, al); return 0;
}
/* Poll(u32 nfds, s32 timeout ms; in buffer pollfd[], out buffer pollfd[]) - pollfd: s32 fd, s16 events, s16 revents */
static uint32_t bsd_poll(Service *s, IpcReq *r) {
    uint32_t nfds = RIN(uint32_t, 0); int32_t timeout = RIN(int32_t, 4);
    IpcBuf *in = in_buf(r, 0), *out = out_buf(r, 0);
    if (!in || nfds > 64 || in->size < nfds * 8) return bsd_ret(r, -1, E_INVAL);
    uint8_t pf[64 * 8]; memcpy(pf, g_mem + in->addr, nfds * 8);
    ULONGLONG until = GetTickCount64() + (timeout < 0 ? 0x7FFFFFFF : (ULONGLONG)timeout);
    int ready;
    EnterCriticalSection(&g_lock);
    for (;;) {
        ready = 0;
        for (uint32_t i = 0; i < nfds; i++) {
            int32_t fd; int16_t ev, rev = 0; memcpy(&fd, pf + i * 8, 4); memcpy(&ev, pf + i * 8 + 4, 2);
            Sock *k = fd_sock(fd);
            if (!k) rev = 0x20;                              /* POLLNVAL */
            else { if ((ev & 1) && k->head) rev |= 1; if (ev & 4) rev |= 4; }
            memcpy(pf + i * 8 + 6, &rev, 2); if (rev) ready++;
        }
        ULONGLONG now = GetTickCount64();
        if (ready || timeout == 0 || now >= until) break;
        wait_ms((int)(until - now > 1000 ? 1000 : until - now));
    }
    LeaveCriticalSection(&g_lock);
    if (out) memcpy(g_mem + out->addr, pf, out->size < nfds * 8 ? out->size : nfds * 8);
    return bsd_ret(r, ready, 0);
}
static uint32_t bsd_getsockname(Service *s, IpcReq *r) {
    Sock *k = fd_sock(RIN(int32_t, 0)); if (!k) return bsd_ret(r, -1, E_BADF);
    EnterCriticalSection(&g_lock); autobind(k); LeaveCriticalSection(&g_lock);
    uint32_t al = write_addr(out_buf(r, 0), g_ip, k->port);
    bsd_ret(r, 0, 0); ROUT(uint32_t, 8, al); return 0;
}
static uint32_t bsd_getpeername(Service *s, IpcReq *r) {
    Sock *k = fd_sock(RIN(int32_t, 0)); if (!k) return bsd_ret(r, -1, E_BADF);
    uint32_t al = write_addr(out_buf(r, 0), k->peer_ip, k->peer_port);
    bsd_ret(r, 0, 0); ROUT(uint32_t, 8, al); return 0;
}
static uint32_t bsd_getsockopt(Service *s, IpcReq *r) {
    IpcBuf *o = out_buf(r, 0); if (o) memset(g_mem + o->addr, 0, o->size);
    bsd_ret(r, 0, 0); ROUT(uint32_t, 8, o ? (uint32_t)(o->size < 4 ? o->size : 4) : 0); return 0;
}
static uint32_t bsd_setsockopt(Service *s, IpcReq *r) {
    BLOG("bsd: SetSockOpt(%d, level %#x, option %#x)", RIN(int32_t, 0), RIN(int32_t, 4), RIN(int32_t, 8));
    return bsd_ret(r, 0, 0);
}
static uint32_t bsd_fcntl(Service *s, IpcReq *r) {
    Sock *k = fd_sock(RIN(int32_t, 0)); if (!k) return bsd_ret(r, -1, E_BADF);
    int cmd = RIN(int32_t, 4), arg = RIN(int32_t, 8);
    if (cmd == 3) return bsd_ret(r, k->nonblock ? O_NONBLOCK_ : 0, 0);
    if (cmd == 4) { k->nonblock = (arg & O_NONBLOCK_) != 0; BLOG("bsd: Fcntl(%d, F_SETFL, %#x)", RIN(int32_t, 0), arg); return bsd_ret(r, 0, 0); }
    return bsd_ret(r, 0, 0);
}
static uint32_t bsd_close(Service *s, IpcReq *r) {
    int fd = RIN(int32_t, 0); Sock *k = fd_sock(fd); if (!k) return bsd_ret(r, -1, E_BADF);
    EnterCriticalSection(&g_lock);
    for (Pkt *p = k->head, *q; p; p = q) { q = p->next; free(p); }
    memset(k, 0, sizeof *k);
    LeaveCriticalSection(&g_lock);
    BLOG("bsd: Close(%d)", fd);
    return bsd_ret(r, 0, 0);
}
static uint32_t bsd_unhandled(Service *s, IpcReq *r) {
    static int logged; if (logged++ < 20) klog("bsd: command %u not emulated (in %u bytes)", r->cmd, r->in_size);
    return bsd_ret(r, -1, E_OPNOTSUPP);
}
static uint32_t bsd_zero(Service *s, IpcReq *r) { return bsd_ret(r, 0, 0); }
DEF(bsd_def, "bsd:u",
    {0, bsd_register}, {1, ok}, {2, bsd_socket}, {3, bsd_socket}, {4, bsd_unhandled}, {5, bsd_unhandled}, {6, bsd_poll},
    {7, bsd_unhandled}, {8, bsd_recvfrom}, {9, bsd_recvfrom}, {10, bsd_sendto}, {11, bsd_sendto}, {12, bsd_unhandled},
    {13, bsd_bind}, {14, bsd_connect}, {15, bsd_getpeername}, {16, bsd_getsockname}, {17, bsd_getsockopt}, {18, bsd_zero},
    {19, bsd_unhandled}, {20, bsd_fcntl}, {21, bsd_setsockopt}, {22, bsd_zero}, {23, bsd_zero}, {24, bsd_sendto}, {25, bsd_recvfrom},
    {26, bsd_close}, {27, bsd_unhandled}, {28, bsd_unhandled}, {29, bsd_unhandled}, {30, bsd_unhandled}, {31, bsd_unhandled});

void net_register(void) {
    InitializeCriticalSection(&g_send_lock); net_lock_init();
    srand((unsigned)GetTickCount());
    service_register(&ldn_def);
    service_register(&bsd_def);
}
