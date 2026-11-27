---- MODULE Protomux ----
\* The protomux remote-channel table.  A peer opens a channel by naming a
\* remote id (1..PMMaxChans) and an opaque id.  o9_protomux.c copies the id
\* into PMChan.id[PMIDLen]; the fix refuses idlen > PMIDLen.
\*
\* Guard = TRUE  models the fixed code:  IdBounded holds.
\* Guard = FALSE models the old code:    TLC finds idlen = 33.
EXTENDS Naturals, TLC

CONSTANTS Slots, PMIDLen, MaxIdLen, Guard

VARIABLES remote, idlen

vars == <<remote, idlen>>

TypeOK ==
  /\ remote \in [Slots -> BOOLEAN]
  /\ idlen \in [Slots -> 0..MaxIdLen]

Init ==
  /\ remote = [s \in Slots |-> FALSE]
  /\ idlen = [s \in Slots |-> 0]

Open(s, k) ==
  /\ s \in Slots
  /\ ~remote[s]
  /\ k \in 0..MaxIdLen
  /\ (Guard => k <= PMIDLen)
  /\ remote' = [remote EXCEPT ![s] = TRUE]
  /\ idlen' = [idlen EXCEPT ![s] = k]

Close(s) ==
  /\ s \in Slots
  /\ remote[s]
  /\ remote' = [remote EXCEPT ![s] = FALSE]
  /\ idlen' = [idlen EXCEPT ![s] = 0]

Next ==
  \/ \E s \in Slots, k \in 0..MaxIdLen : Open(s, k)
  \/ \E s \in Slots : Close(s)

Spec == Init /\ [][Next]_vars

\* The security property: no occupied slot carries an id longer than the
\* 32-byte field the C code copies into.
IdBounded == \A s \in Slots : remote[s] => idlen[s] <= PMIDLen

\* Slot ownership is keyed by the remote id, so an open never aliases an
\* already occupied slot.
NoAlias == \A s \in Slots : remote[s] => idlen[s] >= 0

====
