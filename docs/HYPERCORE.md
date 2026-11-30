# Hypercore feed + Tabula drive

This is a local, cryptographically real Hypercore-style append-only log,
with a drive layer built from Tabula `.tab` files and served over 9P.

The feed on disk is not Node's storage layout: it is `key`, `secret`,
`data`, `blocks`, `tree` and `head.tab` (below), plus `enckey` and `enc`
when the feed is encrypted, and the `.tab` manifest is this repo's own
drive index. On the wire, the stdlib carries the Holepunch stack itself —
Noise, protomux, hypercore sync, a Hyperbee metadata feed, and
DHT/holepunch/UDX — so a published drive is reachable by key.

## What is real

- Standard **Ed25519** signatures (RFC 8032 / SHA-512), not Monocypher's
  EdDSA-BLAKE2b.
- Hypercore's **flat Merkle tree** with type-separated BLAKE2b-256 hashes:
  - leaf: `BLAKE2b(0x00 || uint64le(len) || data)`
  - parent: `BLAKE2b(0x01 || uint64le(sizeA+sizeB) || hashA || hashB)`
  - tree: `BLAKE2b(0x02 || peak.hash || uint64le(peak.index) || uint64le(peak.size) ...)`
- **Signed heads**:
  `Ed25519(TREE_NS || treeHash || uint64le(length) || uint64le(fork))`
  where `TREE_NS` is `namespace("hypercore", 6)[0]`.
- **Discovery key**:
  `BLAKE2b-256(key=publicKey, message="hypercore")`.
- **Inclusion proofs** that recompute a block leaf, walk the sibling path to
  its peak, bag all peaks into the tree hash, and verify the head signature.
- Full **verification** of every leaf and parent against the stored data and
  tree, plus the signed head.
- **Truncate**: drop blocks at and after `length`, rewrite the prefix files,
  bump `fork`, and sign the new head (`hc_truncate`, `Feed.truncate`).
- **Default-encrypted feeds** (`Feed.createEncrypted`, `hcpublishenc`):
  blocks are XSalsa20 ciphertext behind an 8-byte blinded-fork prefix, and
  the tree covers the ciphertext.
- **v1 multi-signer feeds** (`Feed.createManifest`,
  `Feed.partialSignature`); the key is the manifest hash.
- Append-only **storage** with a key, secret key, data, block index, tree,
  and head, plus the encryption key when the feed is encrypted.

Our test vectors match Node `hypercore-crypto` for the same seed and blocks.

## Feed directory

```text
feed/
  key          64 hex chars, Ed25519 public key
  secret       128 hex chars, Ed25519 secret key (mode 0600)
  data         concatenated block bytes
  blocks       16-byte records: uint64le offset, uint64le length
  tree         48-byte records: uint64le index, uint64le size, hash[32]
  head.tab     schema=hypercore; key, discovery, length, byteLength,
               fork, treeHash, signature
```

`head.tab` is ordinary key=value Tabula text. `data`, `blocks`, and `tree`
are binary because they are feed internals, not interchange data.

## o9 API

```o9
import "stdlib/hypercore.o9";
import "stdlib/hyperdrive.o9";

main {
    Feed f = new Feed("/tmp/log");
    f.create();                 // or f.createSeed(seedHex) for tests
    f.append("hello");
    print(f.length(), " ", f.root(), "\n");
    print(f.verify(), "\n");

    string proof = f.proof(0);
    print(f.verifyProof(f.key(), proof), "\n");

    // Block and range views
    Block b = f.getBlock(0);
    print(b.getLength(), " ", b.verify(), "\n");
    Stream st = new Stream();
    print(st.findBlockIndex(f, 7), "\n");
    print(st.readRange(f, 3, 5), "\n");

    Drive d = new Drive("/tmp/log", "/tmp/drive.tab");
    d.add("/hello.txt", "hello world");
    print(d.read("/hello.txt"), "\n");
}
```

## Drive manifest

The drive is a normal `.tab` file:

```text
schema=drive
	col=path
	col=size
	col=mode
	col=mtime
	col=startBlock
	col=blockCount
	col=contentHash

path=/hello.txt
	size=11
	mode=0644
	mtime=0
	startBlock=5
	blockCount=1
	contentHash=256c83b2...
```

