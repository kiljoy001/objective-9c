# The holepunch wire protocol in the O9 stdlib

This is the real Hypercore/Hyperdrive protocol — Noise, protomux, the
hypercore sync messages, Hyperbee metadata — reachable from `.o9` code with
no webfs mount and no 9front service.

## Layers

Vendored from `hyper9`, prefixed where the names would collide with the
local feed code (`hx_`/`HX`, `hdv_`/`HXDrive`, `hcx_`):

| file | what | lines |
|---|---|---|
| `o9_noise.c` | Noise XX handshake | 536 |
| `o9_secretstream.c` | XChaCha20 secretstream framing | 154 |
| `o9_nstream.c` | handshake + stream ids + encrypted frames | 139 |
| `o9_protomux.c` | channel multiplexing | 491 |
| `o9_hcwire.c` | hypercore sync, manifest, Merkle proofs | 1075 |
| `o9_hyperbee.c` | metadata tree | 432 |
| `o9_hdrive.c` | drive: entry + blob feeds, lookup, ranges | 338 |
| `o9_hclient.c` | TCP peer client (dial, attach, read/readdir) | 273 |
| `o9_udx9.c` | reliable UDP | 512 |
| `o9_punch.c` | holepunch framing | 271 |
| `o9_holepunch.c` | PEER_HANDSHAKE payloads | 308 |
| `o9_dht.c` | Kademlia | 619 |
| `o9_hswarm.c` | the swarm driver and feed server | ~380 |

Arithmetic and ciphers stay with the vendored monocypher and the
libsodium-compatible Ed25519 in `tweetnacl_p9.c`; everything above them is
protocol.

## From `.o9`

Builtins (`o9c/grammar.d/01-symbols.y`, implemented in `o9_wire.c`,
`o9_crypto.c`, `o9_swarmproc.c`):

- keys and signatures: `edkeygen`, `edpub`, `edsign`, `edverify`,
  `edexchange`, moncypher's `keygen`/`pubkey`/`sign`/`verify`
- raw primitives: `hashx(msg,n)`, `hmac(key,msg)`, `chacha(key,nonce,ctr,msg)`,
  `poly1305(key,msg)`
- Noise stream: `nzinit`, `nzephemeral`, `nzhandshake`, `nzreadhs`, `nzid`,
  `nzreadid`, `nzsend`, `nzrecv`, `nzhash`, `nztxid`, `nzrxid`, `nzfree`
- straight to a peer: `hxdial(addr,drivekey)`, `hxread`, `hxlist`, `hxerr`,
  `hxclose`
- through the swarm: `hxswarm(key)`, `hxswarmread`, `hxswarmlist`,
  `hxswarmstat`, `hxswarmrange`, `hxswarmerr`, `hxswarmclose`

Object surface: `stdlib/noise.o9` (`NoiseStream`), and `stdlib/hyperdrive.o9`
with `Remote` (peer address) and `Swarm` (key only).  Both expose
`read`, `list`, `stat`, `range`, `err` and `close`.

`hxswarm` keeps one connection per key in the program: opening the same key
again bumps a refcount and returns the same handle, so the DHT walk and
punch are paid once per drive rather than once per open.

```o9
Swarm s = new Swarm();
if(s.open("3df20c99dbd207014e6497cc7965ebc8844ee45b607725474907ecebb235adcd")) {
    print(s.read("/hello.txt"));     // hex bytes
    print(s.list("/"));              // one name per line
}
```

## Process model

Both halves run inside the program: the drive client and the seed.  There is
no helper binary.  The wire stack needs two things from its host, and they differ
between a plain process and the threaded runtime, so libo9 asks instead of
assuming (`o9_hxenv.h`):

- a proc that shares memory: `rfork(RFPROC|RFMEM|RFNOTEG)` in a plain
  program, `proccreate` inside the runtime;
- a note handler: `atnotify` in a plain program, `threadnotify` in the
  runtime.  This one is not optional.  libthread installs `_threadnote` as
  the notify handler, and an alarm whose proc has no registered handler
  reaches the end of `delayednotes` and calls `threadexitsall`: one
  expired DHT timeout would end the program.

`o9_registry_start` installs the runtime implementations through
`hx_setenv`, before any proc exists.  A plain program (a 9P file server
linking libo9) leaves the defaults.

The UDX transport reads its socket in such a proc and queues datagrams;
the alarm waits in the DHT and punch code run in the calling proc, which
re-registers the alarm handler each time so a drive read from another O9
thread points the note at the right proc.  `udx_close` does **not** post a
note at the reader — inside the runtime an unhandled note is fatal to the
whole program — it sets `closed`; the reader wakes on a 200 ms tick, sees
it and stops, and close waits for `rdead` before the owner frees the
struct.

