; Reorg/truncate boundaries.
;
; hc_truncate accepts length <= current, writes only the prefix, increments
; the fork, and signs the new head.  The fork bump is not cosmetic: default
; encryption uses (index, blinded fork) as the nonce input, so a block that
; reuses an index after a truncate must not reuse the old fork.
;
; Replay:  z3 -smt2 reorg.smt2

; ---------------------------------------------------------------------------
; A truncate never grows the feed.
; ---------------------------------------------------------------------------
(push)
(declare-const oldlen Int)
(declare-const newlen Int)
(assert (<= newlen oldlen))       ; guard
(assert (> newlen oldlen))        ; negated claim
(check-sat)                       ; expect unsat
(pop)

; ---------------------------------------------------------------------------
; The new fork is strictly greater than the old one.
; ---------------------------------------------------------------------------
(push)
(declare-const oldfork Int)
(declare-const newfork Int)
(assert (> newfork oldfork))      ; guard
(assert (= newfork oldfork))      ; negated claim
(check-sat)                       ; expect unsat
(pop)

; ---------------------------------------------------------------------------
; A block reusing an index after a truncate gets a different nonce prefix,
; because the fork (and therefore the blinded fork) changed.
; ---------------------------------------------------------------------------
(push)
(declare-const idx (_ BitVec 64))
(declare-const f1 (_ BitVec 64))
(declare-const f2 (_ BitVec 64))
(declare-const b (_ BitVec 64))
(assert (distinct f1 f2))
(assert (= (concat idx (bvxor f1 b)) (concat idx (bvxor f2 b))))
(check-sat)                       ; expect unsat
(pop)

; ---------------------------------------------------------------------------
; Counterexample: keeping the fork while reusing an index repeats the nonce
; prefix, which is exactly what the fork bump prevents.
; ---------------------------------------------------------------------------
(push)
(declare-const idx (_ BitVec 64))
(declare-const f (_ BitVec 64))
(declare-const b (_ BitVec 64))
(assert (= (concat idx (bvxor f b)) (concat idx (bvxor f b))))
(check-sat)                       ; expect sat
(get-model)
(pop)

; ---------------------------------------------------------------------------
; Counterexample: an unchecked truncate to a larger length.
; ---------------------------------------------------------------------------
(push)
(declare-const oldlen Int)
(declare-const newlen Int)
(assert (= oldlen 2))
(assert (= newlen 3))
(check-sat)                       ; expect sat
(get-model)
(pop)
