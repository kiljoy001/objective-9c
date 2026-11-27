#ifndef O9_HYPERCORE_H
#define O9_HYPERCORE_H


typedef struct HCNode HCNode;
struct HCNode {
	uvlong	index;
	uvlong	size;
	uchar	hash[32];
};

typedef struct HCFeed HCFeed;
struct HCFeed {
	char	dir[512];
	uchar	key[32];
	uchar	seckey[64];
	uchar	discovery[32];
	uchar	enckey[32];	/* default-encryption capability, if enc */
	int	enc;
	int	haskey;		/* enckey is present (a blind copy has enc only) */
	uchar	treehash[32];
	uchar	signature[64];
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
int	hc_open(HCFeed **f, char *dir);
void	hc_close(HCFeed *f);

/* feed operations */
int	hc_append(HCFeed *f, uchar *data, uvlong n, uvlong *index);
int	hc_get(HCFeed *f, uvlong index, uchar **data, uvlong *n);
/* Stored bytes: ciphertext (+8-byte blinded fork padding) on an encrypted
 * feed, plaintext otherwise.  This is what goes on the wire. */
int	hc_getraw(HCFeed *f, uvlong index, uchar **data, uvlong *n);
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
