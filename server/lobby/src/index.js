// Online lobby server for the PC recomps (Mario Party 5 first; other games share it by "game").
// A Cloudflare Worker with one Durable Object that keeps, in memory only, who is online right now:
// friend code, name, game, build, whether a lobby is open, and the internet address the game
// reported for its match socket. Nothing is stored on disk; an entry vanishes 60 s after its game
// stops checking in. No game data passes through here: matches run directly between the PCs.
//
// API (JSON over HTTPS, all POST):
//   /v1/hello     {game, code, name, build, lobby, players, addr, local}
//                 -> {you: "ip", friends: [...], joins: [...]}
//                 Check-in (every ~15 s, every 2 s while a lobby is open or joining). "friends"
//                 lists the asked-for codes that are online in the same game; "joins" lists
//                 players asking to join this one's lobby (with their addresses, for hole punching).
//     plus      {ask: ["MP5-XXXX-XXXX", ...]}  the friend codes whose status this game wants
//   /v1/join      {game, code, to}   ask to join `to`'s lobby (both then punch through)
//   /v1/bye       {game, code}       leaving (the game is closing)
// Codes are the only "secret": only a game that knows your code sees your status and address.

const TTL_MS = 60_000;
const JOIN_TTL_MS = 30_000;
const MAX_ASK = 64;

function bad(message, status = 400) {
  return new Response(JSON.stringify({ error: message }), {
    status,
    headers: { "content-type": "application/json" },
  });
}

function ok(body) {
  return new Response(JSON.stringify(body), { headers: { "content-type": "application/json" } });
}

const CODE = /^MP5-[2-9A-HJ-NP-Z]{4}-[2-9A-HJ-NP-Z]{4}$/;
const GAME = /^[a-z0-9-]{1,16}$/;
const ADDR = /^\d{1,3}(\.\d{1,3}){3}:\d{1,5}$/;

function clean(text, max) {
  return String(text ?? "").replace(/[^\x20-\x7E]/g, "").slice(0, max);
}

export class Lobby {
  constructor(state, env) {
    this.players = new Map(); // "game/code" -> entry
    this.joins = new Map(); // "game/to" -> [{code, name, addr, local, at}]
  }

  prune(now) {
    for (const [key, p] of this.players) if (now - p.at > TTL_MS) this.players.delete(key);
    for (const [key, list] of this.joins) {
      const kept = list.filter((j) => now - j.at < JOIN_TTL_MS);
      if (kept.length) this.joins.set(key, kept);
      else this.joins.delete(key);
    }
  }

  async fetch(request) {
    const url = new URL(request.url);
    let body;
    try {
      body = await request.json();
    } catch {
      return bad("not JSON");
    }
    const game = clean(body.game, 16);
    const code = clean(body.code, 13);
    if (!GAME.test(game) || !CODE.test(code)) return bad("bad game or code");
    const now = Date.now();
    this.prune(now);
    const ip = request.headers.get("CF-Connecting-IP") || "";

    if (url.pathname === "/v1/hello") {
      const addr = ADDR.test(body.addr ?? "") ? body.addr : "";
      const local = ADDR.test(body.local ?? "") ? body.local : "";
      this.players.set(`${game}/${code}`, {
        code,
        name: clean(body.name, 20),
        build: clean(body.build, 24),
        lobby: !!body.lobby,
        players: Math.max(0, Math.min(8, body.players | 0)),
        addr,
        local,
        ip,
        at: now,
      });
      const asked = Array.isArray(body.ask) ? body.ask.slice(0, MAX_ASK) : [];
      const friends = [];
      for (const a of asked) {
        const p = this.players.get(`${game}/${clean(a, 13)}`);
        if (!p) continue;
        friends.push({
          code: p.code,
          name: p.name,
          build: p.build,
          lobby: p.lobby,
          players: p.players,
          addr: p.addr,
          // Same public address: the same home network, so the local address works better.
          local: p.ip === ip ? p.local : "",
        });
      }
      const joins = (this.joins.get(`${game}/${code}`) || []).map((j) => ({
        code: j.code,
        name: j.name,
        addr: j.addr,
        local: j.ip === ip ? j.local : "",
      }));
      return ok({ you: ip, friends, joins });
    }

    if (url.pathname === "/v1/join") {
      const to = clean(body.to, 13);
      const me = this.players.get(`${game}/${code}`);
      const host = this.players.get(`${game}/${to}`);
      if (!me) return bad("check in first", 409);
      if (!host || !host.lobby) return bad("that lobby is not open", 404);
      const key = `${game}/${to}`;
      const list = (this.joins.get(key) || []).filter((j) => j.code !== code);
      list.push({ code, name: me.name, addr: me.addr, local: me.local, ip: me.ip, at: now });
      this.joins.set(key, list.slice(-8));
      return ok({ host: { code: host.code, name: host.name, addr: host.addr, local: host.ip === me.ip ? host.local : "" } });
    }

    if (url.pathname === "/v1/bye") {
      this.players.delete(`${game}/${code}`);
      this.joins.delete(`${game}/${code}`);
      return ok({});
    }
    return bad("unknown", 404);
  }
}

export default {
  async fetch(request, env) {
    if (request.method !== "POST") return new Response("MP5 PC lobby", { status: 200 });
    if (Number(request.headers.get("content-length") || 0) > 4096) return bad("too big", 413);
    // One lobby object for everyone (friends-and-family scale).
    const id = env.LOBBY.idFromName("global");
    return env.LOBBY.get(id).fetch(request);
  },
};
