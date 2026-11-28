# Security model, liveness, and the 9P policy

This is the evaluation behind the length bounds in `557be65` and the models
in `formal/`.  It records what is actually exposed, what the authentication
policy is, and which liveness properties hold.

## 1. Trust boundaries

- Noise runs before any protocol bytes are parsed: IK for the DHT and
  holepunch, XX for the secret stream.  Everything after the handshake is
  attacker-controlled.
- The read capability is the drive key and its discovery key/topic.  A peer
  that knows them can request blocks; there is no per-peer ACL.  For an
  encrypted drive the capability is the drive key plus the 32-byte
  encryption key (section 2).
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
| Encrypted blocks | the tree and signature cover the ciphertext | the encryption key is the other half of the read capability |
| File names | Hyperbee metadata inside the authenticated feed | none beyond read access |
| Version checkout | a signed tree head at the requested metadata length | the snapshot length is the read boundary |
| Live append | the writer holds the feed secret; the seed reopens and verifies the new head | appends are local to the writer/seed filesystem |
| v1 multisig | Ed25519 over `manifestHash || treeHash || length || fork`; patch proofs are parsed | quorum of declared signers |
| Manifest feed | key = `BLAKE2b(MANIFEST_NS || manifest)`; signer secrets are local 0600 files | quorum of the manifest's signers |

There is no username/password, token, or per-peer policy.  Possession of
the key is the authorization to read, and the sync layer here is read-only,
so there is no write to authorize.

Encryption does not change discovery or authentication: the DHT topic is
still derived from the feed key, so a peer without the encryption key can
sync, verify the tree and signatures, and learn block lengths and the
number of blocks -- and cannot read a byte.  There is no decryption oracle:
a wrong key produces bytes that fail the Hyperbee/manifest parse, not an
error that distinguishes "wrong key" from "corrupt content".  The
publisher's `enckey` file is a local secret (mode 0600); seeds read it at
open when it is present and serve ciphertext, so a seed never needs
plaintext after publish.  A blind copy without `enckey` still syncs,
verifies and serves ciphertext; it simply cannot decrypt locally, which is
the same position as a peer that has the feed key alone.

### 9P server (`o9_hswarm.c`) — removed

The file used to carry a complete read-only 9P server (`Fs`, `serve`,
`serve9p`, `MaxFid`, the path/fid/stat helpers) that nothing called.  It
was removed rather than wired: the wire stack serves Hypercore sync, and a
9P listener would need one `Fs` per connection plus a transport that
supplies authentication.  `P9Auth.tla` remains as the record of the policy
it would have had:

- `Tauth` → `"authentication not required"` (auth is left to the transport).
- `Tattach` → any fid, any uname/aname, always `/`.
- `Topen` → `OREAD`/`OEXEC` only; all mutations → an error.
- `Tversion` → frees every fid in the `Fs` and sets one global `msize`.

Read-only holds for every message type, there is no authentication at that
layer, and one `Fs` must serve exactly one connection: with
`Isolated = FALSE` the shared table violates `FidHeld` because one client's
`Tversion` frees another's fids.

## 3. Liveness

### Seed admission — concurrent sessions, with a deadline

`seednet_serve` used to read one datagram and run `serveudx` to completion,
so one peer held the seed.  It now runs a dispatcher: the handshake reply
carries a fresh per-session UDX id, the dispatcher routes each packet by
that id, and every peer gets its own `sessrun` proc with its own `Udx`,
Noise copy and secretstream state.  `o9hxmaxsessions` (default 8, max 64) bounds concurrency;
`SeedSessions.tla`'s `Servers >= |Peers|` case is the model of that.

The session deadline is the backstop: `srvproto` drops a session after 60 s
with no frame (`o9hxidlems`) or 10 min total (`o9hxsessionms`); setting
either to `0` disables that limit.  The
`Servers = 1, Deadline = TRUE` model still proves `request ~> served` for
the degenerate case; the code instantiates both the slots and the deadline.
`e2e_drive_conc` opens two `hxswarmat` connections (dedupe off) and reads
the same 600 000-byte file from both.

### TCP connection count

`seedtcp` spawns one `connproc` per accepted connection and caps the live
count at `o9hxmaxtcp` (default 64, max 256).  Above the cap the accepted fd
is closed, so a peer cannot exhaust procs; the per-connection work is also
bounded by the session deadline between frames.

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
- `udx_close` sets `closed`, sends `UdxDestroy`, and **joins** the reader:
  the reader sets `rdead` under `u->lk`, and the owner frees the shared
  buffers only after that.  The read is under a 200 ms alarm and the
  holepunch `urecv` returns `-1` once its `Udx` is closed, so the join is
  short.  There is deliberately no timeout that frees memory the reader may
  still use; a custom `xrecv` must return when the stream is closed.
