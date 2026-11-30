#ifndef O9_HYPERCORE_H
#define O9_HYPERCORE_H


typedef struct HCNode HCNode;
struct HCNode {
	uvlong	index;
	uvlong	size;
	uchar	hash[32];
};

typedef struct HCMSigner HCMSigner;
struct HCMSigner {
	uchar	ns[32];
	uchar	pk[32];
	uchar	sk[64];
	int	hask;
};

typedef struct HCManifest HCManifest;
struct HCManifest {
	int	version;
	int	allowPatch;
	uvlong	quorum;
	int	nsigners;
	HCMSigner *signers;
};

enum { HCSigMax = 4096 };

typedef struct HCFeed HCFeed;
struct HCFeed {
	QLock	lk;		/* protects the arrays during hc_refresh */
	char	dir[512];
	uchar	key[32];
	uchar	seckey[64];
	uchar	discovery[32];
	uchar	enckey[32];	/* default-encryption capability, if enc */
	int	enc;
	int	haskey;		/* enckey is present (a blind copy has enc only) */
	uchar	treehash[32];
	uchar	signature[HCSigMax];
	int	siglen;
	HCManifest man;
	int	hasman;
	uvlong	length;
	uvlong	bytelen;
	uvlong	fork;
	int	writable;
	uvlong	*boff;
	uvlong	*blen;
	HCNode	*nodes;
	int	nnodes;
	int	mnodes;
	HCNode	*roots;
	int	nroots;
	int	mroots;
};

/* create/load/close */
int	hc_create(HCFeed **f, char *dir);
int	hc_create_seed(HCFeed **f, char *dir, uchar seed[32]);
int	hc_create_seed_enc(HCFeed **f, char *dir, uchar seed[32],
		uchar enckey[32]);
int	hc_create_enc(HCFeed **f, char *dir);
int	hc_create_manifest(HCFeed **f, char *dir, uchar **seeds, int nsigners,
		uvlong quorum, int allowPatch, uchar *enckey);
int	hc_create_manifest_full(HCFeed **f, char *dir, HCManifest *m,
		uchar **seeds, uchar *enckey);
int	hc_manifest_bytes_of(HCManifest *m, uchar *out, int max);
void	hc_manifest_hash_of(HCManifest *m, uchar out[32]);
void	hc_content_signer_ns(uchar out[32], uchar meta_key[32], uchar ns[32]);
int	hc_has_manifest(HCFeed *f);
int	hc_manifest_bytes(HCFeed *f, uchar *out, int max);
int	hc_sign_tree(HCFeed *f, uchar th[32], uvlong length, uvlong fork,
		uchar *out, int max, int *outlen);
/* A v1 partial (patch) signature: every available signer signs the new
 * tree and the blob carries the new node map for the verifier's upgrade. */
int	hc_sign_patch(HCFeed *f, uvlong from, uchar *out, int max, int *outlen);
int	hc_verify_patch(HCFeed *f, uchar *sig, int siglen, uvlong from);
int	hc_open(HCFeed **f, char *dir);
void	hc_close(HCFeed *f);

/* feed operations */
int	hc_append(HCFeed *f, uchar *data, uvlong n, uvlong *index);
int	hc_appendv(HCFeed *f, uchar **data, uvlong *len, int n, uvlong *index);
int	hc_get(HCFeed *f, uvlong index, uchar **data, uvlong *n);
/* Stored bytes: ciphertext (+8-byte blinded fork padding) on an encrypted
 * feed, plaintext otherwise.  This is what goes on the wire. */
int	hc_getraw(HCFeed *f, uvlong index, uchar **data, uvlong *n);
int	hc_getraw_nolock(HCFeed *f, uvlong index, uchar **data, uvlong *n);
void	hc_lock(HCFeed *f);
void	hc_unlock(HCFeed *f);
/* Reload an append-only feed after another writer commits.  Returns 1 if
 * the view changed, 0 if it did not, -1 on a bad/incomplete head. */
int	hc_refresh(HCFeed *f);
/* Truncate a writable feed to a prefix and bump its fork.  The new head is
 * signed after the prefix files are written.  Not crash-atomic across the
 * data/blocks/tree/head set; run it while no other writer is active. */
int	hc_truncate(HCFeed *f, uvlong length);
int	hc_blocklen(HCFeed *f, uvlong index, uvlong *n);
int	hc_blockhash(HCFeed *f, uvlong index, uchar out[32]);
int	hc_verify(HCFeed *f);

/* metadata (hex strings, caller frees) */
char*	hc_keyhex(HCFeed *f);
char*	hc_discoveryhex(HCFeed *f);
char*	hc_treehashhex(HCFeed *f);
char*	hc_signaturehex(HCFeed *f);

/* inclusion proof: returns a malloc'd text proof */
char*	hc_proof(HCFeed *f, uvlong index, int *err);
/* verify a proof against a hex public key; returns 1 valid, 0 invalid, -1 malformed */
int	hc_verifyproof(char *keyhex, char *proof);

#endif
