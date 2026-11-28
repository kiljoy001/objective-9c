#ifndef _O9_H_
#define _O9_H_

/* Universal Message Model */
typedef struct O9Msg O9Msg;
typedef struct O9Reply O9Reply;
typedef struct O9String O9String;

struct O9Msg {
    ulong sel;
    void *args;
    int nargs;
    void *replyc;		/* Channel* */
    void *task;			/* O9Task* for direct spawn replies; nil otherwise */
    void *sync;			/* O9SyncWait* for direct synchronous replies; nil otherwise */
    void *retained;		/* O9String** kept alive for a task's arguments */
    int nretained;
    char *caller;		/* authenticated/request user, copied by actor */
    int blessed;		/* caller completed factotum-backed auth */
};

struct O9Reply {
    int ok;
    vlong ret;
    double dret;
    void *retbuf;
    uintptr retsz;
    char *err;
};

/* Shared Memory ABI Header */
typedef struct O9Header O9Header;
struct O9Header {
    u32int magic;
    u16int version;
    u16int flags;
    u64int epoch;
    u64int object_id;
    u64int layout_hash;
};

#define O9_MAGIC 0x09090909

/* Dual Asm Table Structures */
typedef struct O9CacheEntry O9CacheEntry;
struct O9CacheEntry {
    u64int hash;
    void *ptr;
};

typedef struct o9_AsmTable {
    O9CacheEntry data_cache[64];
    O9CacheEntry ctrl_cache[64];
} o9_AsmTable;

/* Root Object Template
 *
 * WARNING: The asm dispatch references fixed, pointer-width-dependent
 * offsets into o9_Object and o9_AsmTable, so each supported platform
 * ships its own source: o9_dispatch_<objtype>.s (e.g. o9_dispatch_amd64.s,
 * o9_dispatch_386.s). The mkfile assembles the one matching $objtype.
 * The offsets below are the amd64 layout; the 386 file uses +8/+12/768.
 *   +0:  int fd
 *   +8:  void *shm_base
 *   +16: o9_AsmTable *table
 *   +24: long ref
 *   +32: void *dispatch_chan  (Channel*)
 * Do NOT reorder the first 5 fields.
 * srvname/cachepath/oid/gen are appended at the end and are NOT
 * asm-accessible.
 */
typedef struct o9_Object {
    int fd;
    void *shm_base;
    o9_AsmTable *table;
    long ref;           /* ARC — shared reference count */
    void *dispatch_chan;	/* Channel* */
    int  distance;		/* Tabula transport: -1=same, 0=near/IL, 1=far/TCP */
    char srvname[64];		/* local class name or Tabula transport label */
    char cachepath[128];	/* mounted object cache path */
    char oid[64];		/* registry object id for lookup handles */
    vlong gen;			/* registry generation for lookup handles */
} o9_Object;

/* Runtime Functions */
extern int   o9_ns_app_root(char *buf, int nbuf, char *app);
extern int   o9_ns_service_name(char *buf, int nbuf, char *app, char *type, char *inst);
extern int   o9_ns_object_path(char *buf, int nbuf, char *root, char *inst);
extern int   o9_ns_class_path(char *buf, int nbuf, char *root, char *type);
extern int   o9_ns_ensure_dir(char *path);
extern int   o9_ns_ensure_app(char *root);
extern int   o9_init_client(void *client, char *srvname, int size);
extern int   o9_init_client_path(void *client, char *path, char *srvname, int size);
extern int   o9_connect(void *client, char *addr, char *srvname, int distance);	/* Tabula transport: near=0 IL, far=1 TCP */
extern void* o9_dispatch_call_checked(void *client, ulong hash, void *args);
extern void  o9_cache_fill(void *client, ulong hash, int is_ctrl);
extern void  o9_ledger_update(void *client, ulong id, int delta);
extern long  o9_ledger_value(void *client, ulong id);
extern void  o9_clunk(int fd);
extern void* obj9_msgSend(void *receiver, char *method, ulong selector, void *args);
extern vlong obj9_msgSendN(void *receiver, char *method, ulong selector, void *args, int nargs);
extern double obj9_msgSendDoubleN(void *receiver, char *method, ulong selector, void *args, int nargs);
extern int   obj9_msgSendObjectN(void *receiver, char *method, ulong selector, void *args, int nargs, void *out, uintptr outsiz);
extern int   obj9_msgSendStructN(void *receiver, char *method, ulong selector, void *args, int nargs, void *out, uintptr outsiz);
extern void  o9_reply_free(O9Reply *r);
extern vlong o9_double_pack(double d);
extern double o9_double_unpack(vlong v);
extern ulong o9_hash(char *s);
/* Append one structured event line to an append-only log at `path`.
 * Format: seq\tts_ms\torigin\ttype\tentity_kind\tentity_id[\tdetail]\n
 * seq is a per-process monotonic counter (one origin per grid process, so
 * per-process == per-origin); ts_ms is nsec()/1e6. Atomic append via OAPPEND
 * + a single write, so concurrent workers/nodes never corrupt each other's
 * lines. If `detail` is nil/empty no detail column is written. */
extern void  o9_append_event(const char *path, const char *origin,
                             const char *type, const char *entity_kind,
                             const char *entity_id, const char *detail);
/* Read an integer value for `key` from a key\tvalue tab file at `path`.
 * Returns `def` if the file or key is absent or unparseable. */
