# Machine-checked bounds and models for the wire stack

Two kinds of evidence for the security pass in `557be65`:

- **Z3** proves the arithmetic implication behind each length guard: if the
  guard passes, the write stays inside the buffer (and the pre-fix form
  admits a concrete overflow).
- **TLC** exhaustively checks small state machines for the protocols whose
  safety is a state invariant (handshake steps, protomux ids, UDX
  ordering/backpressure).

Run everything:

```
sh formal/run.sh
```

## Z3 — `formal/z3/bounds.smt2`

`(check-sat)` returning `unsat` is the proof (the script asserts the guard
and the negation of the claim).  `sat` blocks are the old-code witnesses.
Expected line sequence:

```
unsat  hdv_list:  len+7 <= 600  ->  highest write index 6+len <= 599
sat    hdv_list:  old len+1 < 600 admits len = 594 (write index 600)
unsat  hdv_get:   guard -> total+blen <= 2^30 < INT_MAX
sat    hdv_get:   total=2146435072, blen=1048576 wraps to -2^31
unsat  noise:     ptlen <= cap -> write end <= buffer end
sat    noise:     ctlen=8192 into cap=512 overflows
unsat  protomux:  idlen <= 32 -> last write index <= 31
sat    protomux:  idlen = 33 overflows PMChan.id[32]
unsat  dht:       o+8 <= n -> reads stop at n-1
sat    dht:       n=o=10 reads b[10..17]
unsat  decnoise:  count <= (n-o)/12 -> cursor stays in [0,n]
unsat  srvnode:   p+50 <= end -> a 50-byte node stays inside
sat    srvnode:   128 nodes into 40 bytes (old p+32-only check)
unsat  srvblock:  reserve covers header + data + proof
unsat  readrange: m < n and chunk <= n-m -> out[m..m+chunk) stays in len
unsat  UDX sack:   last pair ends at or before n-1
unsat  UDX sack:   Hdr + 8*nsack <= n
unsat  getbytes:   l <= n-m -> the slice [m, m+l) stays in [0, n)
```

## Z3 — `formal/z3/encryption.smt2`

The default-encryption nonce is `uint64le(index) || blinded-fork`.  Every
block of a feed uses the same block key, so the prefix must be unique for
every block:

```
unsat  different index -> different nonce, for any fork bytes
unsat  same index, different fork -> different blinded fork
unsat  XOR with the blinding key is injective on 64 bits
sat    index-only nonce: a reorg rewriting the index reuses it
```

The last block is the counterexample that makes the eight-byte fork blinding
load-bearing.  The proof says nothing about XSalsa20 or BLAKE2b themselves;
it proves the uniqueness precondition those primitives need.

## Z3 — `formal/z3/checkout.smt2`

A checkout at metadata length `version` scans blocks `1 .. version-1`, and
a blob fetch is limited by the highest `blockOffset + blockLength` of a
visible entry:

```
unsat  seq < version  -> seq never reaches version
unsat  i < blockLength and blobversion >= blockOffset+blockLength
       -> blockOffset+i < blobversion
unsat  checkout length <= feed length -> every checked-out index is below both
sat    an inclusive `seq <= version` scan reads one past the snapshot
sat    an inclusive `block <= blobversion` guard fetches one past the end
```

The two witnesses are the off-by-one forms the code rejects.

## Z3 — `formal/z3/reorg.smt2`

`hc_truncate` refuses a longer feed, increments the fork, and signs the new
head.  The fork bump is load-bearing for encryption: an index reused after
a truncate must not reuse the old nonce prefix.

```
unsat  truncate guard length <= current -> it cannot grow the feed
unsat  new fork > old fork -> the two forks are distinct
unsat  same index, different fork -> different nonce prefix
sat    same fork and index -> repeated nonce prefix
sat    an unchecked truncate to a larger length
```

## TLA+ — `formal/tla/`

| module | model | property |
|---|---|---|
| `Noise.tla` | M1/M2/M3 XX exchange; the code only reads at the expected step | steps ≤ 2, `istep = rstep ∨ istep = rstep+1`, one message in flight, responder never completes before M3 |
| `Protomux.tla` | remote-id slots, open/close, `open` guard `k ≤ PMIDLen` | `IdBounded` (no occupied slot has an id over 32 bytes) |
| `Udx.tla` | `sent`/`ack`, bounded out-of-order set, in-order delivery | `ack ≤ sent`, `delivered = 0..ack-1`, `ooo` inside the window, `Card(ooo) ≤ Bound` |
| `SeedSessions.tla` | one vs many concurrent seed sessions, `request ~> served` | `AtMostServers`; liveness when `Servers ≥ |Peers|` (the code defaults to 8, `o9hxmaxsessions`, max 64) or a deadline forces the holder out |
| `P9Auth.tla` | 9P attach/version/clunk/read, mutating requests refused | `ReadOnly`, `NoAuth`, `FidHeld` (one `Fs` per connection) |
| `EncryptedDrive.tla` | public feed key syncs ciphertext; decryption gated by the encryption key | `NoPlainWithoutKey`, `NoPlainBeforeSync` |
| `WritableFeed.tla` | writer append, seed idle refresh, client sync | `Ordered`; `Liveness` (append ~> visible) |

