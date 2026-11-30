---- MODULE EncryptedDrive ----
\* The capability split for a default-encrypted drive: the feed key is
\* public and lets any peer sync and verify ciphertext, while the 32-byte
\* encryption key gates decryption.  This is the policy hx_set_encryption
\* implements: hx_fetch verifies first, then calls hx_decrypt only on a
\* core that has an encryption key.
\*
\* EnforceKey = TRUE is the shipped server.  FALSE models the pre-fix (or a
\* mistaken) server that decrypts for any synced peer; TLC then violates
\* NoPlainWithoutKey, which is what makes the key check load-bearing.
EXTENDS Naturals, FiniteSets, TLC

CONSTANTS Peers, KeyHolders, EnforceKey

VARIABLES synced, plain

vars == <<synced, plain>>

TypeOK ==
  /\ synced \subseteq Peers
  /\ plain \subseteq Peers

Init ==
  /\ synced = {}
  /\ plain = {}

\* The drive key is public: any peer may request and receive ciphertext.
Sync(p) ==
  /\ p \in Peers
  /\ synced' = synced \cup {p}
  /\ UNCHANGED plain

\* Decryption requires the encryption key when the server enforces it.
Decrypt(p) ==
  /\ p \in synced
  /\ (EnforceKey => p \in KeyHolders)
  /\ plain' = plain \cup {p}
  /\ UNCHANGED synced

Next ==
  \/ \E p \in Peers : Sync(p)
  \/ \E p \in Peers : Decrypt(p)

Spec == Init /\ [][Next]_vars

\* A peer that is not a key holder never obtains plaintext.
NoPlainWithoutKey == plain \subseteq KeyHolders

\* And no one decrypts before syncing the ciphertext.
NoPlainBeforeSync == plain \subseteq synced

====
