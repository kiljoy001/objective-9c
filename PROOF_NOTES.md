# Proof notes

## 2026-11-27 — seed liveness and the 9P policy (retrieval gate)

Scope: `formal/tla/SeedSessions.tla` (changed: `Expire` / `Deadline`, strong
fairness on `Accept`) and `formal/tla/P9Auth.tla` (unchanged; the comment
now records that the server was removed).  The earlier Z3 bounds and the
Noise/Protomux/Udx models predate this gate; they are listed below as
existing repository specs, not as results of this retrieval.

### rag9p corpus queries (category `proof_textbooks`)

1. `strong fairness liveness property` → 1 hit: *Concrete Semantics*
   (Nipkow, Klein), Part 319 — compiler liveness analysis; a different
   sense of "liveness", **not used**.
2. `weak fairness WF_ SF_ fairness conjunct` → **0 hits**.
3. `inductive invariant preservation safety` → 1 hit: *Mathematics for
   Computer Science* (Lehman, Leighton, Meyer), Part 275, "The Invariant
   Principle" — **used**: a safety property is a preserved invariant that
   holds in `Init`.
4. `resource allocation liveness starvation model checking` → **0 hits**.
5. `temporal logic fairness liveness` → 2 hits: *Boxes and Diamonds*
   (Zach), Part 257 (temporal semantics; `F p` / `G p`) — **used** to read
   `p ~> q` as `[](p => <>q)`, and Part 263.
6. `model checking safety property` → **0 hits**.
7. `starvation freedom liveness` → **0 hits**.

The corpus has no TLA+ `WF_`/`SF_` text; the fairness encoding is the TLA+
operator semantics itself.  The empty results are recorded rather than
papered over.

### Repository search

`find` over the tree for `*.tla`, `*.cfg`, `*.smt2`: only `formal/tla/`
(`Noise`, `Protomux`, `Udx`, `SeedSessions`, `P9Auth` and their configs)
and `formal/z3/bounds.smt2`.  No other spec, lemma or invariant encodes the
same obligation, so the pattern is in-repo; nothing external was imported.

### What was used, and why

- *Mathematics for Computer Science*, Part 275: `AtMostServers`,
  `ReadOnly` and `FidHeld` are stated as invariants with `Init`, which is
  the Invariant Principle.
- *Boxes and Diamonds*, Part 257: `~>` is `[](p => <>q)`.  A liveness
  claim without fairness is not a theorem, so the spec carries
  `\A p : SF_vars(Accept(p))` (a waiting peer passed over every time a slot
  frees is unfair) and `\A p : WF_vars(Expire(p))` (the deadline is
  enabled continuously while a peer holds the slot).
- *Concrete Semantics*, Part 319 was a false friend (liveness of
  variables in a compiler), not used.

### Verification (after this note; raw results appended below)

- `tla_parse` on `SeedSessions` and `P9Auth`.
- `tla_check` `SeedSessions.cfg` (Servers=2) → ok.
- `tla_check` `SeedSessionsDeadline.cfg` (Servers=1, Deadline=TRUE) → ok.
- `tla_check` `SeedSessionsBad.cfg` (Servers=1, Deadline=FALSE) →
  violation (expected; the pre-fix behaviour).
- `tla_check` `P9Auth.cfg` (Isolated=TRUE) → ok.
- `tla_check` `P9AuthShared.cfg` (Isolated=FALSE) → `FidHeld` violation
  (expected; the shared-`Fs` policy bug).

### Raw tool results (2026-11-27)

- `tla_parse SeedSessions`: `status: ok` (SANY, exit 0).
- `tla_parse P9Auth`: `status: ok` (SANY, exit 0).
- `tla_check SeedSessions` (Servers=2, Deadline=FALSE): `status: ok`,
  57 states, "No error has been found".
- `tla_check SeedSessionsDeadline` (Servers=1, Deadline=TRUE): `status: ok`,
  45 states, "No error has been found".
- `tla_check SeedSessionsBad` (Servers=1, Deadline=FALSE): the MCP reports
  `status: error` (TLC exit 13) and the stdout contains
  `Error: Temporal properties were violated.` with a counterexample
  (requests={1,2}, serving={2}, then stuttering).  This is the expected
  pre-fix failure; the MCP classifies exit 13 as `error`, not `violation`.
- `tla_check P9Auth` (Isolated=TRUE): `status: ok`, "No error has been found".
- `tla_check P9AuthShared` (Isolated=FALSE): `status: violation`,
  `Error: Invariant FidHeld is violated.` (expected).