extern long  o9_kv_int(const char *path, const char *key, long def);
extern int   o9_has_suffix(const char *name, const char *suffix);
extern long  o9_count_dir(const char *path, int dirs_only, const char *suffix);
extern char* o9_read_file_c(const char *path, vlong *outlen, long max);
extern const char* o9_basename_c(const char *path);
extern void  o9_strip_repo_prefix(char *path, const char *repo);
extern int   o9_journal_split(char *line, char **fields, int nfields, char **detail);
extern int   o9_tsv_get_cols(const char *path, const char **names, char **outs, int *outsz, int nout);
extern int   o9_tsv_get_col(const char *path, const char *name, char *out, int outsz);
extern int   o9_equiv_ledger_lookup(const char *path, const char *source, const char *mutant, char *reason, int rsz);
extern int   o9_c_lexical_whitespace_equiv(const char *source_path, const char *mutant_path);
extern int   o9_equiv_candidate_reason(const char *source_path, const char *mutant_path, char *reason, int rsz);
/* Per-proc last-call error for `try` (procdata-backed; each object proc
 * has its own — see o9_runtime.c). NOT a global: parallel actors. */
extern void  o9_set_call_err(char *e);
extern char* o9_get_call_err(void);
extern void  o9_actor_enter(void *dispatch_chan, char *oid);
extern void  o9_dag_actor_exit(void *actor_chan);
extern int   o9_dag_dump(char *buf, int nbuf);
extern int   o9_dag_waiting_for(void *caller_chan, char *callee_out, int ncallee, char *method_out, int nmeth);
extern int   o9_proc_dead(int pid);
extern vlong o9_registry_get_gen(char *oid);
extern void  o9_set_current_user(char *user);
extern void  o9_set_current_request(char *user, int blessed);
extern char* o9_current_user_c(void);
extern O9String* o9_current_user(void);
extern int   o9_current_user_is(O9String *user);
extern int   o9_current_user_blessed(void);

/* O9String — immutable language-level string.
 *
 * Source-level `string` lowers to O9String*.  The backing data is kept
 * NUL-terminated for Plan 9 C interop, but len is authoritative.
 */
struct O9String {
    char *data;
    vlong len;
    long ref;
};

extern O9String* o9_string_new(char *data, vlong len);
extern O9String* o9_string_literal(char *data, vlong len);
extern O9String* o9_string_from_c(char *s);
extern O9String* o9_string_take(char *s);
extern O9String* o9_string_retain(O9String *s);
extern void      o9_string_release(O9String *s);
extern char*     o9_string_data(O9String *s);
extern vlong     o9_string_len(O9String *s);
extern char*     o9_string_cstr(O9String *s);
extern vlong     o9_string_indexof(O9String *s, O9String *needle);
extern vlong     o9_string_startswith(O9String *s, O9String *prefix);
extern vlong     o9_string_endswith(O9String *s, O9String *suffix);
extern O9String* o9_string_slice(O9String *s, vlong start, vlong count);
extern O9String* o9_string_trim(O9String *s);
extern O9String* o9_string_lower(O9String *s);
extern O9String* o9_string_upper(O9String *s);

/* Array operations — line-based dynamic arrays (one vlong per line) */
extern vlong  o9_array_get(char *data, vlong idx);
extern void   o9_array_set(char **data, vlong idx, vlong val);
extern vlong  o9_array_len(char *data);

/* Slice — lightweight Tier 1 dynamic array */
typedef struct O9Slice O9Slice;
struct O9Slice {
    void *data;
    vlong len;
    vlong cap;
    int elemsize;
};

extern void   o9_slice_init(O9Slice *s, int elemsize);
extern void   o9_slice_append(O9Slice *s, void *val);
extern void*  o9_slice_get(O9Slice *s, vlong idx);
extern void   o9_slice_set(O9Slice *s, vlong idx, void *val);
extern void   o9_slice_setgrow(O9Slice *s, vlong idx, void *val);
extern void   o9_slice_free(O9Slice *s);

/* O9DataStack — scope-bound / per-actor linear bump stack.
 * Inspired by Goose (Wouter van Oortmerssen).
 * Features:
 *   - O(1) scope unwinding (mark/reset)
 *   - Zero heap allocation (no malloc/free during turns)
 *   - "One-resizable-at-the-top": elements never relocate, pointers stay stable
 */
typedef struct O9DataStack O9DataStack;
struct O9DataStack {
    char *base;
    char *top;
    char *limit;
    int is_growing;
    void *grow_head;
};

extern O9DataStack* o9_datastack_create(uintptr capacity);
extern void         o9_datastack_destroy(O9DataStack *ds);
extern void*        o9_datastack_mark(O9DataStack *ds);
extern void         o9_datastack_reset(O9DataStack *ds, void *mark);
extern void*        o9_datastack_alloc(O9DataStack *ds, uintptr size, uintptr align);
extern O9String*    o9_datastack_string(O9DataStack *ds, const char *data, vlong len);
extern void         o9_datastack_slice_begin(O9DataStack *ds, O9Slice *s, int elemsize);
extern void*        o9_datastack_slice_push(O9DataStack *ds, O9Slice *s, const void *elem);
extern void         o9_datastack_slice_end(O9DataStack *ds, O9Slice *s);
extern O9DataStack* o9_current_datastack(void);

/* O9DataFrame — isolated mutable scratchpad for C interop (the "C sandwich").
 *
 * Guarantees:
 *   - Immutable o9 objects outside the frame cannot be corrupted.
 *   - C has a fast, mutable scratch arena without using libc malloc/free.
 *   - Sealing the return value compacts away all intermediate scratch memory.
 *   - Zero leaks on early returns or errors.
 */
typedef struct O9DataFrame O9DataFrame;
struct O9DataFrame {
    O9DataStack *ds;
    char *mark;
    int sealed;
};