The `*Bad` / `*Shared` configs are the pre-fix or alternative condition; TLC
finds the failure, which is what makes the guard or the isolation
load-bearing rather than decorative:

```
ProtomuxBad.cfg     ->  Invariant IdBounded is violated
UdxBad.cfg          ->  Invariant OOOBounded is violated
P9AuthShared.cfg    ->  Invariant FidHeld is violated
EncryptedDriveBad.cfg -> Invariant NoPlainWithoutKey is violated
WritableFeedBad.cfg ->  Temporal properties were violated
SeedSessionsBad.cfg ->  Temporal properties were violated
```

`SeedSessions.cfg` (two slots) and `SeedSessionsDeadline.cfg` (one slot +
deadline) both pass; `SeedSessionsBad.cfg` (one slot, no deadline) fails.
Admission needs **strong** fairness (`\A p : SF_vars(Accept(p))`) because a
waiting peer can be passed over every time the slot frees; expiry needs only
weak fairness.  With no deadline and one slot, no fairness can serve the
second peer, because the slot is never free.

`P9Auth.tla` is kept after the 9P server was removed as the record of the
policy: read-only, unauthenticated, and one `Fs` per connection.

`Noise.tla` has terminal states, so its run passes `-deadlock`; the safety
invariants are unaffected.

## Scope — what is *not* proved

- The Z3 lemmas prove the arithmetic of the guards, not that the C text is
  the formula.  The mapping is by inspection (`len`, `total`, `cap`,
  `idlen`, `n`, `o`, `count`), with C `int` taken as signed 32-bit.
- The TLA+ modules are abstractions, checked for the finite constants in
  the `.cfg` files.  There is no machine-checked refinement from these
  models to the C implementation.
- Liveness of UDX retransmission (a lossy path, fair delivery assumed) is
  out of scope.  The encryption proof covers nonce uniqueness, not the
  secrecy of XSalsa20/BLAKE2b; those remain assumptions, as does the
  correctness of the C calls into libsodium-compatible primitives.
- The checkout proof covers the index ranges, not the flat-tree peak
  grouping or the Ed25519 historical head.  `e2e_drive_checkout.o9`
  exercises the paths at lengths 1, 3 and 4, including an encrypted
  capability; the tree code itself remains tested, not proved.
- The v1 multisig/patch verifier is covered by `hcwire_verify_test`, not
  by a TLA/Z3 model.  `docs/SECURITY.md` evaluates the seed-admission and
  9P results.


## CI proof gate

`.github/workflows/formal.yml` runs `formal/check_gate.py` on every push and
pull request.  The gate fails when a changed `.tla`, `.cfg`, or `.smt2` file
has no fresh retrieval evidence, then replays `formal/run.sh` and requires its
final `PASS`.

Evidence lives in `formal/proofgate/*.json`:

```json
{
  "files": ["formal/tla/SeedSessions.tla"],
  "queries": [
    {"category": "proof_textbooks", "q": "inductive invariant preservation safety"},
    {"category": "z3_tla_docs", "q": "SF_vars strong fairness TLA"},
    {"category": "z3_tla_docs", "q": "TLC PROPERTY liveness configuration"}
  ],
  "hits": [
    {"category": "z3_tla_docs", "title": "Specifying Systems: The TLA+ Language and Tools", "part": 256}
  ],
  "verified": ["formal/tla/SeedSessions.cfg"]
}
```

Rules enforced by the gate:

- At least three distinct queries, in `proof_textbooks` or `z3_tla_docs`.
- At least one hit, or an explicit `{"none": "reason"}` when the corpus has no
  direct match.
- At least one `verified` config or file.
- A proof change must add or modify a record under `formal/proofgate/` in the
  same change.

Specs that predate the gate are grandfathered by
`formal/proofgate-baseline.json`, which stores each file's blob hash at gate
introduction.  Any edit changes the hash, so the file then needs a record like
any other.

Local runs:

```sh
python3 formal/check_gate.py --all          # audit and replay
python3 formal/check_gate.py --all --rag    # also resolve each hit in rag9p
python3 formal/check_gate.py --base HEAD~1 --no-run
```

`--rag` needs the local rag9p OpenSearch endpoint; CI runs without it.
`z3_tla_docs` holds the SMT-LIB 2.6 standard, *Programming Z3*, *The Z3
Guide*, *Specifying Systems*, and *Learn TLA+*.
