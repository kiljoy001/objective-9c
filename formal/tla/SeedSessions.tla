---- MODULE SeedSessions ----
\* The seed's accept loop in o9_hxseednet.c: it reads one datagram, then
\* `serveudx` runs hx_serve_udx (srvproto) to completion for that peer, so
\* `punch_recv` is not called again until the session closes.
\*
\* Servers is the number of concurrent UDX sessions.  With Servers = 1 the
\* liveness property fails: a peer that holds the session starves the next
\* one.  With Servers >= |Peers| both requests are eventually accepted.
EXTENDS Naturals, FiniteSets, TLC

CONSTANTS Peers, Servers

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

AcceptSome == \E p \in Peers : Accept(p)

Next ==
  \/ \E p \in Peers : Request(p)
  \/ AcceptSome
  \/ \E p \in Peers : Finish(p)

\* Weak fairness on each peer's acceptance: if that peer is waiting and a
\* slot is free, the seed does not ignore it forever.  There is no fairness
\* on Finish, because a peer is not obliged to leave.
Spec == Init /\ [][Next]_vars /\ (\A p \in Peers : WF_vars(Accept(p)))

AtMostServers == Cardinality(serving) <= Servers

\* Every peer that asks is eventually served.
Liveness == \A p \in Peers : (p \in requests) ~> (p \in serving)

====