- `seedrefresh` re-announces every 3 s until `stop`; `close()` sets the
  flag and the proc exits.

## 4. What changed

1. **Dead 9P server removed** (`o9_hswarm.c`): `Fs`, `HFid`, `serve`,
   `serve9p`, `MaxFid`/`MaxMsize` and their path/fid helpers are gone.  The
   stale `hyperfs — read-only 9P2000 server` header now describes the swarm
   driver and feed server.  `P9Auth.tla` keeps the policy as the record of
   what would need to be true if it is ever reintroduced: one `Fs` per
   connection, never shared.
2. **Seed sessions are concurrent and bounded**: up to `o9hxmaxsessions` (default 8, max 64) UDX
   peers each get their own `sessrun` proc, `Udx` and queue, routed by the
   per-session id from the handshake.  `srvproto` still drops a session
   after 60 s idle or 10 min total (`o9hxidlems`, `o9hxsessionms`; `0`
   disables either) as a backstop.  The TCP listener already spawns one proc per connection.
3. **Close is a join**: `udx_close` waits for `rdead`, the reader sets it
   under `u->lk`, and the holepunch receive path stops on `closed`.  The
   buffers are freed only after the reader has left.
4. **"The key is the read capability"** is stated where keys are handed
   out: `stdlib/hypercore.o9`, `stdlib/hyperdrive.o9` (`Remote`/`Swarm`)
   and `stdlib/publisher.o9`.  A private drive needs a capability the seed
   checks, not an unguessable path.
5. **TCP connections are capped**: `o9hxmaxtcp` (default 64, max 256)
   bounds live `connproc`s; over the cap the accepted fd is closed.
6. **Encrypted drives split the capability**: the feed key still finds and
   verifies the log, and a 32-byte encryption key is required to read a
   block.  The tree covers ciphertext; the local `enckey` stays 0600; a
   seed without it is a blind store.
7. **Version checkout is a signed length**: the client advertises the
   metadata length, the seed signs that historical peak set on demand, and
   proofs are generated against it.  Metadata scans stop before `version`;
   blob fetches stop before the highest block any visible entry references.
   A read-only seed without the secret can only serve the current tree.
8. **Writes stay local to the writer**: `hc_appendv` commits a batch under
   one head; `hcdriveput` appends a blob and an entry/index pair;
   `hc_truncate` drops a suffix, bumps the fork and signs a new head.  A
   seed refreshes under the feed lock, re-verifies the head, and sends a
   new sync.  There is no remote write request, so a peer cannot turn a
   read capability into an append.  A checkout pins the fork it first saw
   and fails if the feed is reorged underneath it.
9. **v1 multi-signer signatures use the manifest hash**: the old code
   checked them against the compat namespace/key form.  Patch proofs are
   accepted and their signatures are checked over the new tree; the
   auxiliary patch nodes are parsed but not needed because the upgrade
   carries the new roots.  The writer has no multi-signer manifest
   generator; manifest feeds and multi-signer drives are now created and
   signed locally.  The drive key is the metadata manifest hash; the blob
   key is the derived content-manifest hash, and the client derives that
   manifest from the metadata manifest before trusting the blob signers.
   Multi-signer drives can be encrypted with the same default-encryption
   key on both feeds, and the direct TCP client now verifies the metadata
   manifest, the derived content manifest and the header content key.
   Partial (patch) signatures can be generated with the new node map and
   verified against the new tree; the feed head itself stays a full
   signature so a fresh reader can verify without history.

## 5. Formal evidence

`sh formal/run.sh` replays:

- Z3: 12 proved bounds, 6 pre-fix witnesses; 3 nonce-uniqueness lemmas and
  the index-only collision witness; 3 checkout-boundary lemmas and their
  inclusive-scan witnesses; 3 truncate/fork lemmas and their unchecked
  witnesses.
- TLC: `Noise`, `Protomux`, `Udx`, `SeedSessions`,
  `SeedSessionsDeadline`, `P9Auth`, `EncryptedDrive`, `WritableFeed` pass;
  the `*Bad` / `*Shared` variants fail the expected property.

The models are finite abstractions; there is no refinement proof from the
models to the C.  `formal/README.md` states exactly what is assumed.
