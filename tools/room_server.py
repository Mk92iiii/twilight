"""room_server - the meeting point for "Jeu local" over the Internet (no Nintendo server involved).

Usage: py -3 room_server.py [port] [--public NAME] [--version 1.0.0|13.0.5] [--lobby URL] [--no-upnp]
                                            (default port 41414, TCP)
Each player starts the game with SSBU_ROOM=<address of this server>:<port> (and SSBU_NICK=<name>). The server gives
every player a virtual address 169.254.11.N, keeps the list of open salons (local wireless networks) and relays the
game's packets between players. A player only sees the salons of players on the same game version.
The player who runs the server opens that TCP port on their router (or uses a VPN such as Tailscale/ZeroTier/Radmin
VPN, in which case nothing needs opening). With --public NAME the room is announced every 30 s in the public list of
rooms (tools/lobby, read by the launcher) and the port is opened on the router with UPnP when the router allows it.
Protocol: see runtime/net.c."""
import argparse, asyncio, json, re, socket, struct, sys, urllib.parse, urllib.request

NETINFO = 0x480
NI_LDN = 0x50
NI_NODES = NI_LDN + 0x18
NODE = 0x40
ACCEPT_POLICY = NI_LDN + 0x12
NODE_MAX = NI_LDN + 0x16
NODE_COUNT = NI_LDN + 0x17
REASON_DISCONNECTED_BY_USER, REASON_DESTROYED_BY_USER, REASON_DESTROYED_BY_SYSTEM, REASON_REJECTED = 1, 3, 4, 5


def ip_str(ip):
    return ".".join(str(ip >> s & 255) for s in (24, 16, 8, 0))


class Client:
    def __init__(self, writer):
        self.w, self.ip, self.nick, self.net = writer, 0, "?", None   # net: the Network this client is in
        self.gv = None        # game build (0 = 1.0.0, 13 = 13.0.5); None for an older client that does not say it
        self.hello = False    # False for a bare TCP check (the lobby testing that the port is open)

    def send(self, t, payload=b""):
        try:
            self.w.write(struct.pack("<IB", 1 + len(payload), t) + payload)
        except Exception:
            pass


class Network:
    def __init__(self, host, info):
        self.host, self.info, self.members = host, bytearray(info), [host]   # members[0] = host; slot = node id
        self.slots = {0: host}

    def lcid(self):
        return struct.unpack_from("<Q", self.info, 0)[0]

    def broadcast_info(self):
        for c in self.members:
            c.send(3, bytes(self.info))


clients, networks = {}, {}   # ip -> Client, host Client -> Network


def same_game(a, b):
    """True when two players can see each other's salons (same game build, or a client too old to tell)."""
    return a.gv is None or b.gv is None or a.gv == b.gv


def free_ip():
    for n in range(1, 255):
        if (0xA9FE0B00 | n) not in clients:
            return 0xA9FE0B00 | n
    return 0


def leave(c, reason_for_others):
    net = c.net
    if not net:
        return
    c.net = None
    if net.host is c:                                  # host leaves: the salon closes for everyone
        for m in net.members[1:]:
            m.net = None
            m.send(5, struct.pack("<I", reason_for_others))
        networks.pop(c, None)
        print(f"salon de {c.nick} ferme")
        return
    net.members.remove(c)
    for slot, m in list(net.slots.items()):
        if m is c:
            del net.slots[slot]
            net.info[NI_NODES + slot * NODE:NI_NODES + (slot + 1) * NODE] = bytes(NODE)
    net.info[NODE_COUNT] = len(net.members)
    net.broadcast_info()
    print(f"{c.nick} quitte le salon de {net.host.nick} ({len(net.members)} joueurs)")