The Z3 lemmas in `formal/z3/bounds.smt2` were proved with `z3_prove` before
this retrieval gate was added; they are replayed by `formal/run.sh` and are
not restated here.

### `z3_tla_docs` encoding queries (gate update, 2026-11-27)

The gate now asks for the tool encoding under `z3_tla_docs` as well:

1. `SF_vars strong fairness TLA` → *Learn TLA+* (Wayne), Part 169 — the
   `Spec == /\ Init /\ [][Next]_vars /\ \A self \in Threads :
   SF_vars(thread(self))` pattern; **used** directly (per-peer
   `SF_vars(Accept(p))`).  *Specifying Systems* (Lamport), Part 256 — the
   `SF_v` definition (8.32)/(8.33) and "strong fairness is stronger than
   weak"; **used** to justify strong, not weak, fairness on admission.
2. `leadsto ~> liveness property TLA` → *Learn TLA+*, Part 156 —
   `P ~> Q` is "if P now, Q now or later"; **used** for the property
   statement.  *Specifying Systems*, Part 602, "Be Suspicious of Success" —
   TLC finding no violation does not prove unbounded liveness, and a
   property that should fail is a useful sanity check; **used**: it is why
   `SeedSessionsBad.cfg` exists and why the result is reported as finite
   model checking, not a general proof.
3. `TLC PROPERTY liveness configuration` → *Specifying Systems*, Part 578
   (check a property the spec does not satisfy and confirm TLC reports an
   error) and Part 565 (PROPERTY in the config drives the temporal check);
   **used** for the bad config and the `PROPERTY Liveness` line.

These supplement, and do not replace, the `proof_textbooks` hits recorded
above.  Both categories are now covered; empty results are still recorded.

### 2026-11-27 — seed concurrency (no spec change)

The seed now instantiates the `Servers >= |Peers|` case (`o9hxmaxsessions`, default 8, max 64)
and keeps `Deadline = TRUE` as a backstop; no `.tla`, `.cfg` or `.smt2`
changed.  The existing `formal/proofgate/2026-11-27-seed-liveness.json`
therefore still covers the specs, and
`python3 formal/check_gate.py --all --no-run` passes.  The new
`stdlib/e2e_drive_conc.o9` exercises two independent connections
(`hxswarmat`, dedupe off) against one seed; both read 600 000 bytes.

### 2026-11-27 — encrypted drive capability (nonce uniqueness)

New obligations: `formal/z3/encryption.smt2` (the 16-byte nonce prefix
`index || blinded-fork` is unique per block) and
`formal/tla/EncryptedDrive.tla` (plaintext only for a key holder, and only
after syncing ciphertext).  Retrieval before writing:

1. `proof_textbooks` `nonce reuse two-time pad stream cipher` — **no
   hits**; the corpus has no direct stream-cipher nonce-reuse lemma.
2. `proof_textbooks` `injective function XOR bijection` → *Discrete
   Mathematics: An Open Introduction (4th ed.)*, Levin, Part 179 —
   **used** for "XOR with a fixed key is a bijection", the step that makes
   the blinded fork injective.
3. `proof_textbooks` `bit-vector reasoning nonce uniqueness injective
   encoding` — **no hits**; the arithmetic is small enough for the `BitVec`
   solver directly.
4. `z3_tla_docs` `bitvector distinct concat equality` → *The Z3 Guide*,
   Part 527 — **used** for the `concat`/`bvxor` encoding and the
   `(check-sat)`-by-refutation form.
5. `z3_tla_docs` `invariant definition always true every step` →
   *Specifying Systems*, Lamport, Part 604 — **used** for the invariant
   style in `EncryptedDrive.tla`.
6. `z3_tla_docs` `TLA+ invariant confidentiality attacker never learns
   secret` → *Learn TLA+*, Wayne, Part 75 — **used** as a cross-check on
   the invariant wording (the model proves the key guard, not the cipher).

Repository search: `grep -rniE "nonce|encrypt|secret|cipher" formal`
found only the pre-existing ciphertext bound in `bounds.smt2`; no existing
lemma encoded a nonce prefix.

Results: `z3 -smt2 formal/z3/encryption.smt2` gives
`unsat unsat unsat sat` (three proofs, the index-only collision witness).
TLC: `EncryptedDrive.cfg` has no error; `EncryptedDriveBad.cfg` violates
`NoPlainWithoutKey` as intended.  `formal/run.sh` PASS.
Scope: the proof is the uniqueness precondition, not secrecy of XSalsa20
or BLAKE2b; those remain assumptions (recorded in `formal/README.md`).