extern void       o9_frame_enter(O9DataFrame *f, O9DataStack *ds);
extern void       o9_frame_exit(O9DataFrame *f);
extern void*      o9_frame_alloc(O9DataFrame *f, uintptr size, uintptr align);
extern char*      o9_frame_scratch_str(O9DataFrame *f, O9String *s);
extern O9String*  o9_frame_seal_string(O9DataFrame *f, const char *data, vlong len);



/* Generic CSP channel payload.  The compiler owns typechecking; this
 * envelope only moves bytes and releases abandoned owned payloads. */
typedef struct O9ChanMsg O9ChanMsg;
struct O9ChanMsg {
    int n;
    int taken;
    void (*drop)(void*);
    uchar data[1];
};

extern O9ChanMsg* o9_chan_pack(void *src, int n);
extern O9ChanMsg* o9_chan_pack_string(O9String *s);
extern O9ChanMsg* o9_chan_pack_slice(O9Slice *s);
extern int        o9_chan_take(O9ChanMsg *m, void *dst, int n);
extern void       o9_chan_free(O9ChanMsg *m);

/* Dict operations — chained hash table.  Dict<K,V> stores typed key/value
 * bytes; string cells are retained by value so string keys compare by
 * contents rather than O9String* address. */
enum {
	O9DICT_RAW,
	O9DICT_STRING,
	O9DICT_CSTR,
	O9DICT_INT,
	O9DICT_DOUBLE
};

typedef struct O9DictEntry {
	void *key;
	void *val;
	struct O9DictEntry *next;
} O9DictEntry;

typedef struct {
	O9DictEntry *buckets[64];
	int keysz;
	int valsz;
	int keykind;
	int valkind;
} O9Dict;

extern void*  o9_dict_get(O9Dict *d, char *key);
extern void   o9_dict_set(O9Dict *d, char *key, void *val);
extern int    o9_dict_has(O9Dict *d, char *key);
extern void*  o9_dict_gets(O9Dict *d, O9String *key);
extern void   o9_dict_sets(O9Dict *d, O9String *key, void *val);
extern int    o9_dict_hass(O9Dict *d, O9String *key);
extern void*  o9_dict_getp(O9Dict *d, void *key);
extern int    o9_dict_getv(O9Dict *d, void *key, void *out);
extern void   o9_dict_setv(O9Dict *d, void *key, void *val);
extern int    o9_dict_hask(O9Dict *d, void *key);
extern void*  o9_dict_getsk(O9Dict *d, O9String *key);
extern void*  o9_dict_geti(O9Dict *d, vlong key);
extern int    o9_dict_hasi(O9Dict *d, vlong key);
extern void*  o9_dict_getd(O9Dict *d, double key);
extern int    o9_dict_hasd(O9Dict *d, double key);
extern char*  o9_dict_serialize(O9Dict *d);
extern void   o9_dict_deserialize(O9Dict *d, char *buf);
extern void   o9_dict_init(O9Dict *d);
extern void   o9_dict_init_typed(O9Dict *d, int keysz, int valsz, int keykind, int valkind);
extern void   o9_dict_free(O9Dict *d);

/* Object ledger backed by a private in-memory libtab.
 *
 * The ledger stores stable object identity and location metadata.  The
 * address column is an in-process cache hint, not portable authority; pair it
 * with the generation column before trusting a local pointer.  Persistence is
 * debug-only: generated apps expose sanitized read-only views, not the backing
 * table as a writable file.
 */
typedef struct O9ObjectStore O9ObjectStore;

extern O9ObjectStore* o9_object_store_create(char *path);
extern O9ObjectStore* o9_object_store_create_path(char *root, char *app);
extern void           o9_object_store_close(O9ObjectStore *s);
extern int            o9_object_record(O9ObjectStore *s, char *oid, char *typename,
                           char *class, char *state, char *value, void *addr,
                           vlong gen, char *ns, char *path, char *dial,
                           char *locality, char *owner, char *flags);
extern int            o9_object_register_local(O9ObjectStore *s, char *oid,
                           char *typename, char *class, void *addr,
                           char *ns, char *path);
extern int            o9_object_set_value(O9ObjectStore *s, char *oid, char *value);
extern int            o9_object_set_state(O9ObjectStore *s, char *oid, char *state);
extern char*          o9_object_get(O9ObjectStore *s, char *oid, char *col);
extern int            o9_object_store_serialize(O9ObjectStore *s, char *out, int nout);
extern void*          o9_object_addr(O9ObjectStore *s, char *oid, vlong gen);
extern vlong          o9_object_generation(O9ObjectStore *s, char *oid);

/* Registry actor — live handle table, single-writer via CSP.
 * oid is the universal identity; chan/addr are the in-process fast form,
 * valid only while gen matches. */
typedef struct O9Handle O9Handle;
struct O9Handle {
    char oid[64];
    char class[64];
    void *chan;      /* Channel* dispatch */
    void *addr;      /* Internal* */
    vlong gen;
};

extern int  o9_registry_start(void);
extern int  o9_registry_register(char *oid, char *class, void *chan, void *addr);
extern int  o9_registry_lookup(char *oid, O9Handle *out);
extern int  o9_registry_unregister(char *oid);
extern int  o9_lookup_client(void *client, O9String *oid, int size);
extern O9String* o9_send(void *client, O9String *line);	/* local object handles only */
extern int  o9_selftest_9p_rpc_split(void);

/* Namespace assembly: recipe mirroring + object binds */
extern void o9_ns_recipe(char *root, char *app, char *line);
extern int  o9_ns_bind_obj(char *mount, char *root, char *inst);

/* Crypto stdlib — full practical monocypher surface: attestation
 * (Monocypher EdDSA-BLAKE2b sign/verify, BLAKE2b hash/mac) plus confidentiality
 * (XChaCha20-Poly1305 encrypt/decrypt, X25519 exchange).  Every
 * boundary value is lowercase hex — an encrypted value is still one
 * cat-able string, only its content is sealed. */