def handle(c, t, p):
    if t == 1:                                          # HELLO
        c.nick = p[4:37].split(b"\0")[0].decode("utf-8", "replace") or "?"
        c.gv = struct.unpack_from("<I", p, 37)[0] if len(p) >= 41 else None
        c.hello = True
        c.ip = free_ip()
        clients[c.ip] = c
        c.send(1, struct.pack("<II", c.ip, 0xFFFFFF00) + bytes([2, 0, 0, 0, 11, c.ip & 255]))
        print(f"{c.nick} arrive ({ip_str(c.ip)})")
    elif t == 2:                                        # SCAN
        want = struct.unpack_from("<Q", p, 0)[0] if len(p) >= 8 else 0
        found = [n.info for n in networks.values() if (not want or n.lcid() == want) and same_game(n.host, c)]
        c.send(2, struct.pack("<I", len(found)) + b"".join(bytes(i) for i in found))
    elif t == 3 and len(p) >= NETINFO:                  # CREATE
        leave(c, REASON_DESTROYED_BY_USER)
        net = Network(c, p[:NETINFO])
        net.info[NODE_COUNT] = 1
        networks[c] = net
        c.net = net
        net.broadcast_info()
        print(f"{c.nick} cree un salon ({net.info[NODE_MAX]} joueurs max)")
    elif t == 4 and len(p) >= NETINFO and c in networks:   # UPDATE (advertise data, accept policy): nodes stay the server's
        net = networks[c]
        nodes = net.info[NI_NODES:NI_NODES + 8 * NODE]
        count = net.info[NODE_COUNT]
        net.info[:] = p[:NETINFO]
        net.info[NI_NODES:NI_NODES + 8 * NODE] = nodes
        net.info[NODE_COUNT] = count
        net.broadcast_info()
    elif t == 5:                                        # DESTROY
        if c.net and c.net.host is c:
            leave(c, REASON_DESTROYED_BY_USER)
    elif t == 6 and len(p) >= 39:                       # CONNECT
        host_ip = struct.unpack_from("<I", p, 0)[0]
        nick = p[4:37].split(b"\0")[0]
        ver = struct.unpack_from("<H", p, 37)[0]
        net = next((n for n in networks.values() if n.host.ip == host_ip), None)
        if (not net or not same_game(net.host, c) or net.info[ACCEPT_POLICY] == 1
                or len(net.members) >= max(1, net.info[NODE_MAX])):
            c.send(4, struct.pack("<I", 1))
            print(f"{c.nick} ne peut pas rejoindre {ip_str(host_ip)}")
            return
        leave(c, REASON_DESTROYED_BY_USER)
        slot = next(i for i in range(8) if i not in net.slots)
        node = bytearray(NODE)
        struct.pack_into("<I", node, 0, c.ip)
        node[4:10] = bytes([2, 0, 0, 0, 11, c.ip & 255])
        node[10], node[11] = slot, 1
        node[12:12 + min(32, len(nick))] = nick[:32]
        struct.pack_into("<H", node, 0x2E, ver)
        net.info[NI_NODES + slot * NODE:NI_NODES + (slot + 1) * NODE] = node
        net.slots[slot] = c
        net.members.append(c)
        net.info[NODE_COUNT] = len(net.members)
        c.net = net
        net.broadcast_info()                            # NETINFO first: the joiner's GetNetworkInfo is right after Connect
        c.send(4, struct.pack("<I", 0))
        print(f"{c.nick} rejoint le salon de {net.host.nick} ({len(net.members)} joueurs)")
    elif t == 7:                                        # DISCONNECT
        if c.net and c.net.host is not c:
            leave(c, REASON_DISCONNECTED_BY_USER)
    elif t == 8 and len(p) >= 13:                       # DATA
        dst = struct.unpack_from("<I", p, 6)[0]
        if (dst & 255) == 255 or dst == 0xFFFFFFFF:
            if c.net:
                for m in c.net.members:
                    if m is not c:
                        m.send(8, p)
        else:
            m = clients.get(dst)
            if m:
                m.send(8, p)
    elif t == 9 and len(p) >= 4:                        # REJECT
        ip = struct.unpack_from("<I", p, 0)[0]
        m = clients.get(ip)
        if m and c.net and c.net.host is c and m.net is c.net:
            leave(m, 0)
            m.send(5, struct.pack("<I", REASON_REJECTED))


