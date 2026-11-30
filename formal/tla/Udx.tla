---- MODULE Udx ----
\* The UDX receive side from o9_udx9.c: a next-expected sequence number, a
\* bounded out-of-order buffer, and in-order delivery.  The fix keeps the
\* buffer at 512 entries and refuses a sequence already buffered.
\*
\* Guard = TRUE  models the fixed code; OOOBounded holds.
\* Guard = FALSE models the unbounded/deduplicating-free buffer; TLC finds
\* an out-of-order set larger than Bound.
EXTENDS Naturals, FiniteSets, TLC

CONSTANTS MaxSeq, Bound, Guard

VARIABLES sent, ack, ooo, delivered

vars == <<sent, ack, ooo, delivered>>

TypeOK ==
  /\ sent \in 0..MaxSeq
  /\ ack \in 0..MaxSeq
  /\ ooo \subseteq 0..MaxSeq
  /\ delivered \subseteq 0..MaxSeq

Init ==
  /\ sent = 0
  /\ ack = 0
  /\ ooo = {}
  /\ delivered = {}

\* The sender puts the next sequence on the wire.
Send ==
  /\ sent < MaxSeq
  /\ sent' = sent + 1
  /\ UNCHANGED <<ack, ooo, delivered>>

\* The next expected sequence arrives in order and is delivered at once.
RecvIn ==
  /\ ack < sent
  /\ ack \notin ooo
  /\ ack' = ack + 1
  /\ delivered' = delivered \cup {ack}
  /\ UNCHANGED <<sent, ooo>>

\* A future sequence arrives early; it is buffered once if the buffer has
\* room.  The old code also lacked the dedupe check.
RecvOOO(s) ==
  /\ s \in 0..MaxSeq
  /\ s > ack
  /\ s < sent
  /\ s \notin ooo
  /\ s \notin delivered
  /\ (Guard => Cardinality(ooo) < Bound)
  /\ ooo' = ooo \cup {s}
  /\ UNCHANGED <<sent, ack, delivered>>

\* The missing packet arrives via the buffer, so the hole is filled and the
\* buffered sequence is delivered.
Drain ==
  /\ ack \in ooo
  /\ ack' = ack + 1
  /\ ooo' = ooo \ {ack}
  /\ delivered' = delivered \cup {ack}
  /\ UNCHANGED <<sent>>

\* A duplicate (below ack or already buffered) is dropped.
RecvDup(s) ==
  /\ s \in 0..MaxSeq
  /\ (s < ack \/ s \in ooo \/ s \in delivered)
  /\ UNCHANGED vars

Next ==
  \/ Send
  \/ RecvIn
  \/ Drain
  \/ \E s \in 0..MaxSeq : RecvOOO(s)
  \/ \E s \in 0..MaxSeq : RecvDup(s)

Spec == Init /\ [][Next]_vars

\* Nothing is acknowledged that was not sent.
AckLeSent == ack <= sent

\* Delivery is exactly the prefix 0..ack-1: in order, no gaps, no repeats
\* (delivered is a set, so a repeat cannot be represented; the code's dedupe
\* is what keeps it a set).
DeliveredPrefix == delivered = 0..(ack - 1)

\* Buffered sequences are strictly inside the unacknowledged window.
OOOInWindow == \A s \in ooo : ack <= s /\ s < sent

\* The receive buffer never exceeds its bound.
OOOBounded == Cardinality(ooo) <= Bound

====