extern int  o9_randbytes(uchar *buf, int n);
extern int  o9_crypto_keypair(char *pub, char *sec);
extern int  o9_crypto_sign(char *sechex, uchar *msg, long nmsg, char *sig);
extern int  o9_crypto_verify(char *pubhex, uchar *msg, long nmsg, char *sighex);
extern int  o9_crypto_hash(uchar *msg, long nmsg, char *out);
/* Language builtins over the above: O9String in, O9String out. */
extern O9String* o9_keygen(void);
extern O9String* o9_pubkey(O9String *sec);
extern O9String* o9_sign(O9String *sec, O9String *msg);
extern vlong     o9_verify(O9String *pub, O9String *msg, O9String *sig);
extern O9String* o9_digest(O9String *msg);

/* Hypercore feed + Tabula drive */
extern vlong     o9_hc_create(O9String *dir);
extern vlong     o9_hc_create_seed(O9String *dir, O9String *seedhex);
extern vlong     o9_hc_create_enc(O9String *dir);
extern vlong     o9_hc_create_manifest(O9String *dir, O9String *seeds,
		vlong quorum, vlong allowPatch);
extern O9String* o9_hc_capability(O9String *dir);
extern O9String* o9_hc_encryptionkey(O9String *dir);
extern vlong     o9_hc_open_verify(O9String *dir);
extern vlong     o9_hc_append(O9String *dir, O9String *data);
extern O9String* o9_hc_get(O9String *dir, vlong index);
extern vlong     o9_hc_length(O9String *dir);
extern vlong     o9_hc_bytelen(O9String *dir);
extern O9String* o9_hc_leafhash(O9String *data);
extern vlong     o9_hc_blocklen(O9String *dir, vlong index);
extern O9String* o9_hc_blockhash(O9String *dir, vlong index);
extern O9String* o9_hc_key(O9String *dir);
extern O9String* o9_hc_discovery(O9String *dir);
extern O9String* o9_hc_root(O9String *dir);
extern O9String* o9_hc_signature(O9String *dir);
extern vlong     o9_hc_verify(O9String *dir);
extern vlong     o9_hc_truncate(O9String *dir, vlong length);
extern O9String* o9_hc_partial_sign(O9String *dir, vlong from);
extern O9String* o9_hc_proof(O9String *dir, vlong index);
extern vlong     o9_hc_verifyproof(O9String *key, O9String *proof);
extern O9String* o9_hc_discovery_from_key(O9String *keyhex);
extern vlong     o9_hc_drive_add(O9String *feeddir, O9String *manifest, O9String *path, O9String *content);
extern vlong     o9_hc_drive_put(O9String *metadir, O9String *blobdir, O9String *path, O9String *content);
extern O9String* o9_hc_drive_read(O9String *feeddir, O9String *manifest, O9String *path);
extern vlong     o9_hc_drive_count(O9String *feeddir, O9String *manifest);
extern O9String* o9_hc_drive_entry(O9String *feeddir, O9String *manifest, vlong index, O9String *field);
extern vlong     o9_hc_drive_entryint(O9String *feeddir, O9String *manifest, vlong index, O9String *field);
extern O9String* o9_hc_drive_manifest(O9String *feeddir, O9String *manifest);
extern O9String* o9_mac(O9String *key, O9String *msg);
extern O9String* o9_passkey(O9String *pass, O9String *salt);
extern O9String* o9_encrypt(O9String *key, O9String *msg);
extern O9String* o9_hashx(O9String *msg, vlong outlen);
extern O9String* o9_hmac(O9String *key, O9String *msg);
extern O9String* o9_md5(O9String *msg);
extern O9String* o9_chacha(O9String *key, O9String *nonce, vlong counter, O9String *msg);
extern O9String* o9_poly1305(O9String *key, O9String *msg);
extern O9String* o9_edexchange(O9String *sechex, O9String *pubhex);
extern O9String* o9_edpub(O9String *seedhex);
extern vlong o9_nz_init(O9String *seedhex, vlong initiator, O9String *remotepub);
extern vlong o9_nz_ephemeral(vlong h, O9String *seedhex);
extern O9String* o9_nz_write_handshake(vlong h);
extern vlong o9_nz_read_handshake(vlong h, O9String *frame);
extern O9String* o9_nz_write_id(vlong h);
extern vlong o9_nz_read_id(vlong h, O9String *frame);
extern O9String* o9_nz_hash(vlong h);
extern O9String* o9_nz_txid(vlong h);
extern O9String* o9_nz_rxid(vlong h);
extern O9String* o9_nz_send(vlong h, O9String *datahex);
extern O9String* o9_nz_recv(vlong h, O9String *framehex);
extern O9String* o9_nz_ns(vlong which);
extern O9String* o9_nz_sid(O9String *hashhex, vlong initiator);
extern vlong o9_nz_free(vlong h);
extern vlong o9_hx_dial(O9String *addr, O9String *keyhex);
extern vlong o9_hx_dialversion(O9String *addr, O9String *keyhex, vlong version);
extern O9String* o9_hx_read(vlong h, O9String *path);
extern O9String* o9_hx_list(vlong h, O9String *path);
extern O9String* o9_hx_err(vlong h);
extern vlong o9_hx_close(vlong h);
extern vlong o9_hx_swarm(O9String *keyhex);
extern vlong o9_hx_swarmat(O9String *keyhex, vlong first);
extern vlong o9_hx_swarmversion(O9String *keyhex, vlong version);
extern vlong o9_hx_swarmpump(vlong h);
extern O9String* o9_hx_swarmread(vlong h, O9String *path);
extern O9String* o9_hx_swarmlist(vlong h, O9String *path);
extern O9String* o9_hx_swarmstat(vlong h, O9String *path);
extern O9String* o9_hx_swarmrange(vlong h, O9String *path, vlong off, vlong len);
extern O9String* o9_hx_swarmpar(vlong h, O9String *path, vlong off, vlong len, vlong chunk);
extern vlong o9_hc_publish(O9String *srcdir, O9String *srcman,
	O9String *metadir, O9String *blobdir, O9String *mseed, O9String *bseed);