async def serve(reader, writer):
    writer.get_extra_info("socket").setsockopt(__import__("socket").IPPROTO_TCP, __import__("socket").TCP_NODELAY, 1)
    c = Client(writer)
    try:
        while True:
            hdr = await reader.readexactly(4)
            n = struct.unpack("<I", hdr)[0]
            if not 1 <= n <= 1 << 20:
                break
            body = await reader.readexactly(n)
            handle(c, body[0], body[1:])
            await writer.drain()
    except (asyncio.IncompleteReadError, ConnectionError):
        pass
    finally:
        leave(c, REASON_DESTROYED_BY_SYSTEM if c.net and c.net.host is c else REASON_DISCONNECTED_BY_USER)
        if clients.get(c.ip) is c:
            del clients[c.ip]
        if c.hello:
            print(f"{c.nick} part")
        writer.close()


# ---------------------------------------------------------------- UPnP: open the port on the router
def upnp(port, add=True):
    """Ask the router (Internet Gateway Device) to forward TCP <port> to this PC. Returns True when it accepted."""
    try:
        ssdp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        ssdp.settimeout(2)
        ssdp.sendto(("M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\nMX: 2\r\n"
                     "ST: urn:schemas-upnp-org:device:InternetGatewayDevice:1\r\n\r\n").encode(), ("239.255.255.250", 1900))
        loc = None
        while not loc:
            data = ssdp.recv(4096).decode("latin-1")
            m = re.search(r"(?im)^location:\s*(\S+)", data)
            loc = m and m.group(1)
        desc = urllib.request.urlopen(loc, timeout=3).read().decode("utf-8", "replace")
        for st in ("WANIPConnection", "WANPPPConnection"):
            m = re.search(r"<serviceType>(urn:schemas-upnp-org:service:" + st + r":\d)</serviceType>.*?<controlURL>([^<]+)</controlURL>",
                          desc, re.S)
            if m:
                break
        else:
            return False
        stype, ctrl = m.group(1), urllib.parse.urljoin(loc, m.group(2))
        host = urllib.parse.urlparse(loc).hostname
        probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        probe.connect((host, 1900))
        me = probe.getsockname()[0]
        probe.close()
        if add:
            action, args = "AddPortMapping", (f"<NewRemoteHost></NewRemoteHost><NewExternalPort>{port}</NewExternalPort>"
                f"<NewProtocol>TCP</NewProtocol><NewInternalPort>{port}</NewInternalPort><NewInternalClient>{me}</NewInternalClient>"
                f"<NewEnabled>1</NewEnabled><NewPortMappingDescription>Twilight room</NewPortMappingDescription>"
                f"<NewLeaseDuration>0</NewLeaseDuration>")
        else:
            action, args = "DeletePortMapping", (f"<NewRemoteHost></NewRemoteHost><NewExternalPort>{port}</NewExternalPort>"
                                                  f"<NewProtocol>TCP</NewProtocol>")
        body = (f'<?xml version="1.0"?><s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/" '
                f's:encodingStyle="http://schemas.xmlsoap.org/soap/encoding/"><s:Body><u:{action} xmlns:u="{stype}">{args}'
                f"</u:{action}></s:Body></s:Envelope>")
        req = urllib.request.Request(ctrl, body.encode(), {"Content-Type": 'text/xml; charset="utf-8"',
                                                           "SOAPAction": f'"{stype}#{action}"'})
        urllib.request.urlopen(req, timeout=3).read()
        return True
    except Exception:
        return False