One QLock serialises the program's swarm calls against an idle ticker
proc, so a single Udx is never driven by two procs at once.  The ticker
exists because the peer's keepalive is a zero-length data frame that needs
an ack while the program is not touching the drive; a connect also ticks
the drives already open between its blockings waits (`swarm_setyield`).
The drive and seed tables grow on demand; there is no fixed number of open
drives.

The seed follows the same shape: `seed_start` fills a job struct with the
feed paths and the requested address, spawns the proc, and waits for it to
report what it bound (or why it could not) through that struct; `close()`
sets a stop flag the listen/punch loops check on their one- or two-second
tick, and waits for the proc to leave.  A live UDX session sees the flag
too: its frame read reports "nothing yet" after two seconds instead of
failing, so `srvproto` returns to its loop and stops — closing a serving
class does not wait for the peer to speak.  An accepted TCP connection gets its
own proc with a `dup` of the socket, because these procs share the fd
table.

## Idle connections

The peer keeps a stream alive with a zero-length secretstream message every
5 s of write silence (hyperswarm-secret-stream's `keepAlive`, 5000 ms from
hyperdht).  That is an ordinary UDX data frame, so it needs an
acknowledgement; libudx retransmits an unacknowledged frame and closes the
stream after six RTOs.  That is why a drive went silent after a couple of
idle minutes.

Acknowledgements, heartbeats and window updates are handled by `process()`,
which only ran inside `udx_read` — while a request was in flight.  Now:

- `udx_tick()` drains queued packets through `process()` without taking
  payload out of `rbuf`, so a tick cannot split a framed read;
- a ticker proc inside the program ticks every open drive twice a second
  while any drive is open (`srvproto` keeps reading, which flushes the same way);
- the server's session is bounded but not by a short read timeout: UDX
  frames wait two seconds at a time, and a session is dropped after 60 s
  idle or 10 min total (`o9hxidlems`, `o9hxsessionms`), so a paused drive
  is not mistaken for a dead peer;
- the reader sends a UDX heartbeat probe after 5 s of its own silence, which
  also keeps the NAT mapping warm;
- `hcpump` drops an empty decrypted frame, which is the peer's keepalive.

The failing counter sample that pinned this down: after 180 s idle a read
reported `closed 0 rdead 0 nrx 30 nprobe 33 seq 13 ack 11` — 30 frames had
arrived and 33 probes had gone out, but none of the arrived frames was ever
acknowledged.

## MTU and receive window

UDX follows Node's libudx model: a stream starts at a 1200-byte IPv4
packet, pads data packets in 32-byte steps up to 1500, and stops after
three lost probes at the current size.  `o9hxmtu` sets the ceiling (whole
IPv4 packet, 1200..1500; default 1500); `o9hxrwnd` sets the advertised
receive window (bytes; default 4 MiB, clamped 64 KiB..16 MiB).  A probe is
a normal data packet whose header data-offset describes leading padding, so
a libudx peer accepts it unchanged.  On dev9p a 2 MB read climbed
1200 -> 1424 in eight probe acks with no losses; `o9hxmtu=1200` disables
probing and the read still passes.

## Encrypted drives

An encrypted feed stores and replicates exactly what Node's default
encryption produces.  Each stored block is eight bytes of blinded fork
followed by the payload encrypted with XSalsa20.  The keys are derived from
the feed key and the 32-byte encryption key:

    blockKey   = BLAKE2b-256(DEFAULT_ENCRYPTION || feedKey || encryptionKey)
    blinding   = BLAKE2b-256(blockKey)
    pad        = uint64le(fork) xor first8(stream(blinding,
                                  nonce = uint64le(index) || zeros))
    stored     = pad || stream_xor(blockKey, nonce = uint64le(index) || pad || zeros,
                                  payload)

`DEFAULT_ENCRYPTION` is namespace 5 of `BLAKE2b("hypercore")`.  The Merkle
leaf hash and the signed tree hash cover the stored ciphertext (including
the eight-byte prefix), so a peer with the feed key but not the encryption
key can verify the whole log and cannot read one block.  Local caches and
the persistent store hold ciphertext; plaintext exists only while a reader
holds it, and `hc_get` allocates that copy.