extern vlong o9_hc_publish_enc(O9String *srcdir, O9String *srcman,
	O9String *metadir, O9String *blobdir, O9String *mseed, O9String *bseed,
	O9String *ekey);
extern vlong o9_hc_publish_manifest(O9String *srcdir, O9String *srcman,
	O9String *metadir, O9String *blobdir, O9String *seeds, vlong quorum,
	vlong allowPatch);
extern vlong o9_hc_publish_manifest_enc(O9String *srcdir, O9String *srcman,
	O9String *metadir, O9String *blobdir, O9String *seeds, vlong quorum,
	vlong allowPatch, O9String *ekey);
extern vlong o9_hx_seedserve(O9String *dir, O9String *addr);
extern vlong o9_hx_seeddrive(O9String *metadir, O9String *blobdir, O9String *addr);
extern vlong o9_hx_seednet(O9String *metadir, O9String *blobdir);
extern O9String* o9_hx_seedaddr(vlong h);
extern O9String* o9_hx_seederr(void);
extern vlong o9_hx_seedclose(vlong h);
extern vlong o9_hx_feed(O9String *addr, O9String *keyhex);
extern vlong o9_hx_feedlen(vlong h);
extern O9String* o9_hx_feedblock(vlong h, vlong index);
extern O9String* o9_hx_feederr(vlong h);
extern vlong o9_hx_feedclose(vlong h);
extern vlong o9_hc_publish(O9String *srcdir, O9String *srcman,
	O9String *metadir, O9String *blobdir, O9String *mseed, O9String *bseed);
extern vlong o9_hc_publish_enc(O9String *srcdir, O9String *srcman,
	O9String *metadir, O9String *blobdir, O9String *mseed, O9String *bseed,
	O9String *ekey);
extern vlong o9_hc_publish_manifest(O9String *srcdir, O9String *srcman,
	O9String *metadir, O9String *blobdir, O9String *seeds, vlong quorum,
	vlong allowPatch);
extern vlong o9_hc_publish_manifest_enc(O9String *srcdir, O9String *srcman,
	O9String *metadir, O9String *blobdir, O9String *seeds, vlong quorum,
	vlong allowPatch, O9String *ekey);
extern vlong o9_hx_seedserve(O9String *dir, O9String *addr);
extern vlong o9_hx_seeddrive(O9String *metadir, O9String *blobdir, O9String *addr);
extern vlong o9_hx_seednet(O9String *metadir, O9String *blobdir);
extern O9String* o9_hx_seedaddr(vlong h);
extern O9String* o9_hx_seederr(void);
extern vlong o9_hx_seedclose(vlong h);
extern vlong o9_hx_feed(O9String *addr, O9String *keyhex);
extern vlong o9_hx_feedlen(vlong h);
extern O9String* o9_hx_feedblock(vlong h, vlong index);
extern O9String* o9_hx_feederr(vlong h);
extern vlong o9_hx_feedclose(vlong h);
extern O9String* o9_hx_stat(vlong h, O9String *path);
extern O9String* o9_hx_range(vlong h, O9String *path, vlong off, vlong len);
extern O9String* o9_hx_swarmerr(vlong h);
extern vlong o9_hx_swarmclose(vlong h);
extern O9String* o9_edkeygen(void);
extern O9String* o9_edsign(O9String *seedhex, O9String *msg);
extern vlong o9_edverify(O9String *pubhex, O9String *msg, O9String *sighex);
extern O9String* o9_decrypt(O9String *key, O9String *blob);
extern O9String* o9_xpubkey(O9String *sec);
extern O9String* o9_exchange(O9String *sec, O9String *pub);

/* Text/Fs/IO builtins (len/cmp/cat/readfile/writefile/readline) */
extern vlong     o9_str_len(O9String *s);
extern vlong     o9_str_cmp(O9String *a, O9String *b);
extern O9String* o9_str_cat(O9String *a, O9String *b);
extern O9String* o9_str_chr(vlong c);
extern O9String* o9_string_slice(O9String *s, vlong start, vlong count);
extern O9String* o9_readfile(O9String *path);
extern vlong     o9_writefile(O9String *path, O9String *s);
extern vlong     o9_appendfile(O9String *path, O9String *s);
extern vlong     o9_fileexists(O9String *path);
extern vlong     o9_filesize(O9String *path);
extern vlong     o9_isdir(O9String *path);
extern vlong     o9_mkdir(O9String *path);
extern vlong     o9_removefile(O9String *path);
extern O9String* o9_getenv(O9String *name);
extern vlong     o9_setenv(O9String *name, O9String *value);
extern vlong     o9_unsetenv(O9String *name);
extern vlong     o9_getpid(void);
extern O9String* o9_getuser(void);
extern O9String* o9_cwd(void);
extern vlong     o9_chdir(O9String *path);
extern O9String* o9_intstr(vlong n);
extern vlong     o9_intvalue(O9String *s, vlong def);
extern void      o9_sleepms(vlong ms);
extern vlong     o9_sync_mutex_new(void);
extern vlong     o9_sync_mutex_lock(vlong h);
extern vlong     o9_sync_mutex_unlock(vlong h);
extern vlong     o9_sync_mutex_free(vlong h);
extern vlong     o9_sync_wg_new(void);
extern vlong     o9_sync_wg_add(vlong h, vlong delta);
extern vlong     o9_sync_wg_done(vlong h);
extern vlong     o9_sync_wg_wait(vlong h);
extern vlong     o9_sync_wg_free(vlong h);
extern vlong     o9_sync_sem_new(vlong count);
extern vlong     o9_sync_sem_acquire(vlong h);
extern vlong     o9_sync_sem_release(vlong h);
extern vlong     o9_sync_sem_free(vlong h);
extern O9String* o9_readline(void);
extern void   o9_serve(void);	/* block forever, yielding, so the app keeps serving */

