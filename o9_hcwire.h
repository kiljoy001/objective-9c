#ifndef HYPER9_O9_HCWIRE_H
#define HYPER9_O9_HCWIRE_H

#include "o9_protomux.h"

enum {
	HXBlock = 1 << 0,
	HXHash = 1 << 1,
	HXSeek = 1 << 2,
	HXUpgrade = 1 << 3,
	HXManFlag = 1 << 4,
	HXPriority = 1 << 5,
};

typedef struct HXSigner HXSigner;
struct HXSigner {
	u8	ns[32];
	u8	pk[32];
};

typedef struct HXManifest HXManifest;
struct HXManifest {
	int	version;
	int	allowPatch;
	uvlong	quorum;
	int	nsigners;
	HXSigner	*signers;
};

typedef struct HXNode HXNode;
struct HXNode {
	uvlong	index;
	uvlong	size;
	u8	hash[32];
};

typedef struct HXSnap HXSnap;
struct HXSnap {
	uvlong	length;
	HXNode	*roots;
	int	nroots;
};

typedef struct HXCache HXCache;
struct HXCache {
	uvlong	index;
	u8	*data;
	int	len;
	uvlong	used;		/* LRU tick */
	int	gen;		/* store generation */
	int	pin;		/* a reader is using it */
	u8	root[32];	/* tree hash the block was verified against */
	uvlong	fork, length;
};

typedef struct HXPend HXPend;
struct HXPend {
	uvlong	id;
	uvlong	index;
};

typedef struct HXStore HXStore;

typedef struct HXCore HXCore;
struct HXCore {
	PM	*pm;
	PMChan	*chan;
	u8	key[32];
	u8	discovery[32];
	u8	hash[64];
	u8	hs[33];
	u8	enckey[32];
	int	enc;
	u8	*plain;
	int	plainlen;
	int	initiator;
	int	opened;
	int	requested;
	int	failed;
	int	dbg;
	uvlong	wantId;
	/* in-memory block store, shared by every connection to this feed */
	HXStore	*store;
	uvlong	pinnedIndex;
	int	haspinned;
	/* prefetch window */
	HXPend	*pend;
	int	npend, cpending, maxflight;
	uvlong	fetchIndex;
	int	(*pump)(void*);
	void	*pumpctx;
	uvlong	manId;
	int	manDone;
	HXManifest man;

	/* Merkle proof verification */
	int	verify;
	int	compat;
	int	remoteHasManifest;
	int	needupgrade;
	int	verifyfail;
	HXManifest *vman;
	int	ownvman;
	HXNode	*roots;
	int	nroots;
	HXSnap	snaps[8];
	int	nsnaps;
	uvlong	verLength;
	uvlong	verFork;
	uvlong	upgradeId;
	int	upgradeDone;
	int	upgradeFailed;
	uvlong	remoteFork;
	uvlong	remoteLength;
	uvlong	wantlen;	/* signed checkout length; 0 = live */
	uvlong	wantfork;	/* fork captured by the first checkout sync */
	int	checkoutPinned;
	char	err[160];
};

void	hx_setup(HXCore*, PM*, u8 *key, int initiator, u8 hash[64]);
void	hx_set_encryption(HXCore*, u8 *enckey);
/* Pin the view to a signed tree length.  Requests still carry block
 * indices; the server's historical upgrade supplies that tree's roots. */
void	hx_set_checkout(HXCore*, uvlong length);
/* Test hook: verify a v1 tree signature/blob against a manifest hash. */
int	hx_test_verify_th(HXManifest*, u8 th[32], uvlong length, uvlong fork,
		u8 *sig, int siglen);
void	hx_open(HXCore*);
void	hx_prefetch(HXCore*, uvlong first, int count);
void	hx_request_manifest(HXCore*);
int	hx_upgrade(HXCore*);
void	hx_verify_use(HXCore*, HXManifest*, int own);
void	hx_verify_compat(HXCore*);
int	hx_content_manifest(HXCore*, HXManifest*);
void	hx_manifest_key(u8 out[32], HXManifest*);
void	hx_content_key(HXCore*, u8 out[32]);
u8*	hx_fetch(HXCore*, uvlong index, int *len);
void	hx_free(HXCore*);
int	hx_onopen(void *ctx, PMChan*, u8 *hs, int hslen);
int	hx_onmsg(void *ctx, PMChan*, int type, u8 *buf, int len);

struct HCFeed;
int	hx_serve(int fd, struct HCFeed *feed, char *err, int errlen);
int	hx_serve_drive(int fd, struct HCFeed *meta, struct HCFeed *blob,
		char *err, int errlen);
int	hx_serve_udx(void *u, void *tx, void *rx, u8 hash[64],
		struct HCFeed **feeds, int nfeeds, int *stop, char *err, int errlen);

void*	hx_feeddial(char *addr, u8 *key, char *err, int errlen);
void*	hx_feeddial_enc(char *addr, u8 *key, u8 *enckey, char *err, int errlen);
void*	hx_feeddial_enc(char *addr, u8 *key, u8 *enckey, char *err, int errlen);
int	hx_feedblock(void*, uvlong index, u8 **data, int *len);
uvlong	hx_feedlen(void*);
void	hx_feedclose(void*);

#endif