A **capability** is `feedKey || encryptionKey` (128 hex chars) for an
encrypted drive, or the 64-char feed key for a public one.  `Swarm.open`,
`hxdial`, `hxfeed`, and the swarm helper all accept either spelling.  The
publisher keeps the encryption key in `enckey` (mode 0600) beside the feed
secret, so appends and seeds load it without the caller repeating it;
`hccapability(dir)` returns the string to hand to clients.

Create/publish it with `hcnewenc(dir)` and
`hcpublishenc(srcdir, man, metadir, blobdir, mseed, bseed, ekey)` (an empty
`ekey` generates one), or `Publisher.publishEnc` in the stdlib.  Opening an
encrypted directory with `hc_open` is enough for a seed: it reads `enckey`
and serves ciphertext unchanged.  The `enc` marker makes a blind copy
without `enckey` explicit: `hc_getraw` (and therefore serving) still works,
while `hc_get` and `hc_append` refuse instead of treating ciphertext as
plaintext.

## Version checkout

A version is a metadata feed length.  `Swarm.openAt(key, version)` and
`Remote.openAt(addr, key, version)` open a read-only snapshot:

- the client advertises the version in its initial sync;
- the seed recomputes that historical peak set from its stored tree nodes
  and signs it on demand (same Ed25519 head format as the live tree), so
  the client verifies the prefix against a signed head at that length;
- block proofs are generated against the *snapshot* tree, because a prefix
  groups leaves differently from the full tree;
- metadata lookup scans blocks `1 .. version-1` (the YoloIndex is the last
  block of a full generation, which a prefix does not contain);
- the blob view is cut at the highest `blockOffset + blockLength` any
  visible entry references, so future files and their blobs stay outside
  the checkout;
- `blobversion` is enforced on every blob fetch, not just at setup.

A read-only copy without the feed secret can verify and serve the current
tree, but cannot sign an older head; its empty upgrade makes the checkout
fail immediately instead of hanging.  A version past the feed's current
length is refused.

On dev9p, one generation is four metadata blocks (header, `/a.txt`,
`/b.txt`, `/c.txt` + index):

```
meta length: 4
open3: 1   a3 alpha   b3 bravo   c3 nil 1   list3 [a.txt, b.txt]
open1: 1   a1 nil 1   list1 empty
open4: 1   a4 alpha   b4 bravo   c4 charlie
open5: 0   meta sync: checkout 5 is beyond the feed (4)
```

The same snapshot through an encrypted capability:

```
ecap: 128
eopen3: 1   ea3 alpha   eb3 bravo   ec3 nil 1
```

## Writable feeds

`hc_appendv` appends several blocks and publishes one signed head, so a
refreshing seed never sees a partially committed batch.  `hcdriveput`
(and `DriveWriter`, `Publisher.append`) uses it to append a file to an
already published drive:

1. append the blob bytes in 64 KiB blocks;
2. append one metadata entry (`files\0/path` -> the JSON block range);
3. append a fresh flat index naming every live entry, deduplicated by key
   with the highest block sequence winning.

The entry and index are committed under one head.  A seed that opened the
feed earlier calls `hc_refresh` on its idle pass: it reopens the feed,
verifies the new head, swaps the view under the feed lock, and sends a new
sync on the still-open channel.  Block proofs and upgrades take the same
lock, so a refresh never frees a tree under a reader.  A checkout keeps its
`wantlen`, so a live append does not move an existing snapshot.

A client processes the sync with `Swarm.refresh()`; the next read sees the
new length and `hx_fetch` upgrades before using the new roots.  On dev9p,
one file is two metadata blocks (header + entry/index):

```
v1: 2
a0: alpha
put b: 0
b1: bravo      a1: alpha      list1: [a.txt, b.txt]
put a2: 0
a2: alpha2     b2: bravo
open v1: 1     old a: alpha   old b nil: 1
```

The encrypted capability takes the same path:

```
epublish: 0   eserve: 1   eopen: 1   ea0: alpha
eput: 0       erefresh: 0  eb: bravo2  ea1: alpha
```

`hc_truncate` (and `Feed.truncate`) drops blocks at and after a length,
filters the stored tree to that prefix, rewrites `data`/`blocks`/`tree`,
increments the fork and signs the new head.  The C vector test covers a
plain and an encrypted truncate, a re-append at a reused index, and a
reopen:

```
ok truncate       ok truncate append   ok truncate verify
ok truncate reopen
ok trunc enc
```

A seed refresh sees the new fork and length and sends a sync; a live client
invalidates and upgrades.  A checkout pins the fork from its first sync and
fails if the feed is reorged underneath it, rather than silently following
the new history.  The encrypted nonce input is `(index, blinded fork)`, so
the fork bump is what keeps a reused index from reusing a nonce; the bound
is in `formal/z3/reorg.smt2`.