The manifest points at one or more feed blocks. `Drive.add` chunks content
into **32 KiB** blocks and records the count in `blockCount`; `Drive.read`
concatenates the range back together. `Archive`/`Entry` provide the old
drive-style metadata accessors on top of the same `.tab` manifest.

## 9P view

`DriveController` implements the existing `ViewController` interface and
exposes the manifest as a read-only tree:

```o9
import "stdlib/hyperdrive.o9";

main {
    DriveController c = new DriveController("/tmp/log", "/tmp/drive.tab");
    viewController(c);
    serve();
}
```

```rc
mount /srv/DriveController /mnt/drive
cat /mnt/drive/view/hello.txt
cat /mnt/drive/view/dir/sub/file.txt
```

Directories are created from the manifest paths; every file is a `live`
entry whose `readText` pulls the block range from the feed.

## Tests

```rc
mk hypercore-test
```

The test uses a fixed seed and checks the public key, discovery key, tree
hash, signature, proof verification, tamper rejection, reopen, the drive
manifest, and nested paths. The expected key/root/signature match the Node
Hypercore vectors.

## Security and limits

- `secret` is created mode 0600. Treat the feed directory as private; anyone
  who can read `secret` can sign new blocks.
- Blocks and metadata are stored in the clear unless the feed is encrypted.
  `Feed.createEncrypted` and `hcpublishenc` store XSalsa20 ciphertext; the
  read capability is then `key || enckey` (128 hex chars, `capability()`),
  and the publisher keeps the encryption key beside `secret`.
- `Feed.truncate` is a local writer operation: it needs `secret` (and the
  encryption key on an encrypted feed), refuses `length > current`, and
  `o9_hc_truncate` re-verifies afterwards. There is no fork reconciliation:
  a client follows the signed head a peer serves, and only a pinned checkout
  fails when the fork changes (`o9_hcwire.c`).
- The wire protocol exists: Noise XX + secretstream, protomux, hypercore
  sync, Hyperbee metadata. `Remote` and `FeedRemote` dial a TCP address they
  are given; `Swarm` finds the key on the DHT and holepunches a UDX
  connection. There is no 9P listener on the swarm side.
- Discovery limits: IPv4 only (`DHTAddr.ip[4]`), three fixed bootstrap nodes,
  and a bounded lookup (4 rounds of 8 queries). No LAN or multicast
  discovery.
- Writes stay local: there is no write request on the wire, so a writer and
  the seed serving its feed must see the same feed files.
- The 9P view is read-only (`DriveController.writeText` returns -1) and
  serves the bytes `hcdriveread` returns.

## The wire protocol lives in the stdlib

The Holepunch wire protocol is in the runtime itself, not reached through a
file server:

- `o9_noise.c` — Noise XX handshake (X25519/Ed25519, BLAKE2b, ChaCha20-
  Poly1305); `o9_secretstream.c` — XChaCha20 secretstream framing;
  `o9_nstream.c` — handshake followed by the encrypted stream. The vectors
  are in `stdlib/e2e_nstream.o9`, run by `mk run-test`.
- `o9_protomux.c` — channel multiplexing; `o9_hcwire.c` — hypercore sync,
  manifests and Merkle proofs; `o9_hyperbee.c` — the metadata tree;
  `o9_hdrive.c` — drive entries, blobs and ranges.
- `o9_hclient.c` — the TCP peer client behind `Remote`; `o9_udx9.c` —
  reliable UDP; `o9_holepunch.c` and `o9_punch.c` — holepunch framing;
  `o9_dht.c` — Kademlia; `o9_hswarm.c` — the swarm driver and feed server
  behind `Swarm` and `Seed.serveDriveNet`.
- `o9_hypercore_lang.c` publishes a `.tab` drive as a Hyperbee metadata feed
  plus a 64 KiB blob feed; `Remote`, `Swarm`, `FeedRemote`, `DriveWriter`
  and `LocalDrive` are the `.o9` surface.

`docs/WIRE.md` documents the layers, the environment knobs and the known
limits. Still missing: a write request over the wire, a block scheduler (one
peer answers a read), IPv6 and non-DHT discovery, and a 9P listener on the
swarm side.
