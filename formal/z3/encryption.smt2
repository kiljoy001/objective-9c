; Nonce uniqueness for Hypercore default block encryption.
;
; A block is XSalsa20-encrypted with nonce = uint64le(index) || blinded-fork
; || zeros.  The same per-feed block key is used for every block, so two
; distinct blocks must never share that 16-byte prefix.  The footer proves
; why the blinded fork is load-bearing: with index alone, a reorg that
; rewrites an index reuses the nonce.
;
; Replay:  z3 -smt2 encryption.smt2
;
; Retrieval: PROOF_NOTES.md, 2026-11-27 encrypted-capability entry.  The
; encoding follows the bit-vector extract/concat form in The Z3 Guide
; (Part 527) and the invariant style in Learn TLA+ / Specifying Systems;
; there is no corpus lemma for this particular nonce construction.

; ---------------------------------------------------------------------------
; Different block indices give different nonces, whatever the fork bytes are.
; The assertion is the negation: distinct indices but equal nonce prefixes.
; ---------------------------------------------------------------------------
(push)
(declare-const i1 (_ BitVec 64))
(declare-const i2 (_ BitVec 64))
(declare-const f1 (_ BitVec 64))
(declare-const f2 (_ BitVec 64))
(declare-const b (_ BitVec 64))
(assert (distinct i1 i2))
(assert (= (concat i1 (bvxor f1 b)) (concat i2 (bvxor f2 b))))
(check-sat)                        ; expect unsat
(pop)

; ---------------------------------------------------------------------------
; Same index after a reorg: the fork must change the second half of the
; prefix.  XOR with the per-feed blinding key is injective, so distinct
; forks give distinct blinded forks.
; ---------------------------------------------------------------------------
(push)
(declare-const i (_ BitVec 64))
(declare-const f1 (_ BitVec 64))
(declare-const f2 (_ BitVec 64))
(declare-const b (_ BitVec 64))
(assert (distinct f1 f2))
(assert (= (concat i (bvxor f1 b)) (concat i (bvxor f2 b))))
(check-sat)                        ; expect unsat
(pop)

; The XOR step on its own: the blinded fork is a bijection on 64 bits.
(push)
(declare-const f1 (_ BitVec 64))
(declare-const f2 (_ BitVec 64))
(declare-const b (_ BitVec 64))
(assert (distinct f1 f2))
(assert (= (bvxor f1 b) (bvxor f2 b)))
(check-sat)                        ; expect unsat
(pop)

; ---------------------------------------------------------------------------
; Counterexample: a prefix of the index alone (the pre-blinding scheme)
; collides whenever a reorg rewrites the same index.  A model exists, which
; is why the eight fork bytes are part of the nonce.
; ---------------------------------------------------------------------------
(push)
(declare-const i (_ BitVec 64))
(declare-const n1 (_ BitVec 64))
(declare-const n2 (_ BitVec 64))
(declare-const f1 (_ BitVec 64))
(declare-const f2 (_ BitVec 64))
(assert (= n1 i))                  ; old nonce = index
(assert (= n2 i))
(assert (distinct f1 f2))          ; two forks, same rewritten index
(assert (= n1 n2))                 ; and therefore one nonce
(check-sat)                        ; expect sat
(get-model)
(pop)