### Multi-signer signatures

A v1 manifest signer signs
`treeSignable(manifestHash, treeHash, length, fork)`; a single signer that
disallows patch can send the bare 64-byte signature, otherwise the upgrade
carries a compact multisig blob.  The blob lists `(signer, signature,
patchLength)` proofs and a top-level node array.  `verify_multisig` now:

- uses the manifest hash (v1) rather than the compat namespace/key form;
- accepts a patch proof (`patchLength > 0`);
- parses the auxiliary patch nodes, but does not need them to reconstruct
  the tree: the upgrade already carries the new roots, and the signer's
  signature over the new tree signable is the binding check.

### Multi-signer manifest feeds

A manifest feed's key is the hash of its v1 manifest (not an Ed25519 public
key).  The manifest lists the version, `allowPatch`, quorum, and each
signer's namespace/public key.  `hc_create_manifest` (and `hcmkmanifest` /
`Feed.createManifest`) writes the binary manifest, one 0600 secret per
signer, and an empty feed; the signing blob contains one proof per
available signer, each over
`treeSignable(manifestHash, treeHash, length, fork)`.  Append, truncate and
reopen work with quorum signatures.

A seed advertises `hasManifest` in sync, answers a manifest request with the
binary manifest, and signs current/historical heads with the feed's signer
secrets.  `hx_feeddial` (raw feed) requests the manifest, checks that its
hash equals the core key, and uses it for upgrades.  `opendrive` already has
the same path for drives.

`o9c/test/hypercore_test.c` covers a two-of-two local feed (create, append,
verify, reopen, truncate).  On dev9p, `stdlib/e2e_manifest.o9` serves a
two-of-two feed over TCP and reads it back through the manifest handshake:

```
new: 0   add0: 0   add1: 1   len: 2
serve: 1   open: 1   flen: 2
block0: 68656c6c6f
block1: 776f726c642121
```  `o9c/test/hcwire_verify_test.c` covers v1 single-proof and patch
signatures, tampering and a wrong tree.

A multi-signer **drive** is published with
`hcpublishmanifest(srcdir, man, metadir, blobdir, signerSeeds, quorum,
allowPatch)`.  The metadata manifest is the drive key; the blob manifest is
derived exactly as `hx_content_manifest` does it (same signers, namespaces
`BLAKE2b(hyperdrive/BLOBS || metaKey || signerNamespace)`), so the metadata
header's content key is the blob manifest hash.  On dev9p:

```
publish: 0
key: dfb2a30e...61d214
serve: 1   open: 1
a: alpha   b: bravo
list: a.txt b.txt
```

`hc_sign_patch` / `Feed.partialSignature(from)` produces a v1 partial
signature blob: every available signer signs the new tree and the blob
carries every new tree node as the top-level patch map.  `hc_verify_patch`
checks the quorum signatures, the per-proof patch length and the node map.
A new reader still uses the full feed head; the patch blob is the artifact
for a verifier that has the old tree.  Selecting only the minimal node set
(and signing from a subset of signers) remains a delegated-signer
optimization.

`hcpublishmanifestenc(... ekey)` / `Publisher.publishManifestEnc` create
the same metadata/blob manifest pair with default-encrypted blocks.  The
capability is the metadata manifest hash plus the 32-byte key.  On dev9p:

```
epublish: 0   ecap: 128   at-rest: 0
eserve: 1   eopen: 1
ea: alpha   eb: bravo
```

The direct TCP client (`Remote`/`hxdial`) requests the metadata manifest,
checks its hash against the drive key, derives the content manifest, checks
the header content key, and verifies blob upgrades with the derived
signers.

## Publishing a drive

`hcpublish(srcdir, srcmanifest, metadir, blobdir, mseed, bseed)` turns a
`.tab` drive into a v9 Hyperdrive, the layout a normal Hyperdrive client
reads:

- **meta feed**: block 0 is the drive header (protobuf field 2 -> field 1
  = the content feed key); every other block is one bee node
  (`"files\0/path"` -> JSON `blockOffset`/`blockLength`/`byteLength`);
  the last block carries a flat YoloIndex listing every entry block in
  key order;
- **blob feed**: the file bytes in 64 KiB blocks, which is what
  `blockOffset` and `blockLength` count.

Serve both feeds with `Seed.serveDrive(metadir, blobdir, addr)`; the
server matches each protomux channel to a feed by discovery key, so the
two feeds share one connection and one handshake.  `Remote` then reads it
exactly like a public drive, verification included (compat tree
signature, upgrade roots, per-block Merkle proofs).