### 2026-11-27 — version checkout boundaries

New obligation: `formal/z3/checkout.smt2`.  It proves the metadata scan
`1 .. version-1`, the blob boundary `blockOffset+i < blobversion`, and the
clamp `checkout <= feed length`; the two `sat` blocks are the inclusive
off-by-one forms (one past the snapshot / one past the blob end).

Retrieval before writing:

1. `proof_textbooks` `loop invariant index less than length off by one` —
   **no hits**; the corpus has the range argument but not this loop shape.
2. `proof_textbooks` `inclusive exclusive range bound correctness` →
   *Concrete Semantics: A Proof Assistant Approach*, Nipkow & Klein, Part
   492; *Book of Proof* (3rd ed.), Hammack, Part 193 — **used** for the
   inclusive/exclusive loop boundary.
3. `z3_tla_docs` `linear arithmetic check-sat integer bounds` → *The Z3
   Guide*, Part 129; *Programming Z3*, Bjorner et al., Part 116 —
   **used** for the `Int` encoding and refutation form.
4. `z3_tla_docs` `TLA+ loop invariant finite range` → *Specifying Systems*,
   Lamport, Parts 170/131 — consulted for the invariant framing; the
   obligation itself is arithmetic, so no new TLA module.

Repository search: `grep -rniE "checkout|blobversion|version" formal`
found only the P9Auth `Tversion` action; no existing checkout lemma.

Results: `z3 -smt2 formal/z3/checkout.smt2` gives
`unsat unsat unsat sat sat`; `formal/run.sh` PASS.  This is a safety
boundary, so there is no liveness property to check; the e2e test exercises
the boundary on dev9p (open3 sees a/b, open1 empty, open4 all, open5
refused; the encrypted capability behaves the same).

### 2026-11-27 — writable feed visibility

New obligation: `formal/tla/WritableFeed.tla`.  It models the writer's
append, the seed's idle `hc_refresh` and the client's `Swarm.refresh`
sync, and checks `Ordered` plus `Liveness` (an append eventually reaches
the reader).  `WritableFeedBad.cfg` disables refresh and TLC violates the
liveness property, which is why the seed refresh is load-bearing.

Retrieval:

1. `proof_textbooks` `eventual consistency writer reader visibility append`
   — **no hits**; the corpus has no direct writer/seed/reader model.
2. `proof_textbooks` `liveness property fairness producer consumer` —
   **no hits**.
3. `z3_tla_docs` `TLA+ WF_vars liveness eventually` → *Learn TLA+*, Wayne,
   Part 156; *Specifying Systems*, Lamport, Part 515 — **used** for the
   `~>` property and weak fairness on `Refresh`/`Sync`.
4. `z3_tla_docs` `TLC temporal property violation configuration` →
   *Specifying Systems*, Part 565 — **used** for the bad config.

Repository search: `grep -rniE "writable|append|refresh" formal` found no
existing model.  Results: `WritableFeed.cfg` has no error; the bad config
violates liveness; `formal/run.sh` PASS.  As before, this is a finite
model, not a refinement proof.

### 2026-11-27 — truncate/reorg boundaries

New obligation: `formal/z3/reorg.smt2`.  It proves that truncation never
grows the feed, the fork strictly increases, and a reused index under the
new fork gets a different nonce prefix.  The `sat` blocks are the unchecked
grow and the unchanged-fork nonce reuse.

Retrieval:

1. `proof_textbooks` `fork identifier nonce domain separation` — **no
   hits** for this construction.
2. `proof_textbooks` `monotonic counter prevents reuse` — **no hits**.
3. `z3_tla_docs` `bit-vector concat equality injective` → *The Z3 Guide*,
   Part 403; *Programming Z3*, Part 117 — **used** for the
   `concat`/`bvxor` refutation.

Repository search: `grep -rniE "fork|truncate" formal` found the existing
nonce and checkout lemmas but no fork-bump obligation.

Results: `z3 -smt2 formal/z3/reorg.smt2` gives
`unsat unsat unsat sat sat`; `formal/run.sh` PASS.  The C test
`hypercore_test.c` covers plain and encrypted truncate/re-append/reopen.
Patch signatures (multi-signer reorg proofs) remain unimplemented; this
obligation covers the single-signer fork bump.
