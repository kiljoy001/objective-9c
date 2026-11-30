; Length bounds for the peer-controlled values in the wire stack.
;
; Each "sound" block asserts the fixed guard and the negation of the safety
; claim, so (check-sat) returning unsat is the proof.  Each "bug" block
; asserts the pre-fix condition and shows a satisfying witness.
;
; Replay:  z3 -smt2 bounds.smt2

; ---------------------------------------------------------------------------
; o9_hdrive.c  hdv_list
; Buffer prefix[600]; writes are strcpy(prefix+6, path) (len+1 bytes) and then
; prefix[6+len] = '/'.  Highest index is 6+len, so len <= 593 is required.
; The fix rejects when len+7 > 600.
; ---------------------------------------------------------------------------
(push)
(declare-const len Int)
(assert (>= len 0))
(assert (not (> (+ len 7) 600)))   ; new guard accepts
(assert (> (+ 6 len) 599))         ; claimed write past prefix[599]
(check-sat)                        ; expect unsat
(pop)

(push)
(declare-const len Int)
(assert (>= len 0))
(assert (< (+ len 1) 600))         ; old guard accepts
(assert (> (+ 6 len) 599))         ; and overflows
(check-sat)                        ; expect sat, witness len = 594
(get-model)
(pop)

; ---------------------------------------------------------------------------
; o9_hdrive.c  hdv_get
; total is an int (2^31-1 max).  The fix rejects when total > 2^30 - blen.
; ---------------------------------------------------------------------------
(push)
(declare-const total Int)
(declare-const blen Int)
(assert (>= total 0))
(assert (>= blen 0))
(assert (not (or (< blen 0) (> total (- 1073741824 blen)))))
(assert (>= (+ total blen) 2147483648))   ; signed int wrap
(check-sat)                                ; expect unsat
(pop)

(push)
(declare-const total Int)
(declare-const blen Int)
(assert (>= blen 1))
(assert (<= blen 1048576))        ; hx_fetch block bound
(assert (>= total 2146000000))    ; many blocks already accumulated
(assert (< total 2147483648))
(assert (>= (+ total blen) 2147483648))
(check-sat)                       ; expect sat: total+blen wraps to -2^31
(get-model)
(pop)

; ---------------------------------------------------------------------------
; o9_noise.c  decryptandhash
; out has cap bytes; decrypt writes ctlen-16 bytes.
; ---------------------------------------------------------------------------
(push)
(declare-const dst Int)
(declare-const ctlen Int)
(declare-const cap Int)
(assert (>= ctlen 16))
(assert (>= cap 0))
(assert (<= (- ctlen 16) cap))            ; guard: ptlen <= cap
(assert (> (+ dst (- ctlen 16)) (+ dst cap)))
(check-sat)                               ; expect unsat
(pop)

(push)
(declare-const ctlen Int)
(declare-const cap Int)
(assert (= cap 512))                      ; rp[512]
(assert (= ctlen 8192))                   ; peer-chosen ciphertext
(assert (> (- ctlen 16) cap))
(check-sat)                               ; expect sat
(get-model)
(pop)

; ---------------------------------------------------------------------------
; o9_protomux.c  recvopen
; PMChan.id is 32 bytes; the copy is idlen bytes.
; ---------------------------------------------------------------------------
(push)
(declare-const len Int)
(assert (>= len 0))
(assert (not (> len 32)))                 ; new guard
(assert (and (> len 0) (> (- len 1) 31)))
(check-sat)                               ; expect unsat
(pop)

(push)
(declare-const len Int)
(assert (> len 32))
(assert (<= len 255))                     ; getbytes length
(check-sat)                               ; expect sat, e.g. len = 33
(get-model)
(pop)

; ---------------------------------------------------------------------------
; o9_dht.c decode / o9_hxseednet.c dhtquery
; Reads b[o] .. b[o+7] for tid (2) + address (6); the fix checks o+8 <= n.
; ---------------------------------------------------------------------------
(push)
(declare-const n Int)
(declare-const o Int)
(assert (>= n 0))
(assert (>= o 0))
(assert (<= (+ o 8) n))
(assert (> (+ o 7) (- n 1)))
(check-sat)                               ; expect unsat
(pop)