Verified on dev9p with a two-file drive:

```
publish: 0
open: 1
hello: 68656c6c6f2064726976650a      ("hello drive\n")
a: 6161610a                          ("aaa\n")
list: [hello.txt
sub
]
stat: 12 0 0
```

Multi-block blob reads use the same client path as the public drive's
`big.bin` (200 000 bytes), which already reads correctly.

Limits: the flat index must fit in one block (hundreds of files), a file
is read into memory when publishing, and only files are stored; directory
entries are derived from the paths, so an empty directory does not exist.

## Serving a feed from .o9

```o9
import "hyperdrive.o9";

main {
    Seed s = new Seed();
    if(!s.serve("/tmp/feed", "tcp!*!0")) {
        print(s.err());
        return;
    }
    print(s.address());          // tcp!127.0.0.1:65047

    FeedRemote f = new FeedRemote();
    if(f.open(s.address(), keyhex)) {
        print(f.length());        // blocks
        print(f.block(0));        // hex bytes
        f.close();
    }
    s.close();
}
```

`Seed.serve` starts the server in a proc of the program: it opens the feed,
announces, reports the address actually bound, and serves — one proc per
accepted TCP connection — until `close()` sets the stop flag.  `FeedRemote` speaks the client half
with verification on: the served upgrade is checked against the feed key
and every block against the served proof.

Verified on dev9p with a local feed of two blocks:

```
addr: tcp!127.0.0.1!65047
open: 1
flen: 2
block0: 68656c6c6f            ("hello")
block1: 776f726c642121        ("world!!")
```

## Serving a feed

`hx_serve(fd, feed, err, len)` is the writer's half of the same protocol:
it answers the Noise XX handshake as the responder, exchanges stream ids,
opens the feed's protomux channel with the responder capability, sends a
sync with the feed's length, and answers requests.

- a block request gets the block, its length, and the flat-tree sibling
  path that the client's `verify_full()` reconstructs (the same
  `ftparent`/`ftsibling` indexing on both sides);
- an upgrade request gets the feed's roots, no additional nodes, and the
  head signature;
- out-of-range blocks get `noData`.

Verified with a loopback test (`o9c/test/hxserve_test.c`): a local feed
with blocks of 5, 4000 and 32768 bytes is served on TCP and read back by
the client half of the wire code -- `block 0/1/2: ok`.

## Seeding a drive by key on the DHT

`Seed.serveDriveNet(metadir, blobdir)` announces the drive on the public
DHT and serves it to any peer that finds it by key:

- find the `topic` (the discovery key of the meta feed) through the
  routing table, then `FIND_PEER` to each node closest to it; the token in
  the reply goes **in the request header** between `to` and `command`, and
  the signed message is `NS_ANNOUNCE || BLAKE2b(target || id || token ||
  peer || refresh)`.  Without the token header the request is dropped
  before the signature is even checked;
- advertise the addresses the kernel picks for the DHT (the `local` address
  of a bootstrap dial), plus loopback.  `/net/ipselftab` also lists the
  broadcast, network and multicast entries; advertising those made clients
  handshake to `192.168.2.255`;
- answer `PEER_HANDSHAKE` (command 2) as a Noise IK responder and reply with
  a `noisePayload` carrying our `udx` id, secretstream version and
  addresses.  The reply goes to the datagram's **source**, not the request
  header's `to` field, which is where the query was addressed;
- the client holepunches and opens a UDX stream; attach it and run the
  secretstream responder, then `hx_serve_udx` matches each protomux channel
  to a feed by discovery key, so a drive's meta and blob feeds share one
  connection.

Verified on dev9p (two machines, seed announced, client opened by key):

```
new: 0
add: 0
publish: 0
key: 4895e55233e228dafeb8cc17eb1065b31a776c31498f9e724e4e8b8687c32b87
serve: 1
open: 1
hello: 68656c6c6f206e65740a          ("hello net\n")
list: [hello.txt]
stat: 10 0 0
```

The same run over TCP (`Seed.serveDrive` + `Remote`) reads the drive with
two files and a subdirectory:

```
addr: tcp!127.0.0.1!34995
open: 1
hello: 68656c6c6f2064726976650a      ("hello drive\n")
a: 6161610a                          ("aaa\n")
list: [hello.txt sub]
stat: 12 0 0
```

### Traps that cost time

- hyper's `compact-encoding` `uint` is one byte up to `0xfc`, then
  `0xfd`/`0xfe`/`0xff` plus little-endian bytes — not LEB128.  A LEB128
  udx id made the client read only its first byte and address every packet
  to an id nobody had attached.
