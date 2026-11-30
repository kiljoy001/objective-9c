# o9: A Network-Native Language - Architecture

> **See TOUCHSTONE.md for the architecture of record.**  This document
> is detail under those decisions.  Current architecture: an app is one
> 9P server with a fixed facade (`clone`, session `ctl`/`data`/`status`,
> `methods`, `exports/`, `imports/`). Objects are local CSP actors inside
> that process. `near`, `far`, and `listener` move tabula data only, while
> `dial protocol host:port` opens an explicit network connection;
> source-level remote objects are rejected.

o9 is built on one premise: **the network is not a library, it is the
application's namespace.** Objects are local CSP actors. The network-facing
surface is the app facade: `exports/` publishes tabula data, `imports/`
accepts inert tabula deposits, and `ctl` is an explicit command interface.
Source-level object handles do not cross machines.

## The Four Rings

Each ring uses the cheapest mechanism for what is allowed to cross it.

```
 ring 0  SAME     inside one app process
                  shared memory (Internal structs), asm dispatch cache,
                  CSP channels; distance = -1; no 9P, no marshaling
 ring 1  MACHINE  other processes on this machine
                  /srv posts + namespace binds; explicit app facade commands
 ring 2  NEAR     other machines, local network
                  tabula data over 9P/IL
 ring 3  FAR      wide area
                  tabula data over 9P/TCP
```

The older source-level distance forms select transport for tabula data only.
`dial` creates a `NetConn` for an explicit protocol and endpoint; a 9P mount
still requires a connection to a 9P service.
Remote class/object construction is intentionally rejected, and the old
runtime method-dispatch fallback over `ctl/data` is gone.
Application composition is the app facade's job; the Plan 9 namespace
composes mounted apps, sessions, exports/imports, and lower-level namespace setup
tables.

## Object Model

Every class compiles to:

- an **Internal struct** (authoritative state, persisted per-field via
  libtab), owned by a **CSP actor proc** that serializes all method
  execution - one writer per object, no locks;
- a **local client handle** callers hold for in-process dispatch;
- an **app 9P facade**: root `clone`, `methods`, `status`, `view/`, `exports/`, `imports/`,
  and per-session `<id>/ctl`, `<id>/data`, `<id>/status`;
- generated **impl functions**, asm-cache **thunks**, and same-class-call
  wrappers.

Inheritance is struct embedding with flattened dispatch; interfaces and
`abstract` are compile-time contracts; generics are **monomorphized** -
each concrete instantiation (`Box<int64>` -> `Box__int64`) is a real class.

## Dispatch Tiers (per call, fastest first)

```
 1. asm L1 cache      64-entry direct-mapped, per-client       ~ns
 2. method store      libtab (class, selector) -> thunk;
                      pid-generation guard: a hit is always
                      a same-process pointer                   fill L1, retry
 3. CSP channel       O9Msg over dispatch_chan to the actor    in-process
 4. app facade        explicit ctl write + data read over 9P;
                      never generated source-level remote object dispatch
```

Return values ride in per-call stack frames (`__o9fr[depth]`), so nested
calls cannot interfere. Errors propagate through every tier.

See [ASM_DISPATCH.md](ASM_DISPATCH.md) for the fixed client ABI, cache
layout, miss/refill behavior, and fallback invariants.

## Handles

One identity, two forms:

- **process identity**: the `oid` - resolves through the in-process object
  registry and debug/method metadata;
- **local fast form**: `(dispatch_chan, shm_base, gen)` - valid only
  in-process, guarded by the generation counter.

Channels carry typed o9 values through a generic byte envelope. Handles are
CSP values too: sending one down a channel transfers the capability
(channel mobility), not the actor memory. Crossing a process boundary uses
tabula data or explicit app facade commands, not object-handle rehydration.

## The Data Plane (libtab)

- **O9ObjectStore**: private in-memory libtab carrying oid, type, class,
  status (declared|live), addr+gen, ns, path, owner. `new` writes live
  rows; optional `object` declarations are metadata. It is not mounted as
  a writable `.tab` file.
