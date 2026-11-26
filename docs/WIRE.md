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
| `o9_hswarm.c` | the connect path from `hyperfs` | ~380 |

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

`hxswarm` keeps one helper process for the whole program and one drive slot
in it per key: opening the same key again bumps a refcount and returns the
same handle, so the DHT walk and punch are paid once per drive rather than
once per open, and a second drive reuses the same helper instead of starting
another one.

```o9
Swarm s = new Swarm();
if(s.open("3df20c99dbd207014e6497cc7965ebc8844ee45b607725474907ecebb235adcd")) {
    print(s.read("/hello.txt"));     // hex bytes
    print(s.list("/"));              // one name per line
}
```

## Why the swarm runs in a helper process

`thread(2)` is explicit about three things that the DHT/holepunch layers
break if driven in-process:

> Threaded programs should use `threadnotify` in place of `atnotify`.

> It is safe to use `rfork` … with the flags `RFNAMEG`, `RFFDG`, `RFCFDG`,
> `RFNOTEG`, `RFENVG`, `RFCENVG`. (To create new processes, use `proccreate`
> and `procrfork`.)

> Thread stacks are allocated in shared memory …

The wire code arms `alarm(2)` around every DHT and punch read and installs
`atnotify` handlers; inside the runtime's threaded process that inherits
libthread's note machinery across a bare `rfork(RFPROC)`, an expired alarm
jumps into dead thread state.  Alarms are also a *process* note, not a
thread or proc one, so in the helper — where the UDX readers are separate
procs — a timeout armed for the connect code can land on a reader.  Every
long-lived proc (UDX reader, helper pipe loop) ignores `alarm` and retries
an interrupted read or write instead of treating it as a close.  Its frames are also larger than a fixed thread
stack allows (`DHT` alone is 512 nodes, ~24 KB).

So the runtime starts `o9hxdrive` once — a standalone program, no libthread —
with `procrfork` and `exec`, and keeps a pipe:

- requests start with an opcode: `o` opens a drive (a 4-byte length and the
  key hex) and is answered with the drive slot, or `0xffffffff` and an error
  length and text; `c` closes a slot; `r` read, `l` list, `s` stat and `g`
  range follow the opcode with a slot byte, a 4-byte big-endian path length
  and the path (`g` adds an 8-byte offset and a 4-byte length); `q` quits;
- replies: a 4-byte length (or `0xffffffff` for failure) and the data; a
  whole-file read larger than 1 MiB fails rather than truncating, and
  `range` is the way to read it in pieces;
- the connect status is the reply to `o`, so a failed DHT walk or punch is
  reported per drive and leaves the helper usable for other drives;
- a QLock in the runtime serialises requests on the pipe, so two O9 threads
  can read different drives (or the same one) without interleaving frames;
- up to eight drives share a helper; the ninth open fails with an error;
- the helper answers one request at a time, so a connect (DHT walk plus
  punch) on one drive delays reads on the others sharing that helper.  A
  single-threaded program is blocked on the open anyway; a program that
  needs a drive read while another connects should open the drives in
  separate processes.

Two pipes, not one: a Plan 9 `#|` channel is hung up only when every
reference closes, and a helper holding a dup of the program's end would
never see EOF — every helper outlived its program.  Requests go one way and
replies the other, so the request pipe hangs up when the program exits.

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
- the helper waits on the request pipe with a one second alarm and ticks
  every open drive when it expires (`hyperfs` does the same between 9P
  messages);
- the reader sends a UDX heartbeat probe after 5 s of its own silence, which
  also keeps the NAT mapping warm;
- `hcpump` drops an empty decrypted frame, which is the peer's keepalive.

The failing counter sample that pinned this down: after 180 s idle a read
reported `closed 0 rdead 0 nrx 30 nprobe 33 seq 13 ack 11` — 30 frames had
arrived and 33 probes had gone out, but none of the arrived frames was ever
acknowledged.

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

`Seed.serve` starts the `o9hxseed` helper (announce/listen, one proc per
connection, exits when the program is gone or `close()` kills it), and
returns the address actually bound.  `FeedRemote` speaks the client half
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

The helper is located through `$o9hxdrive` first, then `/bin/o9hxdrive`,
`$home/bin/o9hxdrive` and `$home/bin/$objtype/o9hxdrive`, so a user install
works without root.

## Build and run

```rc
mk o9c libo9.a o9hxdrive
mk install          # copies o9c, libo9.a and o9hxdrive (or $home/bin)
```

The helper links the wire modules only; it does not link the O9 runtime.
Its connect tracing is silent by default; set `o9hxdebug=1` (or
`O9HXDEBUG=1`) to see the
DHT/punch stages (`punchsample`, `punched from …`, retries).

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

Punching is probabilistic — the NAT mapping that fails from one source port
can work from the next — so the connect retries up to four times with a new
local id and a fresh `udp!*!0` socket.  `hyperfs` on the same peer returns the
same drive (`hello from swarm`, `big.bin` 200000, `index.html` 19).

## Limits

- read-only: no writes, seeding, or patch signatures yet
- one peer per drive, no peer pool
- `hxdial` needs an address; `hxswarm` discovers by key
- the helper is a separate binary; `mk o9hxdrive` must run before `hxswarm`
  can be used
- the drive sync waits on the peer's manifest; a slow or absent peer shows
  up as `swarm: giving up: no reachable peer`
- seeding by key means the same program publishes, announces and reads
  back; a seed left running after its program exits is still possible when
  it is inside a long serve loop, so `close()` is the reliable stop
