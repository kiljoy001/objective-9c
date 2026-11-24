# Hypercore feed + Tabula drive

This is a local, cryptographically real Hypercore-style append-only log,
with a drive layer built from Tabula `.tab` files and served over 9P.

It is **not** wire-compatible with Holepunch/Node Hypercore. There is no
Noise handshake, protomux, Hyperswarm discovery, or Hyperdrive metadata
feed. Transport and metadata are 9P + `.tab`, by design.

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
- Append-only **storage** with a key, secret key, data, block index, tree,
  and head.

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
- Block data and manifests are not encrypted. Encrypt at the application layer
  if needed.
- No truncate/fork handling yet. The `fork` field is always 0.
- No network wire protocol. Peers exchange blocks and `.tab` files over 9P.
- No Hyperdrive metadata feed; the `.tab` manifest is the drive index.
- Binary file payloads in the 9P view should be hex-encoded at the application
  layer; the view is text.

## Remote drives

This module is the local, self-contained feed.  For real Holepunch peers
(the noise handshake, hyperswarm discovery and UDX transport) use the
webfs `hyper://` transport instead, which goes through `hyperfs` on
9front.  `stdlib/hyperdrive.o9` exposes that as `Remote`:

```o9
import "hyperdrive.o9";

Remote r = new Remote();               // uses /mnt/web
WebResponse resp = r.get("8z3y3gq54edonuur19g813xm3nnr73n5cb51kt4jy9sqzctiizgo", "/hello.txt");
if(resp.ok()) { print(resp.text()); }
else { print(resp.err(), "\n"); }
```

`stdlib/webfs.o9` is the client underneath: it allocates a webfs
connection (`clone`, `url`, `body`), so the same code fetches `http`,
`https`, `gemini`, `9p`, `styx` and `hyper` URLs, and the transport
(including TLS and the hyper helper) stays in webfs.
