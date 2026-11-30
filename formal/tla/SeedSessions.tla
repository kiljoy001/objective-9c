---- MODULE SeedSessions ----
\* The seed's accept loop in o9_hxseednet.c: it reads one datagram, then
\* `serveudx` runs hx_serve_udx (srvproto) to completion for that peer, so
\* `punch_recv` is not called again until the session closes.
\*
\* Servers is the number of concurrent UDX sessions.  With Servers = 1 and
\* Deadline = FALSE the liveness property fails: a peer that holds the
\* session starves the next one.  Servers >= |Peers|, or Deadline = TRUE
\* (the bounded fix: the seed drops a holder), makes it hold.
EXTENDS Naturals, FiniteSets, TLC

CONSTANTS Peers, Servers, Deadline

VARIABLES requests, serving

vars == <<requests, serving>>

TypeOK ==
  /\ requests \subseteq Peers
  /\ serving \subseteq Peers

Init ==
  /\ requests = {}
  /\ serving = {}

\* A peer asks to be served (it reaches the seed's handshake).
Request(p) ==
  /\ p \in Peers
  /\ requests' = requests \cup {p}
  /\ UNCHANGED serving

\* The seed takes the next waiting peer if a session slot is free.
Accept(p) ==
  /\ p \in Peers
  /\ p \in requests
  /\ p \notin serving
  /\ Cardinality(serving) < Servers
  /\ requests' = requests \ {p}
  /\ serving' = serving \cup {p}

\* A served peer closes its session and frees the slot.
Finish(p) ==
  /\ p \in Peers
  /\ p \in serving
  /\ serving' = serving \ {p}
  /\ UNCHANGED requests

\* The session deadline fires: the seed drops a served peer even if it
\* would rather stay.  This is the bounded alternative to concurrency.
Expire(p) ==
  /\ Deadline
  /\ p \in Peers
  /\ p \in serving
  /\ serving' = serving \ {p}
  /\ UNCHANGED requests

AcceptSome == \E p \in Peers : Accept(p)

Next ==
  \/ \E p \in Peers : Request(p)
  \/ AcceptSome
  \/ \E p \in Peers : Finish(p)
  \/ \E p \in Peers : Expire(p)

\* Strong fairness on each peer's acceptance: a waiting peer that is
\* passed over every time the slot frees is not acceptable.  The deadline
\* needs only weak fairness -- once a peer holds the slot it is enabled
\* continuously.  There is no fairness on Finish, because a peer is not
\* obliged to leave.
Spec == Init /\ [][Next]_vars
        /\ (\A p \in Peers : SF_vars(Accept(p)))
        /\ (\A p \in Peers : WF_vars(Expire(p)))

AtMostServers == Cardinality(serving) <= Servers

\* Every peer that asks is eventually served.
Liveness == \A p \in Peers : (p \in requests) ~> (p \in serving)

====
