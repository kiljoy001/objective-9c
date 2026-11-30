---- MODULE Noise ----
\* The XX handshake step machine from o9_noise.c/o9_nstream.c, reduced to
\* the messages that matter for safety: M1 (initiator e), M2 (responder
\* e,ee,s,es), M3 (initiator s,se).  A read at the wrong step, or a second
\* message while one is in flight, is refused by the parser.
EXTENDS Naturals, TLC

VARIABLES istep, rstep, m1, m2, m3, idone, rdone

vars == <<istep, rstep, m1, m2, m3, idone, rdone>>

TypeOK ==
  /\ istep \in 0..2
  /\ rstep \in 0..2
  /\ m1 \in BOOLEAN
  /\ m2 \in BOOLEAN
  /\ m3 \in BOOLEAN
  /\ idone \in BOOLEAN
  /\ rdone \in BOOLEAN

Init ==
  /\ istep = 0 /\ rstep = 0
  /\ m1 = FALSE /\ m2 = FALSE /\ m3 = FALSE
  /\ idone = FALSE /\ rdone = FALSE

\* M1: initiator writes e (step 0 -> 1).
IW1 ==
  /\ istep = 0
  /\ ~m1 /\ ~m2 /\ ~m3
  /\ istep' = 1 /\ m1' = TRUE
  /\ UNCHANGED <<rstep, m2, m3, idone, rdone>>

\* M2: responder consumes M1 and writes e,ee,s,es (step 0 -> 1).
RR1W2 ==
  /\ m1 /\ rstep = 0
  /\ rstep' = 1 /\ m1' = FALSE /\ m2' = TRUE
  /\ UNCHANGED <<istep, m3, idone, rdone>>

\* M3: initiator consumes M2 and writes s,se (step 1 -> 2).
IR2W3 ==
  /\ m2 /\ istep = 1
  /\ istep' = 2 /\ m2' = FALSE /\ m3' = TRUE
  /\ UNCHANGED <<rstep, m1, idone, rdone>>

\* Responder consumes M3 (step 1 -> 2), the only step at which M3 is legal.
RR3 ==
  /\ m3 /\ rstep = 1
  /\ rstep' = 2 /\ m3' = FALSE /\ rdone' = TRUE
  /\ UNCHANGED <<istep, m1, m2, idone>>

\* The initiator splits its transport keys once M3 is written.
IDone ==
  /\ istep = 2 /\ m3 /\ ~idone
  /\ idone' = TRUE
  /\ UNCHANGED <<istep, rstep, m1, m2, m3, rdone>>

Next ==
  \/ IW1 \/ RR1W2 \/ IR2W3 \/ RR3 \/ IDone

Spec == Init /\ [][Next]_vars

\* Steps only move forward and stop at the split.
StepBound == istep <= 2 /\ rstep <= 2

\* The two sides stay in lockstep; the initiator is at most one message
\* ahead because it cannot read M2 before writing M1.
Alternation == istep = rstep \/ istep = rstep + 1

\* At most one handshake message is in flight at a time.
AtMostOneInFlight ==
  (IF m1 THEN 1 ELSE 0) + (IF m2 THEN 1 ELSE 0) + (IF m3 THEN 1 ELSE 0) <= 1

\* Neither side thinks it is done before the other side's message arrived.
NoEarlyComplete ==
  /\ idone => istep = 2
  /\ rdone => (istep = 2 /\ rstep = 2)
  /\ rdone => ~m3

====