/* Process argv snapshot. Generated threadmain calls o9_process_set_args
 * before user main so stdlib/process.o9 can expose argc/arg safely. */
extern void      o9_process_set_args(int argc, char **argv);
extern vlong     o9_process_argc(void);
extern O9String* o9_process_arg(vlong index);

/* Method table backed by a private in-memory libtab — dispatch source of truth.
 *
 * One store per process; class servers register their methods (including
 * flattened inherited ones) at startup.  Identity columns can be exposed as
 * read-only status data; the thunk address is process-local and only trusted
 * while gen == getpid().
 */
typedef struct O9MethodStore O9MethodStore;

extern O9MethodStore* o9_method_store(void);
extern int            o9_method_store_init(char *root, char *app);
extern void           o9_method_store_close(void);
extern int            o9_method_register(char *class, char *method, ulong sel,
                           int argc, char *ret, char *sig, void *thunk);
extern void*          o9_method_thunk(char *class, ulong sel);
extern int            o9_method_serialize(char *class, char *buf, int nbuf);
extern int            o9_method_store_serialize(char *buf, int nbuf);

/* Class state ledger backed by libtab. */
typedef struct O9State O9State;

extern O9State* o9_state_create(char *classname, char *instname, char **cols, int ncols);
extern O9State* o9_state_create_path(char *root, char *classname, char *instname, char **cols, int ncols);
extern void     o9_state_close(O9State *s);
extern void     o9_state_set(O9State *s, char *col, char *value);
extern void     o9_state_set_int(O9State *s, char *col, vlong value);
extern char*    o9_state_get(O9State *s, char *col);
extern vlong    o9_state_get_int(O9State *s, char *col);
extern int      o9_state_flush(O9State *s, char *path);	/* explicit persist to disk */
extern int      o9_state_serialize(O9State *s, char *out, int nout);	/* debug: dump live tab */

/* Tabula — the language-level data-envelope type, over libtab. Text in/out. */
typedef struct O9Tabula O9Tabula;
extern O9Tabula* o9_tab_new(O9String *name, O9String *cols);	/* cols = "a,b,c" */
extern O9Tabula* o9_tab_open(O9String *path);
extern O9Tabula* o9_tab_open_remote(O9String *addr, O9String *name, int distance);
extern int       o9_tab_push_remote(O9String *addr, O9String *name, O9Tabula *t, int distance);
extern O9String* o9_tab_schema(O9Tabula *t);
extern int       o9_tab_has(O9Tabula *t, O9String *col);
extern int       o9_tab_add(O9Tabula *t, O9String *key);	/* append entry, becomes current */
extern int       o9_tab_write(O9Tabula *t, O9String *id, O9String *col, O9String *val);
extern int       o9_tab_remove(O9Tabula *t, O9String *id);
extern int       o9_tab_set(O9Tabula *t, O9String *col, O9String *val);
extern O9String* o9_tab_get(O9Tabula *t, O9String *col);
extern O9String* o9_tab_value(O9Tabula *t, O9String *id, O9String *col);
extern int       o9_tab_first(O9Tabula *t);	/* start iteration; 1 if an entry */
extern int       o9_tab_next(O9Tabula *t);	/* advance; 1 if an entry, 0 at end */
extern O9String* o9_tab_read(O9Tabula *t);	/* whole tab as text */
extern O9String* o9_tab_serialize(O9Tabula *t);	/* whole tab as text */
extern O9Tabula* o9_tab_query(O9Tabula *t, O9String *col, O9String *val);
extern int       o9_tab_flush(O9Tabula *t);
extern int       o9_tab_sync(O9Tabula *t);
extern int       o9_tab_push(O9Tabula *t);
extern void      o9_tab_close(O9Tabula *t);

/* MountTable - trusted local interpreter for schema=mounts Tabulae. */
typedef struct O9MountTable O9MountTable;
extern O9MountTable* o9_mount_table_new(O9String *path);
extern int           o9_mount_table_allow_root(O9MountTable *m, O9String *root);
extern int           o9_mount_table_dir(O9MountTable *m, O9String *new, vlong mode);
extern int           o9_mount_table_bind(O9MountTable *m, O9String *old, O9String *new, vlong flag);
extern int           o9_mount_table_mountsrv(O9MountTable *m, O9String *fdsrc, O9String *old, vlong flag, O9String *aname);
extern int           o9_mount_table_mountnet(O9MountTable *m, O9String *addr, O9String *old, vlong flag, O9String *aname);
extern int           o9_mount_table_mountnear(O9MountTable *m, O9String *fdsrc, O9String *old, vlong flag, O9String *aname);
extern int           o9_mount_table_mountfar(O9MountTable *m, O9String *addr, O9String *old, vlong flag, O9String *aname);
extern int           o9_mount_table_view(O9MountTable *m, O9String *target, O9String *sourceid, vlong mode);
extern int           o9_mount_table_unmount(O9MountTable *m, O9String *target);
extern O9String*     o9_mount_table_schema(O9MountTable *m);
extern int           o9_mount_table_has(O9MountTable *m, O9String *col);
extern O9String*     o9_mount_table_get(O9MountTable *m, O9String *col);
extern int           o9_mount_table_first(O9MountTable *m);
extern int           o9_mount_table_next(O9MountTable *m);
extern O9String*     o9_mount_table_read(O9MountTable *m);
extern O9String*     o9_mount_table_serialize(O9MountTable *m);
extern O9Tabula*     o9_mount_table_query(O9MountTable *m, O9String *col, O9String *val);
extern int           o9_mount_table_flush(O9MountTable *m);
extern int           o9_mount_table_validate(O9MountTable *m);
extern int           o9_mount_table_apply(O9MountTable *m);
extern void          o9_mount_table_close(O9MountTable *m);