- **O9MethodStore**: private in-memory libtab carrying class, method,
  selector, arity, signature, thunk addr+gen(pid). Registered at startup
  (inherited methods flattened), backs the dispatch cache, served as each
  class's read-only `methods` file.
- Per-instance field state persisted through `O9State`.

Rule shared by all tables: identity columns are portable truth; `addr`
is a per-process hint that dies with its generation.

Object and method tabs are authority-bearing runtime metadata, not public
data transport. They normally stay in memory only. Any persisted copy is a
debug snapshot and must be read-only/non-authoritative; external mutation
must go through the app facade (`ctl`/methods), never by editing metadata
files.

`O9DEBUG` connects those private tables to the existing debug inspector:
reading the app's `state` file emits read-only method/object snapshots
alongside live instance state. With `O9DEBUG` unset, the inspector remains
gated.

## Cryptographic Security Model

o9 uses Monocypher to provide built-in cryptographic primitives for attestation
and confidentiality.

### The TEXT Invariant

All cryptographic boundary values (public/private keys, signatures, BLAKE2b
digests, keyed MACs, salts, and AEAD cipher blobs) are lowercase hex strings.
Values travel across `.tab` cells, `ctl` lines, 9P messages, and file storage
without encoding changes or binary truncation. An encrypted value is a standard
cat-able string whose payload is sealed.

### Primitives And Custody

- **Attestation**: Monocypher EdDSA-BLAKE2b (`sign`, `verify`) and BLAKE2b-256 (`hash`, `mac`).
- **Confidentiality**: XChaCha20-Poly1305 AEAD (`encrypt`, `decrypt`) and
  X25519 (`exchange`, `xpubkey`).
- **Key Derivation**: Argon2id (`passkey`) matching `libtab` parameters (64 MiB RAM,
  3 passes, 1 lane).
- **Key Custody**: The program manages keys via `keygen`, `passkey`, or `exchange`.
  The runtime never stores persistent keys on its own.

### Memory Isolation: Vault And O9KeyArena

`Vault` isolates cryptographic keys and secret records in a dedicated memory arena
(`O9KeyArena`):

1. **RAM Encryption**: Slot records stored with `put(name, val)` remain AEAD-encrypted
   inside memory with fresh random nonces. Plaintext exists only during active calls.
2. **At-Rest Sealing**: `sealFile` and `sealTab` persist ciphertext blobs to the filesystem.
   Tabulae encrypted this way obey the Inert Data Law: they are inert text at rest.
3. **Zeroization**: `wipe()` and `close()` erase keys, salts, and arena slot memory
   using `crypto_wipe`.

### Secret Fields

Classes can declare `secret string name;`. The compiler replaces the field with
`name__blob` (an AEAD hex blob) and generates accessors (`seal_name`, `open_name`,
`seal_vault_name`, `open_vault_name`). No plaintext accessor exists.

## The Process Model

**One OS process per app instance.** All classes of an app are roommates:
actors share memory and dispatch through ring 0's machinery. The external
surface is the shared app fileserver facade:

```
 app process
 |-- actors (one proc per instance, CSP-serialized)
 |-- object/method stores     <- private runtime metadata
 |-- /srv/<app>               <- published app facade
 \-- root files: clone, methods, status, exports, imports, sessions,
     and actor-owned view namespaces
```

### The Registry Actor (CSP as the intra-program bus)

One registry path per process owns the live handle table:
`register(oid, handle)`, `lookup(oid) -> handle`, and `unregister`.
Single-writer discipline protects the object store. `delete` unregisters
the handle after the actor exits.

Discipline: the registry never calls out synchronously (notifications use
try-send `<-?` / buffered channels); handles travel in messages, never as
nested synchronous call cycles.

### Namespace Control

The retired `link`/`replace`/`union` object-composition model is gone.
Namespace control now has two jobs:

- compose mounted app facades and exported data in a client's namespace;
- let programs use `Namespace`/`MountTable` to build controlled private
  namespaces for setup and isolation.

