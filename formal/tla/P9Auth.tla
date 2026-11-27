---- MODULE P9Auth ----
\* The read-only 9P policy that o9_hswarm.c used to implement
\* (serve/serve9p).  The server was removed as dead code; this module keeps
\* the policy as the record of what would have to hold if it is brought
\* back.  It refuses Tauth ("authentication not required"), attaches any
\* client to "/", and answers every mutating request with "read-only
\* filesystem".
\*
\* Isolated = TRUE  models one Fs per connection: Tversion only frees that
\*                  client's fids (the intended lifetime for serve9p on a
\*                  private fd).
\* Isolated = FALSE models a single shared Fs: one client's Tversion frees
\*                  everyone's fids, and TLC finds FidHeld violated.
EXTENDS Naturals, TLC

CONSTANTS Clients, Isolated

VARIABLES store, attached, ownfid, sharedfid, auth

vars == <<store, attached, ownfid, sharedfid, auth>>

TypeOK ==
  /\ attached \subseteq Clients
  /\ ownfid \in [Clients -> BOOLEAN]
  /\ sharedfid \in BOOLEAN
  /\ auth \in [Clients -> BOOLEAN]

Init ==
  /\ store = 0
  /\ attached = {}
  /\ ownfid = [c \in Clients |-> FALSE]
  /\ sharedfid = FALSE
  /\ auth = [c \in Clients |-> FALSE]

HasFid(c) == IF Isolated THEN ownfid[c] ELSE sharedfid

\* Tauth is refused; the attempt changes nothing.
TryAuth(c) ==
  /\ c \in Clients
  /\ UNCHANGED vars

\* Tattach: no uname/aname check and no auth check.
Attach(c) ==
  /\ c \in Clients
  /\ attached' = attached \cup {c}
  /\ ownfid' = IF Isolated THEN [ownfid EXCEPT ![c] = TRUE] ELSE ownfid
  /\ sharedfid' = IF Isolated THEN sharedfid ELSE TRUE
  /\ UNCHANGED <<store, auth>>

\* Tversion: frees fids for the connection (and detaches it).
Version(c) ==
  /\ c \in Clients
  /\ attached' = attached \ {c}
  /\ ownfid' = IF Isolated THEN [ownfid EXCEPT ![c] = FALSE] ELSE ownfid
  /\ sharedfid' = IF Isolated THEN sharedfid ELSE FALSE
  /\ UNCHANGED <<store, auth>>

\* Tclunk: the client drops its own fid.
Clunk(c) ==
  /\ c \in Clients
  /\ attached' = attached \ {c}
  /\ ownfid' = IF Isolated THEN [ownfid EXCEPT ![c] = FALSE] ELSE ownfid
  /\ sharedfid' = IF Isolated THEN sharedfid ELSE FALSE
  /\ UNCHANGED <<store, auth>>

\* Topen/Tread: read only, and only with a usable fid.
Read(c) ==
  /\ c \in Clients
  /\ HasFid(c)
  /\ UNCHANGED vars

\* Twrite/Tcreate/Tremove/Twstat are all answered with an error.
Refused(c) ==
  /\ c \in Clients
  /\ UNCHANGED vars

Next ==
  \/ \E c \in Clients : TryAuth(c)
  \/ \E c \in Clients : Attach(c)
  \/ \E c \in Clients : Version(c)
  \/ \E c \in Clients : Clunk(c)
  \/ \E c \in Clients : Read(c)
  \/ \E c \in Clients : Refused(c)

Spec == Init /\ [][Next]_vars

\* No sequence of 9P messages changes the drive.
ReadOnly == store = 0

\* The server never completes authentication.
NoAuth == \A c \in Clients : auth[c] = FALSE

\* A client that believes it is attached has a fid to use.
FidHeld == \A c \in Clients : c \in attached => HasFid(c)

====