/* Actor-owned view trees. Paths are relative to the empty tree root. */
typedef struct O9FileTree O9FileTree;
typedef struct O9FTEntry O9FTEntry;
enum { O9FT_DIR = 1, O9FT_TEXT = 2, O9FT_LIVE = 3 };
extern O9FileTree* o9_filetree_new(void);
extern int o9_filetree_dir(O9FileTree *t, O9String *path);
extern int o9_filetree_text(O9FileTree *t, O9String *path, O9String *data, vlong writable);
extern int o9_filetree_live(O9FileTree *t, O9String *path, vlong writable);
extern int o9_filetree_remove(O9FileTree *t, O9String *path);
extern int o9_filetree_register(O9FileTree *t, O9String *id);
extern int o9_filetree_apply(O9FileTree *t, O9MountTable *m);
extern void o9_filetree_close(O9FileTree *t);
extern int o9_filetree_destroy(O9FileTree *t);
extern O9FTEntry* o9_filetree_root(O9FileTree *t);
extern O9FTEntry* o9_filetree_lookup(O9FileTree *t, O9FTEntry *parent, char *name);
extern int o9_filetree_kind(O9FTEntry *e);
extern int o9_filetree_writable(O9FTEntry *e);
extern uvlong o9_filetree_id(O9FTEntry *e);
extern char* o9_filetree_name(O9FTEntry *e);
extern O9FTEntry* o9_filetree_parent(O9FTEntry *e);
extern O9FileTree* o9_filetree_entry_tree(O9FTEntry *e);
extern O9String* o9_filetree_data(O9FileTree *t, O9FTEntry *e);
extern int o9_filetree_entries(O9FileTree *t, O9FTEntry *dir, O9FTEntry ***out);
extern int o9_filetree_alive(O9FileTree *t);
extern void* o9_filetree_owner(O9FileTree *t);
extern void o9_filetree_revoke(O9FileTree *t);
extern void* o9_actor_channel(void);
typedef struct O9FTMountSpec O9FTMountSpec;
struct O9FTMountSpec { char *target; char *source; int mode; int unmount; };
extern int o9_filetree_apply_specs(O9FileTree *t, O9FTMountSpec *spec, int n);

/* lib9p adapter used by generated app facades. */
typedef struct Fid Fid;
typedef struct Req Req;
typedef struct Tree Tree;
typedef struct File File;
extern void o9_view_setup(Tree *root);
extern void o9_view_set_fixed_guard(int (*guard)(Fid*, File*, uvlong, uvlong*));
extern void o9_view_set_session_mode(int enabled);
extern int o9_view_session_start(Req *r, File *dir);
extern void o9_view_session_close(File *dir);
extern int o9_view_authorize(Req *r);
extern int o9_view_register_controller(void *object);
extern int o9_view_close(Req *r);
extern void o9_view_set_close_notify(int enabled);
extern int o9_view_dispatch_busy(void);
extern int o9_view_attach(Req *r);
extern char* o9_view_clone(Fid *fid, Fid *newfid);
extern char* o9_view_walk1(Fid *fid, char *name, Qid *qid);
extern void* o9_view_enter_fixed(Fid *f);
extern void o9_view_leave_fixed(Fid *f, void *context);
extern File* o9_view_request_file(Req *r);
extern int o9_view_open(Req *r);
extern int o9_view_read(Req *r);
extern int o9_view_write(Req *r);
extern void o9_view_destroyfid(Fid *f);
extern void o9_view_remove(Req *r);
extern void o9_view_stat(Req *r);

/* Task<T> — a one-shot spawn join handle (channel-backed; the numbered
 * channel is internal). spawn returns it; t.await() joins. */
typedef struct O9Task O9Task;
extern O9Task*   o9_task_new(int id);
extern void*     o9_task_chan(O9Task *t);	/* internal: the done Channel* (as void*) */
extern vlong     o9_task_await(O9Task *t);	/* block; value, or per-proc err + 0 */
extern double    o9_task_await_double(O9Task *t);
extern vlong     o9_task_take(O9Task *t);	/* await once and release the task */
extern double    o9_task_take_double(O9Task *t);
extern void      o9_task_close(O9Task *t);
extern void      o9_msg_reply(O9Msg *msg, O9Reply *r);	/* reply, completing a spawn task */
extern int       o9_pending_register(int tid, void *replyc, void *dispatch_chan,
                                     void *inst, int one_shot, void *task, void *sync);
extern void      o9_proc_ctx_clear(void);	/* generated thread teardown */

/* Vault - encrypted storage and isolated memory arena. */
typedef struct O9KeySlot O9KeySlot;
struct O9KeySlot {
	char	name[64];
	uchar	nonce[24];
	uchar	mac[16];
	uchar	*ct;
	long	nct;
	int	used;
};

enum {
	O9ArenaMaxSlots = 64,
};

