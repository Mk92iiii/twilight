"""room_server - the meeting point for "Jeu local" over the Internet (no Nintendo server involved).

Usage: py -3 room_server.py [port]          (default port 41414, TCP)
Each player starts the game with SSBU_ROOM=<address of this server>:<port> (and SSBU_NICK=<name>). The server gives
every player a virtual address 169.254.11.N, keeps the list of open salons (local wireless networks) and relays the
game's packets between players. The player who runs the server opens that TCP port on their router (or uses a VPN
such as Tailscale/ZeroTier/Radmin VPN, in which case nothing needs opening). Protocol: see runtime/net.c."""
import asyncio, struct, sys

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
        c.ip = free_ip()
        clients[c.ip] = c
        c.send(1, struct.pack("<II", c.ip, 0xFFFFFF00) + bytes([2, 0, 0, 0, 11, c.ip & 255]))
        print(f"{c.nick} arrive ({ip_str(c.ip)})")
    elif t == 2:                                        # SCAN
        want = struct.unpack_from("<Q", p, 0)[0] if len(p) >= 8 else 0
        found = [n.info for n in networks.values() if not want or n.lcid() == want]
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
        if not net or net.info[ACCEPT_POLICY] == 1 or len(net.members) >= max(1, net.info[NODE_MAX]):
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
        print(f"{c.nick} part")
        writer.close()


async def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 41414
    srv = await asyncio.start_server(serve, "0.0.0.0", port)
    print(f"room ouverte sur le port {port} (Ctrl+C pour fermer)")
    async with srv:
        await srv.serve_forever()


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        pass
