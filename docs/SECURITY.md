# Security model, liveness, and the 9P policy

This is the evaluation behind the length bounds in `557be65` and the models
in `formal/`.  It records what is actually exposed, what the authentication
policy is, and which liveness properties hold.

## 1. Trust boundaries

- Noise runs before any protocol bytes are parsed: IK for the DHT and
  holepunch, XX for the secret stream.  Everything after the handshake is
  attacker-controlled.
- The read capability is the drive key and its discovery key/topic.  A peer
  that knows them can request blocks; there is no per-peer ACL.
- The seed is public by design: `seednet_serve` answers any DHT handshake
  for the topic and then serves Hypercore sync over UDX.
- **No 9P listener is on the wire.**  The 9P code in `o9_hswarm.c` is not
  reachable (section 2).

## 2. Authentication and authorization

### Wire layer

| layer | authentication | authorization |
|---|---|---|
| DHT / holepunch | Noise IK against the peer's static key | topic membership only |
| Hypercore sync | Noise XX, then `hx_onopen` compares the derived capability | the drive/discovery key is the capability |
| File names | Hyperbee metadata inside the authenticated feed | none beyond read access |

There is no username/password, token, or per-peer policy.  Possession of
the key is the authorization to read, and the sync layer here is read-only,
so there is no write to authorize.

### 9P server (`o9_hswarm.c`)

`serve()`/`serve9p()` are **not reachable**: `serve9p` is `static`, has no
caller, and no builtin or program exports it.  What would run if it were
wired up:

- `Tauth` → `"authentication not required"` (auth is left to the transport).
- `Tattach` → any fid, any uname/aname, always `/`.
- `Topen` → `OREAD`/`OEXEC` only; directories are read-only.
- `Twrite`, `Tcreate`, `Tremove`, `Twstat` → `"read-only filesystem"`.
- `Tversion` → frees every fid in the `Fs` and sets one global `msize`.
- `MaxFid = 128`; a client can exhaust it.

So read-only holds for every message type, there is no authentication at
this layer, and one `Fs` must serve exactly one connection: otherwise a
client's `Tversion` frees another client's fids and its `msize` throttles
everyone.  `P9Auth.tla` checks the first two and, with `Isolated = FALSE`,
finds the third (an invariant violation on the shared table).

## 3. Liveness

### Seed admission (fails with one slot)

`seednet_serve` reads one datagram and calls `serveudx`, which runs
`hx_serve_udx`/`srvproto` to completion before returning to `punch_recv`.
A peer that keeps the UDX session open (a valid frame or keepalive is
enough; `SrvIdle` just loops) keeps every other peer waiting.

`SeedSessions.tla`:

- `Servers = 1` (the current code): `request ~> served` is violated; TLC
  returns a lasso in which peer 2 holds the slot and peer 1 waits forever.
- `Servers = |Peers|` with weak fairness per peer: the property holds.

The current design therefore has no per-peer service guarantee.  A second
slot (another proc, each with its own `serveudx`) or a session deadline is
needed before calling it live for multiple peers.

### UDX retransmission

`flush` resends unacked packets with exponential backoff capped at 2 s, and
`udx_read` calls `flush` on every loop iteration.  A write keeps being
retransmitted while the owner keeps reading (both the client `hcpump` and
the seed `srvproto` do).  This is a mechanism, not a proved liveness
property: a lossy path or an owner that stops calling into UDX can still
starve a packet.  The TLA+ models assume fair delivery.

### Idle and close

- `SrvIdleMs = 2000`: an idle session returns `SrvIdle` and the serve loop
  continues; it does not close the session.
- `udx_close` sets `closed`, sends `UdxDestroy`, and waits up to
  200 × 10 ms for the reader to set `rdead`; the reader wakes on the 200 ms
  read tick.  If the reader is delayed past 2 s the owner frees buffers the
  reader still looks at, so the wait is a bound, not a join.
- `seedrefresh` re-announces every 3 s until `stop`; `close()` sets the
  flag and the proc exits.

## 4. Findings and recommendations

1. **Dead 9P server.**  Either remove `serve()`/`serve9p()` or wire it with
   one `Fs` per connection and a documented public-read policy.  Do not
   expose a shared `Fs` over a network fd.
2. **Seed is single-session.**  If it should serve more than one peer, run
   each accepted session in its own proc with its own `Udx`, or add a
   session deadline.
3. **Close is bounded, not joined.**  Make the reader acknowledge `closed`
   before the owner frees (a channel or a counter), or keep the buffers
   alive until `rdead`.
4. **Public read is the model.**  Say so where the key is handed out; a
   private drive needs a capability the seed checks, not just an
   unguessable path.

## 5. Formal evidence

`sh formal/run.sh` replays:

- Z3: 12 proved bounds, 6 pre-fix witnesses.
- TLC: `Noise`, `Protomux`, `Udx`, `SeedSessions`, `P9Auth` pass; the
  `*Bad` / `*Shared` variants fail the expected property.

The models are finite abstractions; there is no refinement proof from the
models to the C.  `formal/README.md` states exactly what is assumed.