typedef struct O9KeyArena O9KeyArena;
struct O9KeyArena {
	uchar		key[32];
	char		salt[128];
	int		has_salt;
	int		valid;
	O9KeySlot	slots[O9ArenaMaxSlots];
	int		nslots;
};

typedef struct O9Vault O9Vault;
struct O9Vault {
	O9KeyArena	*arena;
};

extern O9String*  o9_salt(void);
extern O9Vault*   o9_vault_new(void);
extern O9Vault*   o9_vault_new_key(O9String *keyhex);
extern O9Vault*   o9_vault_new_pass(O9String *pass, O9String *salt);
extern vlong      o9_vault_valid(O9Vault *v);
extern O9String*  o9_vault_salt(O9Vault *v);
extern O9String*  o9_vault_seal(O9Vault *v, O9String *msg);
extern O9String*  o9_vault_open(O9Vault *v, O9String *blob);
extern vlong      o9_vault_seal_file(O9Vault *v, O9String *path, O9String *data);
extern O9String*  o9_vault_open_file(O9Vault *v, O9String *path);
extern vlong      o9_vault_seal_tab(O9Vault *v, O9String *path, O9Tabula *t);
extern O9Tabula*  o9_vault_open_tab(O9Vault *v, O9String *path);
extern vlong      o9_vault_put(O9Vault *v, O9String *name, O9String *plaintext);
extern O9String*  o9_vault_get(O9Vault *v, O9String *name);
extern vlong      o9_vault_has(O9Vault *v, O9String *name);
extern vlong      o9_vault_drop(O9Vault *v, O9String *name);
extern void       o9_vault_wipe(O9Vault *v);
extern void       o9_vault_close(O9Vault *v);

/* Async 9P Router / Mini CSP Backplane (Duplex 9ring) */
#define O9_RING_SIZE	64
#define O9_RING_MASK	(O9_RING_SIZE - 1)

typedef struct O9Slot O9Slot;
typedef struct O9Slot O9RouterOp;
typedef struct O9Comp O9Comp;
typedef struct O9TRing O9TRing;
typedef struct O9RRing O9RRing;
typedef struct O9RingChannel O9RingChannel;

typedef void (*O9RouterCompleteFn)(O9RouterOp *op, O9Reply *reply);

struct O9Slot {
	void			*r;		/* Req *r from lib9p */
	u32int			handle;		/* Object table handle (FID: index + gen) */
	ulong			sel;		/* Method selector hash */
	u16int			tag;		/* Tag / request ID */
	u16int			flags;		/* Flags (1=blessed) */
	int			nargs;		/* Number of arguments */
	vlong			args[4];	/* Inline argument storage (0-4 args) */
	vlong			*extra_args;	/* Fallback for >4 args */
	char			caller[64];	/* Authenticated caller user */
	char			target_class[64]; /* Owning class namespace */
	char			target_oid[64];	/* Target actor instance name */
	void			*replyc;	/* Channel *replyc */
	void			*sync;		/* O9SyncWait* for the reply lifetime */
	O9RouterCompleteFn	complete;	/* Completion callback */
	void			*aux;		/* Context info */
};

struct O9Comp {
	u16int			tag;		/* Matches submission tag */
	u16int			status;		/* 0=success, >0=error */
	O9Reply			*reply;		/* Reply */
};

struct O9TRing {
	Lock			lk;		/* Producer spinlock */
	u32int			head;
	u32int			tail;
	O9Slot			slots[O9_RING_SIZE];
};

struct O9RRing {
	Lock			lk;
	u32int			head;
	u32int			tail;
	O9Comp			comps[O9_RING_SIZE];
};

struct O9RingChannel {
	O9TRing			t_ring;
	O9RRing			r_ring;
};

extern int  o9_tring_submit(O9TRing *ring, const O9Slot *slot);
extern int  o9_tring_consume(O9TRing *ring, O9Slot *out);
extern int  o9_tring_len(O9TRing *ring);
extern int  o9_rring_complete(O9RRing *ring, const O9Comp *comp);
extern int  o9_rring_poll(O9RRing *ring, O9Comp *out);

extern int  o9_router_submit(void *r, char *target_class, char *target_oid, void *target_inst,
	void *dispatch_chan, ulong sel, vlong *args, int nargs,
	char *caller, int blessed, O9RouterCompleteFn complete, void *aux);
extern void o9_router_unregister_actor(char *target_class, char *oid);
extern int  o9_router_dump(char *buf, int nbuf);

/* Host/UI latency probe hooks (monotonic nsec, process-local). */
extern void  o9_lat_begin(void);
extern vlong o9_lat_end(void);

/* lib9p compatibility.  9front exposes File.name/qid/length and Srv.authok
 * directly; plan9port keeps them in File.dir and has no authok/keyspec.
 * Generated code and the view facade use these accessors so the object
 * model can be built and tested on both. */
#ifdef O9_PLAN9PORT
#define o9_file_name(f)		((f)->dir.name)
#define o9_file_qid(f)		((f)->dir.qid)
#define o9_file_length(f)	((f)->dir.length)
#define o9_file_dir(f)		((f)->dir)
#define o9_file_incref(f)	incref(&(f)->ref)
#define o9_srv_authok(s)	(0)
#define o9_srv_set_keyspec(s, v)	((void)(s), (void)(v))
#else
#define o9_file_name(f)		((f)->name)
#define o9_file_qid(f)		((f)->qid)
#define o9_file_length(f)	((f)->length)
#define o9_file_dir(f)		((f)->Dir)
#define o9_file_incref(f)	incref(f)
#define o9_srv_authok(s)	((s)->authok)
#define o9_srv_set_keyspec(s, v)	((s)->keyspec = (v))
#endif

#endif