(push)
(declare-const n Int)
(declare-const o Int)
(assert (= n 10))                         ; minimum accepted reply
(assert (= o 10))                         ; 9-byte flags varint
(assert (> (+ o 7) (- n 1)))
(check-sat)                               ; expect sat
(get-model)
(pop)

; ---------------------------------------------------------------------------
; o9_hxseednet.c decnoise
; The fix is count > (n-o)/12.  With o <= n this keeps the cursor inside.
; ---------------------------------------------------------------------------
(push)
(declare-const n Int)
(declare-const o Int)
(declare-const count Int)
(assert (>= n 0))
(assert (>= o 0))
(assert (<= o n))
(assert (>= count 0))
(assert (<= count (div (- n o) 12)))
(assert (or (> (* count 12) (- n o)) (> (+ o (* count 12)) n)))
(check-sat)                               ; expect unsat
(pop)

; ---------------------------------------------------------------------------
; o9_hcwire.c  srvnodearray
; One node is two 9-byte uints plus a 32-byte hash: at most 50 bytes, and the
; per-node guard is p+18+32 <= end.
; ---------------------------------------------------------------------------
(push)
(declare-const p Int)
(declare-const e Int)
(assert (>= p 0))
(assert (>= e 0))
(assert (<= (+ p 50) e))                  ; guard p+18+32 <= end
(assert (> (+ p 50) e))
(check-sat)                               ; expect unsat
(pop)

(push)
(declare-const p Int)
(declare-const e Int)
(declare-const n Int)
(assert (= n 128))
(assert (<= (+ p 32) e))                  ; old only checked p+32 <= end
(assert (<= (- e p) 40))                  ; 40 bytes free
(assert (> (+ p 9 (* 50 n)) e))
(check-sat)                               ; expect sat: 128 nodes do not fit
(get-model)
(pop)

; ---------------------------------------------------------------------------
; o9_hcwire.c  srvblock reserve
; Header is at most 45 bytes, each node at most 50, and the fix reserves
; 64 + len + 60*n + 16.
; ---------------------------------------------------------------------------
(push)
(declare-const b Int)
(declare-const e Int)
(declare-const len Int)
(declare-const n Int)
(assert (>= len 0))
(assert (>= n 0))
(assert (> (- e b) (+ 64 len (* 60 n) 16)))
(assert (> (+ b 45 len (* 50 n)) e))
(check-sat)                               ; expect unsat
(pop)

; ---------------------------------------------------------------------------
; o9_hdrive.c  hdv_readrange
; n = min(len, byt-off) and chunk = min(chunk, n-m); the copy is out[m .. m+chunk)
; into a buffer of len bytes supplied by the caller.
; ---------------------------------------------------------------------------
(push)
(declare-const m Int)
(declare-const chunk Int)
(declare-const n Int)
(declare-const len Int)
(assert (>= m 0))
(assert (>= len 0))
(assert (<= n len))
(assert (< m n))
(assert (> chunk 0))
(assert (<= chunk (- n m)))
(assert (> (+ m chunk) len))
(check-sat)                               ; expect unsat
(pop)

; ---------------------------------------------------------------------------
; o9_udx9.c process
; SACK pairs are at b[UdxHeader + 8*i .. +8*i+7] for i < nsack, where
; nsack = (n - UdxHeader) / 8 (and doff == 0).
; ---------------------------------------------------------------------------
(declare-const Hdr Int)
(declare-const n Int)
(declare-const nsack Int)
(assert (>= Hdr 0))
(assert (>= n Hdr))
(assert (= nsack (div (- n Hdr) 8)))
(push)
(assert (and (>= nsack 1) (> (+ Hdr (* 8 (- nsack 1)) 7) (- n 1))))
(check-sat)                               ; expect unsat
(pop)
(push)
(assert (> (+ Hdr (* 8 nsack)) n))
(check-sat)                               ; expect unsat
(pop)

; ---------------------------------------------------------------------------
; o9_protomux.c getbytes
; Returns (p+m, l) with the guard l <= n-m; the slice must stay in [0, n).
; ---------------------------------------------------------------------------
(push)
(declare-const m Int)
(declare-const l Int)
(declare-const n Int)
(assert (>= m 0))
(assert (>= l 0))
(assert (<= (+ m l) n))
(assert (> (+ m l) n))
(check-sat)                               ; expect unsat
(pop)
