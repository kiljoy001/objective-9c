; Checkout boundaries.
;
; A checkout at metadata length `version` may read blocks 1..version-1 and
; may fetch a blob block only below the highest visible entry end.  These
; are the arithmetic obligations behind the loops in o9_hyperbee.c and
; o9_hdrive.c; the code checks them at runtime, the solver checks the
; implication.
;
; Replay:  z3 -smt2 checkout.smt2
;
; Retrieval: PROOF_NOTES.md, 2026-11-27 checkout entry.  Concrete Semantics
; (Part 492) and Book of Proof (Part 193) cover the inclusive/exclusive
; range argument; The Z3 Guide (Part 129) and Programming Z3 (Part 116)
; cover the linear-integer encoding.

; ---------------------------------------------------------------------------
; Metadata scan: starting at 1 and continuing while seq < version cannot
; reach version.
; ---------------------------------------------------------------------------
(push)
(declare-const seq Int)
(declare-const version Int)
(assert (> version 0))
(assert (>= seq 1))
(assert (< seq version))          ; loop condition
(assert (>= seq version))         ; negated claim
(check-sat)                       ; expect unsat
(pop)

; ---------------------------------------------------------------------------
; Blob boundary: blobversion is the maximum of (blockOffset + blockLength)
; over visible entries.  For a block i inside that entry, i < blockLength,
; so blockOffset + i < blobversion.
; ---------------------------------------------------------------------------
(push)
(declare-const bo Int)
(declare-const bl Int)
(declare-const i Int)
(declare-const blobversion Int)
(assert (>= bo 0))
(assert (>= bl 0))
(assert (>= i 0))
(assert (< i bl))                 ; loop condition
(assert (>= blobversion (+ bo bl))) ; blobversion is the max end
(assert (>= (+ bo i) blobversion))  ; negated claim
(check-sat)                       ; expect unsat
(pop)

; ---------------------------------------------------------------------------
; A checkout length is clamped to the advertised feed length, so every
; block index below the checkout is also below the feed.
; ---------------------------------------------------------------------------
(push)
(declare-const index Int)
(declare-const want Int)
(declare-const remote Int)
(assert (>= index 0))
(assert (> want 0))
(assert (<= want remote))
(assert (< index want))
(assert (>= index remote))        ; negated claim
(check-sat)                       ; expect unsat
(pop)

; ---------------------------------------------------------------------------
; Bad witness: an inclusive scan `seq <= version` reads block `version`,
; one past the last visible metadata block.
; ---------------------------------------------------------------------------
(push)
(declare-const seq Int)
(declare-const version Int)
(assert (> version 0))
(assert (>= seq 1))
(assert (<= seq version))         ; inclusive loop
(assert (= seq version))          ; and it reaches the extra block
(check-sat)                       ; expect sat
(get-model)
(pop)

; ---------------------------------------------------------------------------
; Bad witness: accepting `block <= blobversion` fetches exactly one block
; past the highest visible entry end.
; ---------------------------------------------------------------------------
(push)
(declare-const block Int)
(declare-const blobversion Int)
(assert (>= block 0))
(assert (<= block blobversion))   ; inclusive guard
(assert (= block blobversion))    ; one past the max end
(check-sat)                       ; expect sat
(get-model)
(pop)