# ---------------------------------------------------------------- public list of rooms
def tls_context():
    """Certificates checked by Windows itself (truststore), like a browser. Python's own check can pick an old,
    expired chain for Let's Encrypt certificates and then refuses the list ("certificate has expired")."""
    import ssl
    try:
        import truststore
        return truststore.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    except Exception:
        return ssl.create_default_context()


TLS = None
LOBBY_HOSTS = set()
_getaddrinfo = socket.getaddrinfo


def _ipv4_for_lobby(host, *a, **k):
    """The list records the address the announce comes from, and the game joins rooms over IPv4 only: talk to the
    list over IPv4 so the room is listed with the host's IPv4 address (the one a router port forward opens)."""
    r = _getaddrinfo(host, *a, **k)
    if host in LOBBY_HOSTS:
        r = [x for x in r if x[0] == socket.AF_INET] or r
    return r


socket.getaddrinfo = _ipv4_for_lobby


def lobby_post(lobby, path, body):
    global TLS
    TLS = TLS or tls_context()
    LOBBY_HOSTS.add(urllib.parse.urlparse(lobby).hostname)
    req = urllib.request.Request(lobby.rstrip("/") + path, json.dumps(body).encode(),
                                 {"Content-Type": "application/json", "User-Agent": "twilight-room"})
    return json.loads(urllib.request.urlopen(req, timeout=10, context=TLS).read() or b"{}")


async def announce(args):
    loop = asyncio.get_running_loop()
    said, why = None, ""
    first = True
    while True:
        body = {"name": args.public, "port": args.port, "version": args.version, "recheck": first,
                "players": sum(1 for c in clients.values() if c.hello), "salons": len(networks)}
        try:
            r = await loop.run_in_executor(None, lobby_post, args.lobby, "/announce", body)
            state = "ok" if r.get("reachable") else "closed"
        except Exception as e:
            state = "offline"
            why = str(getattr(e, "reason", e))[:120]
        if state != said:
            print({"ok": "room publique : joignable depuis Internet",
                   "closed": f"room publique : port {args.port} TCP fermé, les autres ne pourront pas entrer "
                             f"(ouvre-le sur ta box, ou utilisez un VPN)",
                   "offline": f"liste des rooms injoignable ({why}), nouvel essai toutes les 10 s"}[state])
            said = state
        first = state != "ok" and state != "closed"   # until the list answered, ask it to test the port again
        await asyncio.sleep(10 if state == "offline" else 30)


DEFAULT_LOBBY = "https://twilight-lobby.twillight-rooms.workers.dev"


async def main():
    try:
        sys.stdout.reconfigure(encoding="utf-8")   # the launcher shows work/room.log as UTF-8
    except Exception:
        pass
    ap = argparse.ArgumentParser()
    ap.add_argument("port", nargs="?", type=int, default=41414)
    ap.add_argument("--public", metavar="NAME", help="announce this room in the public list")
    ap.add_argument("--version", default="1.0.0", choices=["1.0.0", "13.0.5"], help="game version shown in the list")
    ap.add_argument("--lobby", default=DEFAULT_LOBBY, help="address of the public list of rooms")
    ap.add_argument("--no-upnp", action="store_true", help="do not ask the router to open the port")
    args = ap.parse_args()
    srv = await asyncio.start_server(serve, "0.0.0.0", args.port)
    print(f"room ouverte sur le port {args.port} (Ctrl+C pour fermer)")
    mapped = False
    if args.public:
        if not args.no_upnp:
            mapped = await asyncio.get_running_loop().run_in_executor(None, upnp, args.port)
            print("box : port ouvert automatiquement (UPnP)" if mapped else "box : ouverture automatique du port impossible (UPnP)")
        asyncio.get_running_loop().create_task(announce(args))
    try:
        async with srv:
            await srv.serve_forever()
    finally:
        if args.public:
            try:
                lobby_post(args.lobby, "/remove", {"port": args.port})
            except Exception:
                pass
        if mapped:
            upnp(args.port, add=False)


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        pass