**The /srv seam (verified on the grid):** a server's self-mount is
visible only inside its own process namespace. The idempotent `/srv`
post is therefore the canonical publication point - machine-global,
importable (`rimport host /srv`), mountable anywhere. Assembled
`/mnt/o9/App` trees are built by consumers in their own namespaces, never
by the server for others.

## Compilation Pipeline

```
 source.o9 -> o9c (prescan registry -> registry-only lexing -> AST with
 Type* + line numbers -> typecheck with bindings -> monomorphize ->
 codegen) -> Plan 9 C -> 6c/6l + libo9.a -> binary
```

Diagnostics carry line numbers everywhere. TTYPEIDENT means *declared
type* - PascalCase members, locals, and bare self-access all work.

## Testing

Compile-and-grep suites (`production_ast.rc`: AST dumps, generated-C
requires, rejection fixtures) plus **execute-and-assert** (`mk run-test`):
real binaries run on 9front, stdout compared - dispatch/frames/self-calls,
builtins, destructors, generics, channels, tabula transport, stdlib, and
libdraw headless checks.

## Roadmap

- [x] Type* metadata, line diagnostics, registry lexing, monomorphization
- [x] Method/object stores; methods file; error propagation; delete;
      stdlib object layer; execute-and-assert harness
- [x] **Phase 1**: idempotent unique `/srv` posts - verified across the
      grid (demo/TWO_MACHINE_DEMO.md)
- [x] **Phase 2**: clone/session facade with per-request session state
- [x] **Phase 3**: `function`/`spawn`/`Task<T>` and stdlib object layer
- [x] **Phase 4**: `MountTable` data layer and `Namespace` object
- [x] **Phase 5**: directional public channel endpoints for UI/event APIs
- [ ] Next: events/watch support for import/export changes;
      higher-level 9P/client helpers

### Queued from o9irc (Nov 2026)

Blocking I/O used to pin the caller's proc: plain `spawn` and actor loops are
`threadcreate` threads in the caller proc, so a call that blocked in the
kernel (a dial, a read, a sleep) froze every task in that program.  o9irc
moved most of it to libthread `ioproc`, but a TLS client could not move: raw
C is only allowed in a `function` body, and the generated `o9_impl_*` entry
points are `static`, so a program had no C function to hand to
`iocall`/`proccreate`.  `spawn proc` (below) is the route for code written
now; a blocking call made directly in an actor method still runs on that
actor's thread.

- [x] **proc-backed spawn**: `spawn proc f(args)` starts the task's loop
      with `proccreate` instead of `threadcreate` (`NFProcSpawn`; the
      generated spawn helper takes an `int __proc`).  Verified with
      `stdlib/e2e_spawn_proc.o9`: `spawn proc Slow(400)` returns in 0 ms and
      the task still completes, while `spawn Slow(400)` costs the caller
      400 ms.  `stdlib/net.o9` now uses `spawn proc` for its blocking calls
      (dial, read, write, accept, announce, mount/unmount), so
      `stdlib/e2e_net_loopback.o9` -- which used to stop after `c1_write` --
      runs the whole transcript and matches its expected file.
- [x] **o9build: compile `deps.tab` `source=` files**: the compiler already
      emitted `o9: source` hints; o9build now compiles each one with the
      program's include flags and links the objects.  Verified with a
      project whose `deps.tab` names `mydep.c`: `o9build app.o9` builds, and
      the program prints the value its C helper returns (`value 65`).
- [x] **spawn retains its string arguments**: the spawn wrappers retain each
      string argument into a small array on the `O9Msg`, and the class loop
      releases them after the dispatch.  Verified with
      `stdlib/e2e_spawn_args.o9`: the caller disposes its string right after
      the spawn and reuses the heap, and the task still prints
      `original-payload`.
- [x] **`NetReadRaw` leaks one empty string per call** (`stdlib/net.o9`):
      the placeholder `o9_string_new("", 0)` was overwritten with the result
      without being disposed; it now allocates only what it returns.
      Checked with empty and invalid tokens (`empty: 0 badfd: 0`).
