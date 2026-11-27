---- MODULE WritableFeed ----
\* A writer appends to a published feed, a seed refreshes its open copy on
\* the idle pass, and a reader processes the new sync on Swarm.refresh().
\* This is the visibility part of the write path; it does not model the
\* metadata index, only that an append eventually reaches the reader when
\* the seed refresh and the client sync are fairly scheduled.
EXTENDS Naturals, TLC

CONSTANTS Target, RefreshOK

VARIABLES wlen, slen, rlen

vars == <<wlen, slen, rlen>>

TypeOK ==
  /\ wlen \in 0..Target
  /\ slen \in 0..Target
  /\ rlen \in 0..Target

Init ==
  /\ wlen = 0
  /\ slen = 0
  /\ rlen = 0

\* The writer appends one block (bounded so TLC has a finite model).
Append ==
  /\ wlen < Target
  /\ wlen' = wlen + 1
  /\ UNCHANGED <<slen, rlen>>

\* The seed's idle pass reopens the feed and notices the new head.
Refresh ==
  /\ RefreshOK
  /\ slen' = wlen
  /\ UNCHANGED <<wlen, rlen>>

\* Swarm.refresh() drains the queued sync; the next read sees the length.
Sync ==
  /\ rlen' = slen
  /\ UNCHANGED <<wlen, slen>>

Next == Append \/ Refresh \/ Sync

Spec == Init /\ [][Next]_vars
        /\ WF_vars(Refresh)
        /\ WF_vars(Sync)

\* The seed never claims a length the writer has not produced, and the
\* reader never claims one the seed has not published.
Ordered == rlen <= slen /\ slen <= wlen

\* Every append eventually becomes visible to the reader.
Liveness == (wlen = Target) ~> (rlen = Target)

====