- `rfork(RFPROC|RFMEM)` shares the data segment but every proc gets its own
  **stack segment**.  A `Udx` on `serveudx`'s stack meant the reader proc
  queued received datagrams into its private copy of `u->raw` while the
  main proc drained a different, always-empty queue: only the packet
  injected by hand was ever processed.  Anything a reader proc touches must
  be heap.
- a UDP socket reports an earlier send's ICMP unreachable on the next read.
  The reader treated any error as end-of-link and set `rdead`, so one stale
  destination killed a live connection whose peer was still retransmitting.

## Build and run

```rc
mk
mk install          # o9c, o9.h, libo9.a and the stdlib
```

When the object list in the mkfile shrinks (a module removed), `ar` refuses
to update an existing `libo9.a` — it reports a duplicate symbol from the old
member and leaves the archive alone, so the link silently uses stale code.
Remove it first: `rm -f libo9.a; mk libo9.a`.

Connect tracing is silent by default; set `o9hxdebug=1` (or
`O9HXDEBUG=1`) to see the DHT/punch stages (`punchsample`, `punched from …`,
retries).  The seed writes its own trace to `/tmp/o9hx-seed.log`.

## Verified on dev9p

```o9
Swarm s = new Swarm();
s.open("3df20c99…b235adcd");
s.read("/hello.txt")   # 68656c6c6f2066726f6d20737761726d  = "hello from swarm"
s.read("/index.html")  # 38 hex chars = 19 bytes
s.list("/")            # hello.txt, index.html, big.bin
s.stat("/hello.txt")   # "16 0 0"  (size isdir mtime)
s.range("/hello.txt", 0, 5)  # 68656c6c6f = "hello"
```

The punch/relay trace for a successful open:

```
tryholepunch: punched
swarm: punched from 38.45.65.15:42390 havepre 0
swarm: connected, pm_init
swarm: opendrive
```

With `o9hxcachedir` set, `e2e_drive_persist` (fixed meta/blob seeds, 2 MB)
runs twice: the first sends 33 block requests; the second sends **0**,
serves 73 blocks from the on-disk store, and returns the same 2,000,000
bytes.  Without the variable the store is in memory only.

`stdlib/e2e_drive_enc.o9` publishes the same kind of drive with
`hcpublishenc` and a fixed encryption key.  On dev9p:

```
cap: 128
enckey: 0                       (matches the supplied key)
at-rest contains plaintext: 0   (blob/data holds ciphertext)
open: 1
read: 68656c6c6f20656e63727970746564206472697665
same: 0                         ("hello encrypted drive")
open without key: 0             (attach cannot read the manifest)
open wrong key: 0
```

Attaching without the encryption key is refused rather than returning a
handle that fails later: `Swarm.open` fetches the metadata manifest, which
is encrypted along with every other block.  A raw feed client can still
sync and verify; only decryption needs the second key.

Punching is probabilistic — the NAT mapping that fails from one source port
can work from the next — so the connect retries up to four times with a new
local id and a fresh `udp!*!0` socket.  the swarm client on the same peer returns the
same drive (`hello from swarm`, `big.bin` 200000, `index.html` 19).

## Stdlib surface

`stdlib/hyperdrive.o9` gives `Remote`, `Swarm` and `LocalDrive`;
`readAll(path)` walks `range()` in 256 KiB chunks (a whole-file read has no
1 MiB cap now that the helper pipe is gone; the cap is per `range` call),
and `readText(path)` hex-decodes the body.

`stdlib/peerpool.o9` adds `PeerPool(key, n)`: `hxswarmat` starts a fresh
connection at a different peer in the DHT result, so the class can hold
several connections for one key, read round robin and fail over when a
handle returns nothing.  `readAll` fetches a file in 256 KiB ranges, moving
each chunk to the next handle, so a peer that dies mid-file costs one chunk
instead of the read.  The client serialises calls, so this is load
spreading and failover, not parallel bandwidth; splitting a single chunk's
blocks across peers needs block-level requests.

`stdlib/publisher.o9` adds `Publisher(base, mseed, bseed)`: `publish(srcdir,
manifest)` writes the next generation into fresh meta/blob directories under
the same two feed seeds, so the drive key does not change, stops the old
seed and serves the new one.  Republishing, not append-and-replicate: a
peer already connected keeps the generation it opened; a peer that opens the
key again gets the new one.

```
pub1: 1
key1: 18eb65134f567bdd350b3ee5472bcedbb6adb73198d349f864eae03da38df868
open1: 1   read1: generation one
pub2: 1
same: 0                     (key unchanged)
open2: 1   read2: generation two
err:
```

