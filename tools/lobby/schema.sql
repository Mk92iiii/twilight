-- Twilight lobby: one row per announced room (id = "ip|port")
CREATE TABLE IF NOT EXISTS rooms (
  id TEXT PRIMARY KEY,
  ip TEXT NOT NULL,
  port INTEGER NOT NULL,
  name TEXT NOT NULL,
  players INTEGER NOT NULL DEFAULT 0,
  salons INTEGER NOT NULL DEFAULT 0,
  version TEXT NOT NULL,
  reachable INTEGER NOT NULL DEFAULT 0,
  checked INTEGER NOT NULL DEFAULT 0,
  last_seen INTEGER NOT NULL
);
CREATE INDEX IF NOT EXISTS rooms_seen ON rooms (last_seen);
