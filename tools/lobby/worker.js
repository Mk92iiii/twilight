// Twilight lobby - the public list of rooms (Cloudflare Worker + D1 database).
// A room server (tools/room_server.py --public NAME) announces itself every 30 s; the launcher reads the list.
// The room's address is the IP the announce comes from (the host never has to know its public IP). Every few
// minutes the Worker tries to open a TCP connection to the room, so the list can tell rooms that can really be
// joined from the Internet from rooms behind a closed port.
//   POST /announce {name, port, players, salons, version}   -> {ok, reachable}
//   POST /remove   {port}                                     -> {ok}
//   GET  /rooms                                               -> [{name, address, players, salons, version, reachable}]
import { connect } from "cloudflare:sockets";

const ALIVE_S = 75;      // a room that has not announced itself for this long is gone
const CHECK_S = 300;     // reachability is tested again after this long
const VERSIONS = ["1.0.0", "13.0.5"];

const json = (body, status = 200) =>
  new Response(JSON.stringify(body), { status, headers: { "content-type": "application/json", "access-control-allow-origin": "*" } });

async function reachable(ip, port) {
  try {
    const socket = connect({ hostname: ip, port });
    const timeout = new Promise((_, reject) => setTimeout(() => reject(new Error("timeout")), 3000));
    await Promise.race([socket.opened, timeout]);
    socket.close();
    return 1;
  } catch {
    return 0;
  }
}

function clean(s, max) {
  return String(s ?? "").replace(/[\u0000-\u001f\u007f]/g, "").trim().slice(0, max);
}

export default {
  async fetch(req, env) {
    const url = new URL(req.url);
    const now = Math.floor(Date.now() / 1000);
    const ip = req.headers.get("cf-connecting-ip") || "";

    if (req.method === "GET" && url.pathname === "/rooms") {
      const { results } = await env.DB.prepare(
        "SELECT name, ip, port, players, salons, version, reachable FROM rooms WHERE last_seen > ? ORDER BY players DESC, name"
      ).bind(now - ALIVE_S).all();
      return json(results.map((r) => ({
        name: r.name, address: r.ip.includes(":") ? `[${r.ip}]:${r.port}` : `${r.ip}:${r.port}`,
        players: r.players, salons: r.salons, version: r.version, reachable: !!r.reachable,
      })));
    }

    if (req.method === "POST" && (url.pathname === "/announce" || url.pathname === "/remove")) {
      let b;
      try { b = await req.json(); } catch { return json({ ok: false, error: "bad json" }, 400); }
      const port = Number(b.port) | 0;
      if (!ip || port < 1 || port > 65535) return json({ ok: false, error: "bad port" }, 400);
      const id = `${ip}|${port}`;
      if (url.pathname === "/remove") {
        await env.DB.prepare("DELETE FROM rooms WHERE id = ?").bind(id).run();
        return json({ ok: true });
      }
      const name = clean(b.name, 40) || "Room";
      const version = VERSIONS.includes(b.version) ? b.version : "1.0.0";
      const players = Math.max(0, Math.min(255, Number(b.players) | 0));
      const salons = Math.max(0, Math.min(255, Number(b.salons) | 0));
      const old = await env.DB.prepare("SELECT reachable, checked FROM rooms WHERE id = ?").bind(id).first();
      let ok = old ? old.reachable : 0, checked = old ? old.checked : 0;
      if (!old || now - checked > CHECK_S || b.recheck) { ok = await reachable(ip, port); checked = now; }
      await env.DB.prepare(
        "INSERT INTO rooms (id, ip, port, name, players, salons, version, reachable, checked, last_seen) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?) " +
        "ON CONFLICT(id) DO UPDATE SET name = excluded.name, players = excluded.players, salons = excluded.salons, " +
        "version = excluded.version, reachable = excluded.reachable, checked = excluded.checked, last_seen = excluded.last_seen"
      ).bind(id, ip, port, name, players, salons, version, ok, checked, now).run();
      // old rooms are dropped now and then (no cron needed)
      if (Math.random() < 0.05) await env.DB.prepare("DELETE FROM rooms WHERE last_seen < ?").bind(now - 3600).run();
      return json({ ok: true, reachable: !!ok });
    }

    return json({ ok: false, error: "not found" }, 404);
  },
};