`stdlib/drivecache.o9` adds `CachedSwarm(key, dir)`: a path-level cache under
the drive key.  A miss goes to the network and fills it; a hit is answered
from disk.  Constructing it without `open()` and reading gives offline access
to everything a previous run cached — read bodies, listings and stat lines:

```
serve: 1
open: 1
hit1: 6361636865642068656c6c6f0a      ("cached hello\n")
misses: 1
hits: 1
offline open: 0
offline read: 6361636865642068656c6c6f0a
offline text: cached hello
offline misses: 0
```

`CachedSwarm.range(path, off, len)` answers from the cached body (fetching
it whole once on a miss), so sub-range reads work offline too.

`PeerPool.parRange(path, off, count)` is the parallel read: the builtin
splits the range into one contiguous slice per connection that shares the
key, reads each slice in a proc the library spawns, and returns the pieces
in order.  `parRangeChunked(path, off, count, chunk)` hands fixed-size
pieces round robin instead, so a slow peer delays only its own pieces — at
one request (and one proc) per piece.

Measured on the two-seed loopback test, 700 KB, identical bytes in every
case:

```
seq ms: 278     one connection, whole file
chunk ms: 321   pool.readAll, sequential ranges
par ms: 196     parRange, contiguous slices (the default)
pblk ms: 511    parRangeChunked, 64 KiB pieces
```

On a fast link the extra round trips cost more than the parallelism saves,
so contiguous slices are the default; pieces are the shape to reach for
when peers are uneven.

`stdlib/blockcache.o9` adds `BlockStore` and `PagedDrive(key, dir, peers,
65536)`.  A drive stores a file in 64 KiB blocks, so a block read is one
`range` call and the pool's cursor sends each block to the next peer —
block-level distribution over the existing API.  Blocks are cached per
(key, path, index), so a random read of a large file costs one block, and a
`PagedDrive` built with `peers = 0` serves whatever is cached with no
network:

```
peers: 2
head: 30313233343536373839616263646566...      ("0123456789abcdef" x4)
all: 700000        same: 0
off peers: 0
off all: 700000    off same: 0
off range same: 0
```

## Node classes

`stdlib/node.o9` makes a drive a single object:

```o9
DriveNode n = new DriveNode("/var/o9", "site");
n.publish(srcdir, man);          // compat, or publishEncrypted
n.open(n.capability());          // DHT reader
n.readText("/index.html");
n.append("/hello.txt", "hi");    // live append; seed refreshes
n.refresh();
n.close();
```

`DriveNode` persists its `mseed`, `bseed`, encryption key, latest
meta/blob directories, key and version in `<root>/<name>/node.conf`, so a
new process reopens the same drive.  It owns a `Publisher`, a `Seed`, and
a `Swarm` client; `publish`, `append`, `serve`, `open`, `openAt`,
`checkout`, `read`/`readText`/`readAll`, `list`, `stat`, `range`,
`capability`, `address`, `partialSignature` and `close` delegate to them.

`ManifestNode(root, name, signerSeeds, quorum, allowPatch)` configures the
same object for a v1 multi-signer manifest; `publishEncrypted` adds
default encryption and `partialSignature(from)` signs the metadata feed.

`HostNode(root)` manages named drives: `add(name)`, `serveAll()`, `close()`.
Each drive is a `DriveNode` with its own seed and key.

On dev9p:

```
publish: 1   key: c0b5aaa8...0ea655   open: 1   a: alpha
put b: 0     refresh: 0               b: bravo

mpublish: 1  mopen: 1  ma: alpha  mpart: 1
hpublish: 1  hserve: 1 hopen: 1   ha: alpha
```

## Limits

- writes are append-only by default: `hcdriveput` appends blobs, one
  metadata entry and a fresh flat index
- `hc_truncate` drops a suffix, rewrites the prefix, increments the fork
  and signs a new head
- v1 multi-signer signatures, including patch proofs, are verified against
  the new tree signable
- a v1 manifest feed can be created and served (`hcmkmanifest`,
  `Feed.createManifest`); the key is the manifest hash
- a multi-signer drive is published (`hcpublishmanifest`,
  `Publisher.publishManifest`): the metadata feed and a blob feed with the
  derived content manifest
- multi-signer drives can be encrypted (`hcpublishmanifestenc`); the
  capability is the metadata manifest hash plus the encryption key
- the direct TCP client (`Remote`/`hxdial`) now requests and verifies the
  metadata manifest, derives the content manifest, and checks the header
  content key, like the swarm path
- the writer model assumes one writer at a time; a seed refreshes its open copy on the idle pass
  (`hc_refresh`, about two seconds) and a client should call
  `Swarm.refresh()` before reading a live append
- the writer and the seed must share the feed files (same machine or
  namespace); there is no remote write request
- one peer answers a given read: `PeerPool` holds several connections and
  fails over, but a read is not split across peers (no block scheduler)
- the block store is shared by every connection to a feed (one LRU per
  discovery key, `o9hxcachekb`, default 4 MiB, `0` disables), and each
  connection prefetches up to `o9hxflight` blocks (default 8)
- a cached block is keyed by the verified root set (tree hash, fork and
  length), and only verified reads populate it, so two connections at
  different views never share a block
- pool reads use work-stealing workers, one per connection: a fast peer
  takes the next piece instead of being held to a fixed round-robin share
- `o9hxcachedir` makes the block store persistent: blocks are written under
  `<dir>/<discovery-hex>/blk-<fork>-<length>-<root>-<index>` and a
  `bf-...` presence bitfield is maintained; a later process loads verified
  blocks from disk instead of requesting them.  The local disk is trusted
  (files carry a length and BLAKE2b checksum, which catches corruption, not
  a local attacker); files are capped at 16M blocks per feed
- the persistent store is optional; without `o9hxcachedir` the cache is in
  memory only (the stdlib `DriveCache`/`BlockStore` remain separate
  path/key-level file caches)
- a version checkout is a signed metadata feed length inside one published
  generation; a republished generation is a separate feed with the same key
- a read-only seed that has no feed secret can only serve the current tree,
  not historical checkouts
- a drive can be appended in place (`DriveWriter`/`Publisher.append`); a
  running seed refreshes and tells connected peers.  Publishing a new
  generation is still how the whole tree is replaced, and needs a reopen
- `hxdial` needs an address; `hxswarm` discovers by key
- the drive sync waits on the peer's manifest; a slow or absent peer shows
  up as `swarm: giving up: no reachable peer`
- seeding by key means the same program publishes, announces and reads
  back; a seed left running after its program exits is still possible when
  it is inside a long serve loop, so `close()` is the reliable stop

## Security notes

Everything after the Noise handshake is attacker-controlled: DHT and
holepunch datagrams, protomux open/message framing, hypercore sync frames,
Hyperbee metadata and the blob feed.  Each parser keeps a peer-chosen length
away from an unchecked copy:

- noise: `noise_read`/`noise_ik_read` take the destination capacity, so an
  oversized handshake payload fails the handshake instead of overflowing.
  The XX handshake reader discards the payload through scratch memory.
- protomux: a channel id longer than `PMIDLen` (32) is refused before the
  copy into `PMChan.id`.
- hypercore: the serve-side block reply reserves room for the Merkle proof,
  and `srvnodearray` stops at its end pointer.
- drive: the path key is bounded before it is copied, and a file's block
  count and byte length cannot wrap the assembled size.
- DHT: the fixed reply header is range-checked before the tid and address
  are read, and address-list counts are checked before the cursor advances.

The arithmetic of the bounds above is machine-checked with Z3, and the
handshake, protomux, UDX, seed-session and 9P state machines are
model-checked with TLC; see `formal/README.md` and `sh formal/run.sh`.
`docs/SECURITY.md` evaluates the authentication policy and liveness.

Known limits, not vulnerabilities to fix here:

- the wire serves Hypercore sync, not 9P.  The read capability is the
  discovery key: anyone who knows the topic and key can fetch the feed.
  That is what seeding means, so do not seed a private drive.
- the read-only 9P server (`serve`/`serve9p`) was removed; nothing wired
  it.  `P9Auth.tla` keeps the policy as the record if it is ever
  reintroduced: one `Fs` per connection, never shared.
- the seed serves up to `o9hxmaxsessions` (default 8, max 64) UDX peers concurrently, one `sessrun`
  proc and one `Udx` each, routed by a per-session id from the handshake.
  `srvproto` still drops a session after 60 s idle or 10 min total
  (`o9hxidlems`, `o9hxsessionms`; `0` disables either) as a backstop.  See `docs/SECURITY.md`.
- a hostile drive can still cost the client time and memory: whole-file
  reads are capped at 1 GiB in the drive layer and the hex result doubles
  that; a parallel read is capped at `MaxSwarmRange`.  These are bounds, not
  promises of cheapness.
- the UDX receive buffer grows with in-order data from a peer that ignores
  the advertised window; one session is one peer's worth of memory.
