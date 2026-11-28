/* vendored from hyper9 hypercore.c: the hypercore sync protocol
 * (open handshake, request/data, manifest and Merkle verification).
 * Symbols are prefixed hx_/HX so they can live beside o9_hypercore.c. */
#include <u.h>
#include <libc.h>
#include "monocypher.h"
#include "tweetnacl_p9.h"
#include "o9_hcwire.h"
#include "o9_nstream.h"
#include "o9_udx9.h"
#include "o9_hypercore.h"

static int srvdbg(void);
static int srvpeaks(HCFeed*, uvlong, HCNode*, int);
static void manifest_hash(u8*, HXManifest*);

typedef struct Rd Rd;
struct Rd {
	u8	*p;
	int	n;
};

static int manifest_parse(Rd*, HXManifest*);

static int
ulen(uvlong n)
{
	if(n <= 0xfc)
		return 1;
	if(n <= 0xffff)
		return 3;
	if(n <= 0xffffffffULL)
		return 5;
	return 9;
}

static int
putuint(u8 *p, uvlong n)
{
	int i;

	if(n <= 0xfc){
		p[0] = n;
		return 1;
	}
	if(n <= 0xffff){
		p[0] = 0xfd;
		p[1] = n;
		p[2] = n >> 8;
		return 3;
	}
	if(n <= 0xffffffffULL){
		p[0] = 0xfe;
		for(i = 0; i < 4; i++)
			p[1+i] = n >> (8*i);
		return 5;
	}
	p[0] = 0xff;
	for(i = 0; i < 8; i++)
		p[1+i] = n >> (8*i);
	return 9;
}

static int
rdu(Rd *r, uvlong *v)
{
	uvlong x;
	int i, m;

	if(r->n < 1)
		return -1;
	if(r->p[0] <= 0xfc){
		*v = r->p[0];
		r->p++, r->n--;
		return 0;
	}
	if(r->p[0] == 0xfd){
		if(r->n < 3) return -1;
		*v = r->p[1] | r->p[2] << 8;
		m = 3;
	} else if(r->p[0] == 0xfe){
		if(r->n < 5) return -1;
		x = 0;
		for(i = 0; i < 4; i++)
			x |= (uvlong)r->p[1+i] << (8*i);
		*v = x;
		m = 5;
	} else {
		if(r->n < 9) return -1;
		x = 0;
		for(i = 0; i < 8; i++)
			x |= (uvlong)r->p[1+i] << (8*i);
		*v = x;
		m = 9;
	}
	r->p += m, r->n -= m;
	return 0;
}

static int
rdbuf(Rd *r, u8 **b, int *len)
{
	uvlong l;

	if(rdu(r, &l) < 0 || l > (uvlong)r->n)
		return -1;
	*b = r->p;
	*len = l;
	r->p += l, r->n -= l;
	return 0;
}

static void
namespace(u8 out[32], char *name, int i)
{
	u8 seed[32], buf[33];

	crypto_blake2b(seed, 32, (u8*)name, strlen(name));
	memmove(buf, seed, 32);
	buf[32] = i;
	crypto_blake2b(out, 32, buf, 33);
}

static void
capability(u8 out[32], int initiator, u8 *key, u8 hash[64])
{
	u8 ns[32], msg[64];

	namespace(ns, "hypercore", initiator ? 1 : 2);
	memmove(msg, ns, 32);
	memmove(msg + 32, key, 32);
	crypto_blake2b_keyed(out, 32, hash, 64, msg, 64);
}

static void
put64(u8 *p, uvlong v)
{
	int i;

	for(i = 0; i < 8; i++)
		p[i] = v >> (8*i);
}

static void
hx_feedkey(HXCore *h, u8 block[32])
{
	u8 ns[32];
	crypto_blake2b_ctx c;

	namespace(ns, "hypercore", 5);
	crypto_blake2b_init(&c, 32);
	crypto_blake2b_update(&c, ns, 32);
	crypto_blake2b_update(&c, h->key, 32);
	crypto_blake2b_update(&c, h->enckey, 32);
	crypto_blake2b_final(&c, block);
}

/*
 * Hypercore default encryption: the first eight bytes are the blinded fork
 * (used only as nonce material), the rest is XSalsa20 under a per-feed key.
 * The Merkle tree is over the stored (ciphertext) bytes, so this runs only
 * after verification.
 */
static u8*
hx_decrypt(HXCore *h, uvlong index, u8 *cipher, int len, int *outlen)
{
	u8 block[32], nonce[24], *plain;

	if(len < 8){
		snprint(h->err, sizeof h->err, "encrypted block is shorter than its padding");
		return nil;
	}
	hx_feedkey(h, block);
	memset(nonce, 0, sizeof nonce);
	put64(nonce, index);
	memmove(nonce + 8, cipher, 8);
	plain = mallocz(len - 8 + 1, 1);
	if(plain == nil)
		return nil;
	if(len > 8)
		crypto_stream_xor(plain, cipher + 8, len - 8, nonce, block);
	*outlen = len - 8;
	return plain;
}

static uvlong
twopow(int n)
{
	return (uvlong)1 << n;
}

static int
ftdepth(uvlong index)
{
	int d;
	uvlong x;

	d = 0;
	x = index + 1;
	while((x & 1) == 0){
		d++;
		x >>= 1;
	}
	return d;
}

static uvlong
ftoffset(uvlong index, int depth)
{
	if((index & 1) == 0)
		return index / 2;
	return ((index + 1) / twopow(depth) - 1) / 2;
}

static uvlong
ftindex(int depth, uvlong offset)
{
	return (1 + 2*offset) * twopow(depth) - 1;
}

static uvlong
ftsibling(uvlong index)
{
	int d;
	uvlong o;

	d = ftdepth(index);
	o = ftoffset(index, d);
	return ftindex(d, (o & 1) ? o - 1 : o + 1);
}

static uvlong
ftparent(uvlong index)
{
	int d;
	uvlong o;

	d = ftdepth(index);
	o = ftoffset(index, d);
	return ftindex(d + 1, o/2);
}

static int
fullroots(uvlong head, uvlong *out, int max)
{
	uvlong index, offset, factor;
	int n;

	index = head/2;
	offset = 0;
	factor = 1;
	n = 0;
	while(index){
		while(factor*2 <= index)
			factor *= 2;
		if(n < max)
			out[n++] = offset + factor - 1;
		offset += 2*factor;
		index -= factor;
		factor = 1;
	}
	return n;
}

typedef struct FTIter FTIter;
struct FTIter {
	uvlong	index;
	uvlong	offset;
	uvlong	factor;
};

static void
itseek(FTIter *it, uvlong index)
{
	int d;

	it->index = index;
	if(index & 1){
		d = ftdepth(index);
		it->offset = ftoffset(index, d);
		it->factor = twopow(d + 1);
	} else {
		it->offset = index / 2;
		it->factor = 2;
	}
}

static int
itcontains(FTIter *it, uvlong head)
{
	if(head > it->index)
		return head < it->index + it->factor/2;
	if(head < it->index)
		return head > it->index - it->factor/2;
	return 1;
}

static uvlong
itparent(FTIter *it)
{
	if(it->offset & 1){
		it->index -= it->factor/2;
		it->offset = (it->offset - 1)/2;
	} else {
		it->index += it->factor/2;
		it->offset /= 2;
	}
	it->factor *= 2;
	return it->index;
}

static int
maxmissing(uvlong index, uvlong length)
{
	uvlong head, roots[64];
	FTIter it;
	int i, n, cnt;

	head = 2*length;
	itseek(&it, index);
	if(it.index + it.factor/2 - 1 >= head)
		return 0;
	n = fullroots(head, roots, nelem(roots));
	for(i = 0; i < n; i++)
		if(roots[i] == index)
			return 0;
	cnt = 0;
	itparent(&it);
	while(!itcontains(&it, head)){
		cnt++;
		itparent(&it);
	}
	return cnt;
}

static void
datahash(u8 out[32], u8 *value, int len)
{
	u8 *b;

	b = mallocz(9 + len, 1);
	if(b == nil)
		sysfatal("hypercore: %r");
	b[0] = 0;
	put64(b + 1, len);
	memmove(b + 9, value, len);
	crypto_blake2b(out, 32, b, 9 + len);
	free(b);
}

static void
parenthash(u8 out[32], HXNode *a, HXNode *b)
{
	u8 buf[73];
	HXNode *t;

	if(a->index > b->index){
		t = a;
		a = b;
		b = t;
	}
	buf[0] = 1;
	put64(buf + 1, a->size + b->size);
	memmove(buf + 9, a->hash, 32);
	memmove(buf + 41, b->hash, 32);
	crypto_blake2b(out, 32, buf, 73);
}

static void
treehash(u8 out[32], HXNode *roots, int n)
{
	u8 *b;
	int i, o;

	b = mallocz(1 + n*48, 1);
	if(b == nil)
		sysfatal("hypercore: %r");
	b[0] = 2;
	o = 1;
	for(i = 0; i < n; i++){
		memmove(b + o, roots[i].hash, 32);
		o += 32;
		put64(b + o, roots[i].index);
		o += 8;
		put64(b + o, roots[i].size);
		o += 8;
	}
	crypto_blake2b(out, 32, b, o);
	free(b);
}

static int
rdnode(Rd *r, HXNode *n)
{
	uvlong index, size;

	if(rdu(r, &index) < 0 || rdu(r, &size) < 0 || r->n < 32)
		return -1;
	n->index = index;
	n->size = size;
	memmove(n->hash, r->p, 32);
	r->p += 32;
	r->n -= 32;
	return 0;
}

static int
verify_detached(u8 *sig, u8 *msg, int mlen, u8 *pk)
{
	u8 *sm, *out;
	u64 outlen;
	int r, ok;

	sm = mallocz(64 + mlen, 1);
	out = mallocz(64 + mlen, 1);
	if(sm == nil || out == nil)
		sysfatal("hypercore: %r");
	memmove(sm, sig, 64);
	memmove(sm + 64, msg, mlen);
	r = crypto_sign_open(out, &outlen, sm, 64 + mlen, pk);
	ok = r == 0 && outlen == (u64)mlen;
	free(sm);
	free(out);
	return ok ? 0 : -1;
}

static int
verify_multisig(HXCore *h, u8 *sig, int siglen, u8 *msg, int mlen)
{
	Rd r;
	uvlong nproof, signer, patch, count;
	u8 *p;
	int i, ok, seen[16];

	if(h->vman == nil || sig == nil)
		return -1;
	memset(seen, 0, sizeof seen);
	r.p = sig;
	r.n = siglen;
	ok = 0;
	if(rdu(&r, &nproof) < 0 || nproof > 16)
		return -1;
	for(i = 0; i < (int)nproof; i++){
		if(rdu(&r, &signer) < 0 || r.n < 64)
			return -1;
		p = r.p;
		r.p += 64;
		r.n -= 64;
		if(rdu(&r, &patch) < 0)
			return -1;
		/*
		 * patch > 0 means the proof is a partial signature: the signer
		 * signed the new tree, and the top-level patch nodes are the
		 * auxiliary nodes Node uses to reconstruct that tree from the
		 * old one.  We already have the new roots in this upgrade, so
		 * the signature over the new signable is the binding check; the
		 * patch nodes are parsed below and not needed for it.
		 */
		if(signer < (uvlong)h->vman->nsigners && !seen[signer]){
			if(verify_detached(p, msg, mlen,
				h->vman->signers[signer].pk) == 0){
				seen[signer] = 1;
				ok++;
			}
		}
	}
	if(rdu(&r, &count) < 0 || count > 128)
		return -1;
	for(i = 0; i < (int)count; i++){
		HXNode n;

		if(rdnode(&r, &n) < 0)
			return -1;
	}
	return ok >= (int)h->vman->quorum ? 0 : -1;
}

int
hx_test_verify_th(HXManifest *m, u8 th[32], uvlong length, uvlong fork,
	u8 *sig, int siglen)
{
	HXCore h;
	u8 msg[80];

	memset(&h, 0, sizeof h);
	h.vman = m;
	h.compat = 0;
	manifest_hash(msg, m);
	memmove(msg + 32, th, 32);
	put64(msg + 64, length);
	put64(msg + 72, fork);
	return verify_multisig(&h, sig, siglen, msg, 80);
}

static int
verify_upgrade_nodes(HXCore *h, uvlong start, uvlong length, HXNode *nodes,
	int nnodes, u8 *sig, int siglen, uvlong fork)
{
	u8 th[32], msg[112], ns[32];
	int o;

	if(start != 0 || length != h->remoteLength || nnodes <= 0 || sig == nil)
		return -1;
	if(!h->compat && h->vman == nil)
		return -1;
	treehash(th, nodes, nnodes);
	namespace(ns, "hypercore", 0);
	o = 0;
	memmove(msg + o, ns, 32); o += 32;
	memmove(msg + o, h->key, 32); o += 32;
	memmove(msg + o, th, 32); o += 32;
	put64(msg + o, length); o += 8;
	put64(msg + o, fork); o += 8;

	if(h->compat){
		u8 cmsg[80];

		if(siglen != 64){
			snprint(h->err, sizeof h->err, "bad compat signature size");
			return -1;
		}
		memmove(cmsg, msg, 32);
		memmove(cmsg + 32, msg + 64, 32);
		memmove(cmsg + 64, msg + 96, 16);
		if(verify_detached(sig, cmsg, 80, h->key) < 0
		&& verify_detached(sig, cmsg + 32, 48, h->key) < 0){
			snprint(h->err, sizeof h->err, "bad compat tree signature");
			return -1;
		}
	} else if(h->vman->version >= 1){
		/* v1 signers sign caps.treeSignable(manifestHash, ...). */
		manifest_hash(msg, h->vman);
		memmove(msg + 32, th, 32);
		put64(msg + 64, length);
		put64(msg + 72, fork);
		o = 80;
		/* v1 always uses the multisig blob, even for one signer. */
		if(verify_multisig(h, sig, siglen, msg, o) < 0){
			snprint(h->err, sizeof h->err, "bad tree signature");
			return -1;
		}
	} else {
		if(siglen != 64 || h->vman->nsigners <= 0)
			return -1;
		if(verify_detached(sig, msg, o,
			h->vman->signers[0].pk) < 0
		&& verify_detached(sig, msg + 32, o - 32,
			h->vman->signers[0].pk) < 0){
			snprint(h->err, sizeof h->err, "bad legacy tree signature");
			return -1;
		}
	}
	if(h->nsnaps == nelem(h->snaps)){
		free(h->snaps[0].roots);
		memmove(&h->snaps[0], &h->snaps[1],
			(nelem(h->snaps) - 1) * sizeof(HXSnap));
		h->nsnaps--;
	}
	h->snaps[h->nsnaps].length = length;
	h->snaps[h->nsnaps].roots = mallocz(nnodes * sizeof(HXNode), 1);
	if(h->snaps[h->nsnaps].roots == nil)
		sysfatal("hypercore: %r");
	memmove(h->snaps[h->nsnaps].roots, nodes, nnodes * sizeof(HXNode));
	h->snaps[h->nsnaps].nroots = nnodes;
	h->nroots = nnodes;
	h->roots = h->snaps[h->nsnaps].roots;
	h->nsnaps++;
	h->verLength = length;
	h->verFork = fork;
	return 0;
}

static int
verify_full(HXNode *roots, int nroots, HXNode *leaf, HXNode *nodes, int nnodes)
{
	HXNode cur, sib, par;
	uvlong idx, pidx;
	int i, j;

	idx = leaf->index;
	cur = *leaf;
	for(i = 0; i < nnodes; i++){
		sib = nodes[i];
		if(sib.index != ftsibling(idx))
			return -1;
		pidx = ftparent(idx);
		parenthash(par.hash, &cur, &sib);
		par.index = pidx;
		par.size = cur.size + sib.size;
		cur = par;
		idx = pidx;
	}
	for(j = 0; j < nroots; j++)
		if(roots[j].index == cur.index
		&& roots[j].size == cur.size
		&& memcmp(roots[j].hash, cur.hash, 32) == 0)
			return 0;
	return -1;
}

static int
verify_to_root(HXNode *root, HXNode *leaf, HXNode *nodes, int nnodes)
{
	HXNode cur, sib, par;
	uvlong idx, pidx;
	int i, steps, ld, rd;

	ld = ftdepth(leaf->index);
	rd = ftdepth(root->index);
	if(rd > ld)
		return -1;
	steps = ld - rd;
	idx = leaf->index;
	for(i = 0; i < steps; i++)
		idx = ftparent(idx);
	if(idx != root->index)
		return -1;
	if(steps > nnodes)
		return -1;

	idx = leaf->index;
	cur = *leaf;
	for(i = 0; i < steps; i++){
		sib = nodes[i];
		if(sib.index != ftsibling(idx))
			return -1;
		pidx = ftparent(idx);
		parenthash(par.hash, &cur, &sib);
		par.index = pidx;
		par.size = cur.size + sib.size;
		cur = par;
		idx = pidx;
	}
	if(cur.index == root->index && cur.size == root->size
	&& memcmp(cur.hash, root->hash, 32) == 0)
		return 0;
	return -1;
}

static int
verify_block(HXCore *h, uvlong index, u8 *value, int len, HXNode *nodes,
	int nnodes)
{
	HXNode leaf;
	int i, j;

	if(!h->verify)
		return 0;
	if(h->nsnaps == 0){
		snprint(h->err, sizeof h->err, "no trusted root");
		return -1;
	}
	leaf.index = 2*index;
	leaf.size = len;
	datahash(leaf.hash, value, len);
	for(i = h->nsnaps - 1; i >= 0; i--){
		if(verify_full(h->snaps[i].roots, h->snaps[i].nroots, &leaf,
			nodes, nnodes) == 0)
			return 0;
		for(j = 0; j < h->snaps[i].nroots; j++)
			if(verify_to_root(&h->snaps[i].roots[j], &leaf,
				nodes, nnodes) == 0)
				return 0;
	}
	snprint(h->err, sizeof h->err, "merkle proof mismatch");
	return -1;
}

static HXStore *hx_store_for(u8 discovery[32]);

void
hx_setup(HXCore *h, PM *pm, u8 *key, int initiator, u8 hash[64])
{
	u8 cp[32];

	/* A reused Conn must release its old pins/manifest before memset. */
	if(h->store != nil)
		hx_free(h);
	memset(h, 0, sizeof *h);
	h->dbg = getenv("o9hxdebug") != nil;
	h->maxflight = 8;
	{
		char *v;
		long k;

		v = getenv("o9hxflight");
		if(v != nil && v[0] != '\0'){
			k = strtoll(v, nil, 10);
			if(k > 0)
				h->maxflight = k > 64 ? 64 : k;
		}
	}
	werrstr("");	/* absent optional knobs are not errors */
	h->pm = pm;
	h->initiator = initiator;
	memmove(h->key, key, 32);
	crypto_blake2b_keyed(h->discovery, 32, key, 32, (u8*)"hypercore", 9);
	h->store = hx_store_for(h->discovery);
	memmove(h->hash, hash, 64);
	capability(cp, initiator, key, hash);
	h->hs[0] = 1;	/* seeks */
	memmove(h->hs + 1, cp, 32);
}

void
hx_set_encryption(HXCore *h, u8 *enckey)
{
	if(enckey == nil){
		h->enc = 0;
		memset(h->enckey, 0, sizeof h->enckey);
		return;
	}
	memmove(h->enckey, enckey, 32);
	h->enc = 1;
}

void
hx_set_checkout(HXCore *h, uvlong length)
{
	h->wantlen = length;
	h->wantfork = 0;
	h->checkoutPinned = 0;
}

void
hx_open(HXCore *h)
{
	h->chan = pm_open(h->pm, "hypercore/alpha", h->discovery, 32,
		h->hs, sizeof h->hs, h);
	if(h->chan == nil && srvdbg())
		fprint(2, "hx_open: no channel\n");
}

int
hx_onopen(void *ctx, PMChan *c, u8 *hs, int hslen)
{
	HXCore *h;
	u8 cap[32];
	Rd r;
	uvlong flags;

	h = ctx;
	if(hslen != 33)
		return -1;
	r.p = hs, r.n = hslen;
	if(rdu(&r, &flags) < 0 || r.n != 32)
		return -1;
	capability(cap, !h->initiator, h->key, h->hash);
	if(memcmp(cap, r.p, 32) != 0){
		snprint(h->err, sizeof h->err, "bad capability");
		h->failed = 1;
		return -1;
	}

	if(c->localid == 0 && pm_accept(c, h->hs, sizeof h->hs) < 0)
		return -1;
	h->chan = c;
	h->opened = 1;

	/*
	 * The initiator announces "downloading, no local blocks".  A server
	 * must not send this zero-length status: its real sync comes from
	 * srvsync(), and a checkout would otherwise reject the status before
	 * the feed length arrives.
	 */
	if(h->initiator){
		u8 body[24];
		int o;

		o = 0;
		o += putuint(body + o, 4);
		o += putuint(body + o, 0);
		o += putuint(body + o, h->wantlen);	/* 0 = live view */
		o += putuint(body + o, 0);
		pm_send(c, 0, body, o);
	}
	return 0;
}

/* ---------- shared block store ---------- */

struct HXStore {
	u8	discovery[32];
	char	dir[512];	/* o9hxcachedir/<discovery-hex>, or empty */
	QLock	lk;
	QLock	dsklk;
	HXCache	*cache;
	int	ncache, ccache;
	int	cachebytes, cachecap;
	uvlong	cachetick;
	int	gen;
	HXStore	*next;
};

static HXStore *stores;
static QLock storeslk;

static void hx_store_dir(HXStore *s);

static HXStore*
hx_store_for(u8 discovery[32])
{
	HXStore *s;
	char *v;
	long k;

	qlock(&storeslk);
	for(s = stores; s != nil; s = s->next)
		if(memcmp(s->discovery, discovery, 32) == 0){
			qunlock(&storeslk);
			return s;
		}
	s = mallocz(sizeof *s, 1);
	if(s == nil)
		sysfatal("hypercore: %r");
	memmove(s->discovery, discovery, 32);
	s->gen = 1;
	hx_store_dir(s);
	s->cachecap = 4 * 1024 * 1024;
	v = getenv("o9hxcachekb");
	if(v != nil && v[0] != '\0'){
		k = strtoll(v, nil, 10);
		if(k >= 0 && k <= 262144)
			s->cachecap = k * 1024;
	}
	werrstr("");	/* absent optional knob is not an error */
	s->next = stores;
	stores = s;
	qunlock(&storeslk);
	return s;
}

static void
hx_store_dir(HXStore *s)
{
	char *v, hex[65], base[512];
	int i, n, fd;

	s->dir[0] = 0;
	v = getenv("o9hxcachedir");
	if(v == nil || v[0] == '\0'){
		werrstr("");
		return;
	}
	/* /env values may carry a trailing newline from the shell. */
	snprint(base, sizeof base, "%s", v);
	n = strlen(base);
	while(n > 0 && (base[n-1] == '\n' || base[n-1] == '\r'
	|| base[n-1] == ' ' || base[n-1] == '\t'))
		base[--n] = 0;
	if(n == 0){
		werrstr("");
		return;
	}
	for(i = 0; i < 32; i++)
		snprint(hex + 2*i, 3, "%02x", s->discovery[i]);
	hex[64] = 0;
	snprint(s->dir, sizeof s->dir, "%s/%s", base, hex);
	fd = create(s->dir, OREAD, DMDIR | 0777);
	if(fd >= 0)
		close(fd);
	else if(access(s->dir, AEXIST) < 0)
		s->dir[0] = 0;
	werrstr("");
}

enum { DiskMaxIndex = 1 << 24 };

static void
hx_roothex(u8 root[32], char out[17])
{
	int i;

	for(i = 0; i < 8; i++)
		snprint(out + 2*i, 3, "%02x", root[i]);
	out[16] = 0;
}

static void
hx_diskpaths(HXStore *s, u8 root[32], uvlong fork, uvlong length,
	uvlong index, char *blk, char *bf)
{
	char rh[17];

	hx_roothex(root, rh);
	snprint(blk, 1024, "%s/blk-%llud-%llud-%s-%llud",
		s->dir, fork, length, rh, index);
	if(bf != nil)
		snprint(bf, 1024, "%s/bf-%llud-%llud-%s",
			s->dir, fork, length, rh);
}

static int
hx_bit_get(HXStore *s, char *bf, uvlong index)
{
	char b;
	int fd, hit;

	if(index >= DiskMaxIndex)
		return 0;
	hit = 0;
	qlock(&s->dsklk);
	fd = open(bf, OREAD);
	if(fd >= 0){
		if(seek(fd, index/8, 0) >= 0 && read(fd, &b, 1) == 1)
			hit = (b & (1 << (index%8))) != 0;
		close(fd);
	}
	qunlock(&s->dsklk);
	return hit;
}

static void
hx_bit_set(HXStore *s, char *bf, uvlong index)
{
	char b;
	int fd;

	if(index >= DiskMaxIndex)
		return;
	qlock(&s->dsklk);
	fd = open(bf, ORDWR);
	if(fd < 0)
		fd = create(bf, ORDWR, 0666);
	if(fd >= 0){
		b = 0;
		if(seek(fd, index/8, 0) >= 0)
			read(fd, &b, 1);
		b |= 1 << (index%8);
		if(seek(fd, index/8, 0) >= 0)
			write(fd, &b, 1);
		close(fd);
	}
	qunlock(&s->dsklk);
}

static int
hx_dwrite(int fd, u8 *p, int n)
{
	int o, m;

	for(o = 0; o < n; o += m){
		m = write(fd, p + o, n - o);
		if(m <= 0)
			return -1;
	}
	return 0;
}

static void
hx_disk_put(HXStore *s, u8 root[32], uvlong fork, uvlong length,
	uvlong index, u8 *data, int len)
{
	char blk[1024], bf[1024];
	u8 hdr[40], hash[32];
	int fd, ok;

	if(s->dir[0] == 0 || index >= DiskMaxIndex
	|| len <= 0 || len > s->cachecap)
		return;
	hx_diskpaths(s, root, fork, length, index, blk, bf);
	memmove(hdr, "O9BL", 4);
	hdr[4] = len;
	hdr[5] = len >> 8;
	hdr[6] = len >> 16;
	hdr[7] = len >> 24;
	crypto_blake2b(hash, 32, data, len);
	memmove(hdr + 8, hash, 32);
	ok = 0;
	qlock(&s->dsklk);
	fd = create(blk, OWRITE, 0666);
	if(fd >= 0){
		if(hx_dwrite(fd, hdr, 40) == 0 && hx_dwrite(fd, data, len) == 0)
			ok = 1;
		close(fd);
	}
	qunlock(&s->dsklk);
	if(ok)
		hx_bit_set(s, bf, index);
}

static int
hx_disk_get(HXStore *s, u8 root[32], uvlong fork, uvlong length,
	uvlong index, u8 **data, int *len)
{
	char blk[1024], bf[1024];
	u8 hdr[40], hash[32], *b;
	int fd, n, size;

	if(s->dir[0] == 0 || index >= DiskMaxIndex)
		return 0;
	hx_diskpaths(s, root, fork, length, index, blk, bf);
	qlock(&s->dsklk);
	fd = open(blk, OREAD);
	if(fd < 0){
		qunlock(&s->dsklk);
		return 0;
	}
	n = readn(fd, hdr, 40);
	if(n != 40 || memcmp(hdr, "O9BL", 4) != 0){
		close(fd);
		qunlock(&s->dsklk);
		return 0;
	}
	size = hdr[4] | hdr[5] << 8 | hdr[6] << 16 | hdr[7] << 24;
	if(size <= 0 || size > s->cachecap){
		close(fd);
		qunlock(&s->dsklk);
		return 0;
	}
	b = mallocz(size, 1);
	if(b == nil){
		close(fd);
		qunlock(&s->dsklk);
		return 0;
	}
	n = readn(fd, b, size);
	close(fd);
	if(n != size){
		free(b);
		qunlock(&s->dsklk);
		return 0;
	}
	crypto_blake2b(hash, 32, b, size);
	if(memcmp(hash, hdr + 8, 32) != 0){
		free(b);
		qunlock(&s->dsklk);
		return 0;
	}
	qunlock(&s->dsklk);
	*data = b;
	*len = size;
	return 1;
}

static int
hx_disk_has(HXStore *s, u8 root[32], uvlong fork, uvlong length, uvlong index)
{
	char blk[1024], bf[1024];

	if(s->dir[0] == 0 || index >= DiskMaxIndex)
		return 0;
	hx_diskpaths(s, root, fork, length, index, blk, bf);
	if(hx_bit_get(s, bf, index))
		return 1;
	if(access(blk, AEXIST) == 0){
		hx_bit_set(s, bf, index);
		return 1;
	}
	return 0;
}

static void
hx_cache_remove(HXStore *s, int i)
{
	s->cachebytes -= s->cache[i].len;
	free(s->cache[i].data);
	for(; i < s->ncache - 1; i++)
		s->cache[i] = s->cache[i+1];
	s->ncache--;
}

/* A new version invalidates lookups; pinned entries live until released. */
static void
hx_store_invalidate(HXStore *s)
{
	int i;

	qlock(&s->lk);
	s->gen++;
	for(i = 0; i < s->ncache; ){
		if(s->cache[i].gen != s->gen && !s->cache[i].pin)
			hx_cache_remove(s, i);
		else
			i++;
	}
	qunlock(&s->lk);
}

static void hx_unpin(HXCore *h);
static int hx_cache_insert(HXStore*, uvlong, u8*, uvlong, uvlong, u8*, int);

/*
 * A cached block is only valid for the root set it was verified against.
 * The tree hash plus fork/length identifies that set, so two connections
 * with different views never share a block.
 */
static int
hx_cachekey(HXCore *h, u8 root[32], uvlong *fork, uvlong *length)
{
	if(!h->verify || h->nroots <= 0 || h->roots == nil)
		return 0;
	treehash(root, h->roots, h->nroots);
	*fork = h->verFork;
	*length = h->verLength;
	return 1;
}

static int
hx_cache_peek(HXCore *h, uvlong index, u8 **data, int *len)
{
	HXStore *s;
	u8 root[32];
	uvlong fork, length;
	int i, hit;

	if(!hx_cachekey(h, root, &fork, &length))
		return 0;
	s = h->store;
	hit = 0;
	qlock(&s->lk);
	for(i = 0; i < s->ncache; i++)
		if(s->cache[i].gen == s->gen && s->cache[i].index == index
		&& s->cache[i].fork == fork && s->cache[i].length == length
		&& memcmp(s->cache[i].root, root, 32) == 0){
			s->cache[i].used = ++s->cachetick;
			*data = s->cache[i].data;
			*len = s->cache[i].len;
			hit = 1;
			break;
		}
	qunlock(&s->lk);
	return hit;
}

/* Return a block and pin it so eviction cannot free it under the caller. */
static int
hx_cache_take(HXCore *h, uvlong index, u8 **data, int *len){
	HXStore *s;
	u8 root[32], *d;
	uvlong fork, length;
	int i, hit, n;

	if(!hx_cachekey(h, root, &fork, &length)){
		hx_unpin(h);
		return 0;
	}
	s = h->store;
	hit = 0;
	qlock(&s->lk);
	if(h->haspinned){
		for(i = 0; i < s->ncache; i++)
			if(s->cache[i].pin && s->cache[i].index == h->pinnedIndex){
				s->cache[i].pin = 0;
				if(s->cache[i].gen != s->gen)
					hx_cache_remove(s, i);
				break;
			}
		h->haspinned = 0;
	}
	for(i = 0; i < s->ncache; i++)
		if(s->cache[i].gen == s->gen && s->cache[i].index == index
		&& s->cache[i].fork == fork && s->cache[i].length == length
		&& memcmp(s->cache[i].root, root, 32) == 0){
			s->cache[i].used = ++s->cachetick;
			s->cache[i].pin = 1;
			h->pinnedIndex = index;
			h->haspinned = 1;
			*data = s->cache[i].data;
			*len = s->cache[i].len;
			hit = 1;
			break;
		}
	qunlock(&s->lk);
	if(hit)
		return 1;
	if(s->dir[0] && hx_disk_get(s, root, fork, length, index, &d, &n)){
		hx_cache_insert(s, index, root, fork, length, d, n);
		free(d);
		qlock(&s->lk);
		for(i = 0; i < s->ncache; i++)
			if(s->cache[i].gen == s->gen && s->cache[i].index == index
			&& s->cache[i].fork == fork
			&& s->cache[i].length == length
			&& memcmp(s->cache[i].root, root, 32) == 0){
				s->cache[i].used = ++s->cachetick;
				s->cache[i].pin = 1;
				h->pinnedIndex = index;
				h->haspinned = 1;
				*data = s->cache[i].data;
				*len = s->cache[i].len;
				hit = 1;
				break;
			}
		qunlock(&s->lk);
	}
	return hit;
}

/* Cache take + decrypt.  The caller gets a buffer owned by the core (freed
 * by the next fetch or hx_free), so the pinned ciphertext can be released. */
static int
hx_take(HXCore *h, uvlong index, u8 **data, int *len)
{
	u8 *raw;
	int l;

	if(!hx_cache_take(h, index, &raw, &l))
		return 0;
	if(!h->enc){
		*data = raw;
		*len = l;
		return 1;
	}
	*data = hx_decrypt(h, index, raw, l, len);
	hx_unpin(h);
	if(*data == nil){
		h->failed = 1;
		return -1;
	}
	return 1;
}

static void
hx_unpin(HXCore *h)
{
	HXStore *s;
	int i;

	if(!h->haspinned)
		return;
	s = h->store;
	qlock(&s->lk);
	for(i = 0; i < s->ncache; i++)
		if(s->cache[i].pin && s->cache[i].index == h->pinnedIndex){
			s->cache[i].pin = 0;
			if(s->cache[i].gen != s->gen)
				hx_cache_remove(s, i);
			break;
		}
	h->haspinned = 0;
	qunlock(&s->lk);
}

/* Insert a copy into memory.  Returns 1 only for a new entry. */
static int
hx_cache_insert(HXStore *s, uvlong index, u8 root[32], uvlong fork,
	uvlong length, u8 *data, int len)
{
	HXCache *c;
	u8 *copy;
	int i, old, oldlen;

	if(len <= 0 || s->cachecap <= 0 || len > s->cachecap)
		return 0;
	copy = mallocz(len, 1);
	if(copy == nil)
		return 0;
	memmove(copy, data, len);
	qlock(&s->lk);
	for(i = 0; i < s->ncache; i++)
		if(s->cache[i].gen == s->gen && s->cache[i].index == index
		&& s->cache[i].fork == fork && s->cache[i].length == length
		&& memcmp(s->cache[i].root, root, 32) == 0){
			if(s->cache[i].pin){
				qunlock(&s->lk);
				free(copy);
				return 0;
			}
			oldlen = s->cache[i].len;
			free(s->cache[i].data);
			s->cache[i].data = copy;
			s->cache[i].len = len;
			s->cache[i].used = ++s->cachetick;
			s->cachebytes += len - oldlen;
			qunlock(&s->lk);
			return 0;
		}
	while(s->cachebytes + len > s->cachecap){
		old = -1;
		for(i = 0; i < s->ncache; i++)
			if(!s->cache[i].pin
			&& (old < 0 || s->cache[i].used < s->cache[old].used))
				old = i;
		if(old < 0)
			break;
		hx_cache_remove(s, old);
	}
	if(s->cachebytes + len > s->cachecap){
		qunlock(&s->lk);
		free(copy);
		return 0;
	}
	if(s->ncache == s->ccache){
		s->ccache = s->ccache * 2 + 8;
		c = realloc(s->cache, s->ccache * sizeof(HXCache));
		if(c == nil)
			sysfatal("hypercore: %r");
		s->cache = c;
	}
	c = &s->cache[s->ncache++];
	c->index = index;
	c->data = copy;
	c->len = len;
	c->used = ++s->cachetick;
	c->gen = s->gen;
	c->pin = 0;
	memmove(c->root, root, 32);
	c->fork = fork;
	c->length = length;
	s->cachebytes += len;
	qunlock(&s->lk);
	return 1;
}

static void
hx_cache_put(HXCore *h, uvlong index, u8 *data, int len)
{
	HXStore *s;
	u8 root[32];
	uvlong fork, length;

	if(!hx_cachekey(h, root, &fork, &length))
		return;
	s = h->store;
	if(hx_cache_insert(s, index, root, fork, length, data, len)
	&& s->dir[0])
		hx_disk_put(s, root, fork, length, index, data, len);
}

/* ---------- prefetch window ---------- */

static int
hx_pend_find(HXCore *h, uvlong id, uvlong *index)
{
	int i;

	for(i = 0; i < h->npend; i++)
		if(h->pend[i].id == id){
			*index = h->pend[i].index;
			return i;
		}
	return -1;
}

static int
hx_pend_index(HXCore *h, uvlong index)
{
	int i;

	for(i = 0; i < h->npend; i++)
		if(h->pend[i].index == index)
			return 1;
	return 0;
}

static void
hx_pend_remove(HXCore *h, int i)
{
	for(; i < h->npend - 1; i++)
		h->pend[i] = h->pend[i+1];
	h->npend--;
}

static void
hx_pend_clear(HXCore *h)
{
	h->npend = 0;
}

static void
hx_sendreq(HXCore *h, uvlong index)
{
	u8 body[40];
	int o;
	uvlong id;

	if(h->verify && h->nroots == 0){
		if(hx_upgrade(h) < 0){
			snprint(h->err, sizeof h->err, "tree upgrade failed");
			h->failed = 1;
			return;
		}
	}
	id = ++h->wantId;
	if(h->dbg)
		fprint(2, "hypercore: send %llud\n", index);
	o = 0;
	o += putuint(body + o, HXBlock);
	o += putuint(body + o, id);
	o += putuint(body + o, h->remoteFork);
	o += putuint(body + o, index);
	o += putuint(body + o, maxmissing(2*index, h->remoteLength));
	pm_send(h->chan, 1, body, o);
	if(h->npend == h->cpending){
		h->cpending = h->cpending * 2 + 8;
		h->pend = realloc(h->pend, h->cpending * sizeof(HXPend));
		if(h->pend == nil)
			sysfatal("hypercore: %r");
	}
	h->pend[h->npend].id = id;
	h->pend[h->npend].index = index;
	h->npend++;
	h->requested = 1;
}

void
hx_prefetch(HXCore *h, uvlong first, int count)
{
	HXStore *s;
	u8 *data, root[32];
	uvlong fork, length;
	int ck, i, len;
	uvlong index;

	if(h == nil || h->chan == nil || h->failed)
		return;
	s = h->store;
	ck = hx_cachekey(h, root, &fork, &length);
	if(count <= 0 || count > h->maxflight)
		count = h->maxflight;
	for(i = 0; i < count && h->npend < h->maxflight; i++){
		index = first + i;
		if(h->remoteLength > 0 && index >= h->remoteLength)
			break;
		if(ck && hx_cache_peek(h, index, &data, &len))
			continue;
		if(ck && s->dir[0] && hx_disk_has(s, root, fork, length, index))
			continue;
		if(hx_pend_index(h, index))
			continue;
		hx_sendreq(h, index);
	}
}

u8*
hx_fetch(HXCore *h, uvlong index, int *len)
{
	u8 *data;
	int attempt, l, r;

	free(h->plain);
	h->plain = nil;
	h->plainlen = 0;
	if(h->wantlen > 0 && index >= h->wantlen){
		snprint(h->err, sizeof h->err,
			"block %llud is beyond the checkout %llud",
			index, h->wantlen);
		h->failed = 1;
		return nil;
	}
	/* Know the roots before the first cache/disk lookup, and refresh a
	 * live view when the peer advertised a new length. */
	if(h->verify && (h->nroots == 0 || h->needupgrade) && h->remoteLength > 0){
		if(hx_upgrade(h) < 0)
			return nil;
	}
	for(attempt = 0; attempt < 3; attempt++){
		r = hx_take(h, index, &data, &l);
		if(r < 0)
			return nil;
		if(r > 0){
			if(h->dbg)
				fprint(2, "hypercore: cache hit %llud\n", index);
			if(h->enc){
				h->plain = data;
				h->plainlen = l;
			}
			*len = l;
			return data;
		}
		if(h->dbg)
			fprint(2, "hypercore: cache miss %llud\n", index);
		h->fetchIndex = index;
		while(!hx_cache_peek(h, index, &data, &l) && !h->failed){
			if(!hx_pend_index(h, index) && h->npend < h->maxflight)
				hx_sendreq(h, index);
			if(h->pump == nil)
				return nil;
			if(h->pump(h->pumpctx) < 0){
				h->failed = 1;
				break;
			}
		}
		r = hx_take(h, index, &data, &l);
		if(r < 0)
			return nil;
		if(r > 0){
			if(h->enc){
				h->plain = data;
				h->plainlen = l;
			}
			*len = l;
			return data;
		}
		if(!h->verifyfail){
			hx_pend_clear(h);
			return nil;
		}
		h->failed = 0;
		h->verifyfail = 0;
		hx_pend_clear(h);
		if(hx_upgrade(h) < 0)
			return nil;
	}
	return nil;
}

int
hx_upgrade(HXCore *h)
{
	u8 body[128];
	uvlong deadline;
	int o;

	if(h->remoteLength == 0)
		return -1;
	/*
	 * A different root set can make cached blocks and in-flight
	 * requests stale.  Drop both; the caller re-requests what it needs.
	 */
	hx_store_invalidate(h->store);
	hx_pend_clear(h);
	h->upgradeId = ++h->wantId;
	h->upgradeDone = 0;
	h->upgradeFailed = 0;
	o = 0;
	o += putuint(body + o, HXUpgrade);
	o += putuint(body + o, h->upgradeId);
	o += putuint(body + o, h->remoteFork);
	o += putuint(body + o, 0);		/* start */
	o += putuint(body + o, h->remoteLength);
	pm_send(h->chan, 1, body, o);
	deadline = nsec() + 30000000000ULL;
	while(!h->upgradeDone && !h->upgradeFailed && !h->failed){
		if(nsec() > deadline){
			snprint(h->err, sizeof h->err, "upgrade timeout");
			h->failed = 1;
			return -1;
		}
		if(h->pump == nil || h->pump(h->pumpctx) < 0)
			return -1;
	}
	return h->upgradeDone ? 0 : -1;
}

void
hx_verify_use(HXCore *h, HXManifest *m, int own)
{
	if(h->ownvman && h->vman != nil){
		free(h->vman->signers);
		free(h->vman);
	}
	h->vman = m;
	h->ownvman = own;
	h->verify = 1;
	h->compat = 0;
}

void
hx_verify_compat(HXCore *h)
{
	if(h->ownvman && h->vman != nil){
		free(h->vman->signers);
		free(h->vman);
		h->vman = nil;
		h->ownvman = 0;
	}
	h->verify = 1;
	h->compat = 1;
}

int
hx_onmsg(void *ctx, PMChan *c, int type, u8 *buf, int len)
{
	HXCore *h;
	Rd r;
	uvlong flags, fork, length, remoteLength, req, index, reason;
	u8 *val;
	int vlen;

	h = ctx;
	USED(c);
	r.p = buf, r.n = len;

	switch(type){
	case 0:	/* sync */
		if(rdu(&r, &flags) < 0 || rdu(&r, &fork) < 0
		|| rdu(&r, &length) < 0 || rdu(&r, &remoteLength) < 0)
			return -1;
		if(h->dbg)
			fprint(2, "hypercore: sync len %llud fork %llud want %llud flags %llud\n",
				length, fork, h->wantlen, flags);
		if(h->wantlen > 0){
			if(length < h->wantlen){
				snprint(h->err, sizeof h->err,
					"checkout %llud is beyond the feed (%llud)",
					h->wantlen, length);
				h->failed = 1;
				return -1;
			}
			if(!h->checkoutPinned){
				h->wantfork = fork;
				h->checkoutPinned = 1;
			} else if(fork != h->wantfork){
				snprint(h->err, sizeof h->err,
					"checkout fork changed (%llud -> %llud)",
					h->wantfork, fork);
				h->failed = 1;
				return -1;
			}
			length = h->wantlen;
		}
		/* A new fork or length can rewrite block contents. */
		if((h->remoteFork != 0 && h->remoteFork != fork)
		|| (h->remoteLength != 0 && h->remoteLength != length)){
			hx_store_invalidate(h->store);
			hx_pend_clear(h);
		}
		h->remoteFork = fork;
		h->remoteLength = length;
		h->remoteHasManifest = (flags & 8) != 0;
		if(h->verify && (length != h->verLength || fork != h->verFork))
			h->needupgrade = 1;
		return 0;

	case 3:	/* data */
		if(rdu(&r, &flags) < 0 || rdu(&r, &req) < 0 || rdu(&r, &fork) < 0)
			return -1;
		if(flags & HXBlock){
			HXNode nodes[128];
			uvlong nn, k, pidx;
			int pi;

			pi = hx_pend_find(h, req, &pidx);
			if(pi < 0)
				return 0;	/* late or duplicate reply */
			if(rdu(&r, &index) < 0 || rdbuf(&r, &val, &vlen) < 0)
				return -1;
			if(rdu(&r, &nn) < 0 || nn > nelem(nodes))
				return -1;
			for(k = 0; k < nn; k++)
				if(rdnode(&r, &nodes[k]) < 0)
					return -1;
			if(index != pidx){
				hx_pend_remove(h, pi);
				h->failed = 1;
				return -1;
			}
			if(verify_block(h, index, val, vlen, nodes, nn) < 0){
				hx_pend_remove(h, pi);
				h->failed = 1;
				h->verifyfail = 1;
				return -1;
			}
			hx_pend_remove(h, pi);
			hx_cache_put(h, index, val, vlen);
		}
		if((flags & HXUpgrade) && req == h->upgradeId){
			HXNode nodes[128], add[128];
			uvlong start, length, nn, na, nadd, k;
			u8 *sig;
			int siglen;

			if(rdu(&r, &start) < 0 || rdu(&r, &length) < 0)
				return -1;
			if(rdu(&r, &nn) < 0 || nn > nelem(nodes))
				return -1;
			for(k = 0; k < nn; k++)
				if(rdnode(&r, &nodes[k]) < 0)
					return -1;
			if(rdu(&r, &nadd) < 0 || nadd > nelem(add))
				return -1;
			for(k = 0; k < nadd; k++)
				if(rdnode(&r, &add[k]) < 0)
					return -1;
			if(rdu(&r, &na) < 0 || na > (uvlong)r.n)
				return -1;
			if(na == 0)
				sig = nil;
			else {
				sig = r.p;
				siglen = na;
				r.p += na;
				r.n -= na;
			}
			if(nn == 0 || nadd != 0
			|| verify_upgrade_nodes(h, start, length,
				nodes, nn, sig, siglen, fork) < 0){
				snprint(h->err, sizeof h->err,
					"upgrade rejected: nn=%llud nadd=%llud",
					nn, nadd);
				h->upgradeFailed = 1;
				h->failed = 1;
				return -1;
			}
			h->upgradeDone = 1;
			h->needupgrade = 0;
		}
		if((flags & HXManFlag) && req == h->manId){
			if(manifest_parse(&r, &h->man) < 0){
				snprint(h->err, sizeof h->err, "bad manifest");
				h->failed = 1;
			} else
				h->manDone = 1;
		}
		return 0;

	case 4:	/* noData */
		if(rdu(&r, &req) < 0)
			return -1;
		reason = 0;
		if(r.n > 0 && rdu(&r, &flags) >= 0 && (flags & 1))
			rdu(&r, &reason);
		{
			uvlong pidx;
			int pi;

			pi = hx_pend_find(h, req, &pidx);
			if(pi >= 0){
				hx_pend_remove(h, pi);
				if(pidx == h->fetchIndex){
					snprint(h->err, sizeof h->err,
						"no data: request %llud reason %llud",
						req, reason);
					h->failed = 1;
				}
			}
		}
		return 0;

	case 8:	/* range */
		if(rdu(&r, &flags) < 0 || rdu(&r, &index) < 0)
			return -1;
		if((flags & 2) == 0 && rdu(&r, &length) < 0)
			return -1;
		return 0;

	case 7:	/* bitfield */
		if(rdu(&r, &index) < 0)
			return -1;
		return 0;
	}
	return 0;
}

static int
manifest_encode(HXManifest *m, u8 *b, int max)
{
	int o, i;

	o = 0;
	o += putuint(b + o, m->version);
	o += putuint(b + o, m->allowPatch ? 1 : 0);
	o += putuint(b + o, 0);	/* blake2b */
	o += putuint(b + o, m->quorum);
	o += putuint(b + o, m->nsigners);
	for(i = 0; i < m->nsigners; i++){
		if(o + 65 > max)
			return -1;
		o += putuint(b + o, 0);	/* ed25519 */
		memmove(b + o, m->signers[i].ns, 32);
		o += 32;
		memmove(b + o, m->signers[i].pk, 32);
		o += 32;
	}
	return o;
}

static int
manifest_parse(Rd *r, HXManifest *m)
{
	u8 *p;
	uvlong version, flags, hash, quorum, nsig, sig, x;
	int i, n;

	if(rdu(r, &version) < 0 || version == 0)
		return -1;
	if(rdu(r, &flags) < 0 || rdu(r, &hash) < 0
	|| rdu(r, &quorum) < 0 || rdu(r, &nsig) < 0)
		return -1;
	if(nsig > 16)
		return -1;
	free(m->signers);
	memset(m, 0, sizeof *m);
	m->version = version;
	m->allowPatch = flags & 1;
	m->quorum = quorum;
	m->nsigners = nsig;
	m->signers = mallocz(nsig * sizeof(HXSigner), 1);
	if(nsig > 0 && m->signers == nil)
		sysfatal("hypercore: %r");
	for(i = 0; i < nsig; i++){
		if(rdu(r, &sig) < 0 || sig != 0)
			return -1;
		if(r->n < 32)
			return -1;
		memmove(m->signers[i].ns, r->p, 32);
		r->p += 32, r->n -= 32;
		if(r->n < 32)
			return -1;
		memmove(m->signers[i].pk, r->p, 32);
		r->p += 32, r->n -= 32;
	}
	if(flags & 2){	/* prologue: fixed32 hash + uint length */
		if(r->n < 32)
			return -1;
		r->p += 32, r->n -= 32;
		if(rdu(r, &x) < 0)
			return -1;
	}
	if(flags & 4){	/* linked: fixed32 array */
		if(rdu(r, &x) < 0 || x > 64 || (uvlong)r->n < x * 32)
			return -1;
		r->p += x * 32, r->n -= x * 32;
	}
	if(flags & 8){	/* userData buffer */
		if(rdbuf(r, &p, &n) < 0)
			return -1;
	}
	return 0;
}

static void
manifest_hash(u8 out[32], HXManifest *m)
{
	u8 ns[32], buf[2048];
	int n;

	namespace(ns, "hypercore", 3);
	memmove(buf, ns, 32);
	n = manifest_encode(m, buf + 32, sizeof buf - 32);
	if(n < 0)
		sysfatal("manifest too large");
	crypto_blake2b(out, 32, buf, 32 + n);
}

void
hx_manifest_key(u8 out[32], HXManifest *m)
{
	manifest_hash(out, m);
}

int
hx_content_manifest(HXCore *h, HXManifest *cm)
{
	u8 blobs[32], buf[96];
	int i;

	if(!h->manDone)
		return -1;
	memset(cm, 0, sizeof *cm);
	cm->version = h->man.version;
	cm->allowPatch = h->man.allowPatch;
	cm->quorum = h->man.quorum;
	cm->nsigners = h->man.nsigners;
	cm->signers = mallocz(cm->nsigners * sizeof(HXSigner), 1);
	if(cm->nsigners > 0 && cm->signers == nil)
		sysfatal("hypercore: %r");
	namespace(blobs, "hyperdrive", 0);
	for(i = 0; i < cm->nsigners; i++){
		memmove(buf, blobs, 32);
		memmove(buf + 32, h->key, 32);
		memmove(buf + 64, h->man.signers[i].ns, 32);
		crypto_blake2b(cm->signers[i].ns, 32, buf, 96);
		memmove(cm->signers[i].pk, h->man.signers[i].pk, 32);
	}
	return 0;
}

void
hx_content_key(HXCore *h, u8 out[32])
{
	HXManifest cm;

	if(hx_content_manifest(h, &cm) < 0){
		memset(out, 0, 32);
		return;
	}
	manifest_hash(out, &cm);
	free(cm.signers);
}

void
hx_request_manifest(HXCore *h)
{
	u8 body[32];
	int o;

	h->manId = ++h->wantId;
	h->manDone = 0;
	o = 0;
	o += putuint(body + o, HXManFlag);
	o += putuint(body + o, h->manId);
	o += putuint(body + o, h->remoteFork);
	pm_send(h->chan, 1, body, o);
}

void
hx_free(HXCore *h)
{
	int i;

	hx_unpin(h);
	free(h->plain);
	h->plain = nil;
	h->plainlen = 0;
	free(h->pend);
	h->pend = nil;
	h->npend = 0;
	h->cpending = 0;
	free(h->man.signers);
	h->man.signers = nil;
	if(h->ownvman && h->vman != nil){
		free(h->vman->signers);
		free(h->vman);
		h->vman = nil;
		h->ownvman = 0;
	}
	for(i = 0; i < h->nsnaps; i++)
		free(h->snaps[i].roots);
	memset(h->snaps, 0, sizeof h->snaps);
	h->nsnaps = 0;
	h->roots = nil;
	h->nroots = 0;
}


/* ======================================================================
 * The serving side: one connection, one or more feeds.
 *
 * A writer's side of the sync protocol.  Each channel is matched to a feed
 * by its discovery key, so a drive can serve its metadata and blob feeds
 * over the same connection.  It answers an upgrade request with the feed's
 * roots and head signature, and a block request with the block plus its
 * sibling path, which is exactly what the client's verify_full()
 * reconstructs.
 */

enum { SMaxFrame = 1 << 20, SMaxLinks = 4 };

/*
 * The protocol loop only needs framed reads and writes, so the same code
 * serves TCP (XX + ids) and a holepunched UDX stream (IK + secretstream).
 */
/* read() result when no byte of the requested range arrived in time */
enum { SrvIdle = -2 };

typedef struct SrvIO SrvIO;
struct SrvIO {
	int	(*read)(void*, u8*, int);	/* exactly n (0), -1, or SrvIdle */
	int	(*write)(void*, u8*, int);
	void	*ctx;
};

typedef struct SLink SLink;
struct SLink {
	HXCore	core;
	HCFeed	*feed;
	uvlong	remoteLength;	/* the peer's snapshot, 0 = its live length */
	uvlong	remoteFork;
	uvlong	sentLength;	/* last length/fork we put on this channel */
	uvlong	sentFork;
};

typedef struct HXSrv HXSrv;
struct HXSrv {
	SrvIO	io;
	SStream	*tx;
	SStream	*rx;
	NStream	ns;
	PM	pm;
	SLink	link[SMaxLinks];
	int	nlink;
	u8	*frame;
	u8	*plain;
	int	bad;
	int	*stop;		/* set by a server that can be closed */
	char	err[160];
};

static int
srvdbg(void)
{
	char *d;

	d = getenv("o9hxdebug");
	if(d == nil)
		d = getenv("O9HXDEBUG");
	return d != nil && *d != 0 && strcmp(d, "0") != 0;
}

static int
srvwriten(int fd, u8 *buf, int n)
{
	int got, m;

	got = 0;
	while(got < n){
		m = write(fd, buf + got, n - got);
		if(m <= 0)
			return -1;
		got += m;
	}
	return 0;
}

static int
srvreadn(HXSrv *s, u8 *b, int n)
{
	return s->io.read(s->io.ctx, b, n);
}

static int
srvwriteall(HXSrv *s, u8 *b, int n)
{
	return s->io.write(s->io.ctx, b, n);
}

static void
srvwrite(void *v, u8 *buf, int len)
{
	HXSrv *s;
	u8 *out, hdr[3];
	int n;

	s = v;
	out = mallocz(len + 64, 1);
	if(out == nil)
		sysfatal("hypercore serve: %r");
	n = ss_push(s->tx, out, buf, len, SSMessage);
	if(srvdbg())
		fprint(2, "serve: write %d -> %d\n", len, n);
	if(n > 0){
		hdr[0] = n;
		hdr[1] = n >> 8;
		hdr[2] = n >> 16;
		if(srvwriteall(s, hdr, 3) == 0)
			srvwriteall(s, out, n);
	}
	free(out);
}

static int
srvframe2(HXSrv *s, u8 *buf, int max)
{
	u8 hdr[3];
	int n, r;

	r = srvreadn(s, hdr, 3);
	if(r == SrvIdle)
		return SrvIdle;
	if(r < 0)
		return -1;
	n = hdr[0] | hdr[1] << 8 | hdr[2] << 16;
	if(n <= 0 || n > max - 3)
		return -1;
	if(srvreadn(s, buf + 3, n) != 0)
		return -1;
	return n + 3;
}

static int
srvframe(HXSrv *s)
{
	int n;

	n = srvframe2(s, s->frame, SMaxFrame);
	if(n == SrvIdle || n > 0)
		return n;
	if(srvdbg())
		fprint(2, "serve: frame read failed: %r\n");
	return -1;
}

/* handshake and id frames keep the length prefix for ns_read_* */
static int
srvhsframe(HXSrv *s, u8 *buf, int max, int id)
{
	int n;

	if(srvreadn(s, buf, 3) < 0)
		return -1;
	n = buf[0] | buf[1] << 8 | buf[2] << 16;
	if(n <= 0 || n > max - 3)
		return -1;
	if(srvreadn(s, buf + 3, n) < 0)
		return -1;
	if(id)
		return ns_read_id(&s->ns, buf, n + 3);
	return ns_read_handshake(&s->ns, buf, n + 3);
}

static void
srvsync(PMChan *chan, HCFeed *f, SLink *l)
{
	u8 body[64];
	uvlong length, fork;
	int o;

	if(chan == nil)
		return;
	hc_lock(f);
	fork = f->fork;
	length = f->length;
	hc_unlock(f);
	o = 0;
	o += putuint(body + o, 1 | 2 | (hc_has_manifest(f) ? 8 : 0));
	o += putuint(body + o, fork);
	o += putuint(body + o, length);
	o += putuint(body + o, 0);
	if(l != nil){
		l->sentLength = length;
		l->sentFork = fork;
	}
	if(srvdbg())
		fprint(2, "serve: sync len %llud fork %llud\n", length, fork);
	pm_send(chan, 0, body, o);
}

static HCNode*
srvnode(HCFeed *f, uvlong index)
{
	int i;

	for(i = 0; i < f->nnodes; i++)
		if(f->nodes[i].index == index)
			return &f->nodes[i];
	return nil;
}

/* bottom-up sibling path from block index to the root that covers it */
static int
srvproof0(HCFeed *f, uvlong target, uvlong index, HCNode *nodes, int max)
{
	HCNode cur, sib, par, *st, troots[64], *roots;
	u8 *data;
	uvlong len, idx, bi;
	int n, i, nr;

	if(target == 0 || target > f->length)
		target = f->length;
	if(index >= target)
		return -1;
	if(target == f->length){
		roots = f->roots;
		nr = f->nroots;
	} else {
		nr = srvpeaks(f, target, troots, nelem(troots));
		if(nr <= 0)
			return -1;
		roots = troots;
	}
	if(hc_getraw_nolock(f, index, &data, &len) < 0)
		return -1;
	cur.index = 2*index;
	cur.size = len;
	datahash(cur.hash, data, len);
	free(data);
	idx = cur.index;
	n = 0;
	for(;;){
		for(i = 0; i < nr; i++)
			if(roots[i].index == cur.index
			&& roots[i].size == cur.size
			&& memcmp(roots[i].hash, cur.hash, 32) == 0)
				return n;
		if(n >= max)
			return -1;
		sib.index = ftsibling(idx);
		if(ftdepth(sib.index) == 0){
			bi = sib.index / 2;
			if(bi >= target)
				return -1;
			if(hc_getraw_nolock(f, bi, &data, &len) < 0)
				return -1;
			sib.size = len;
			datahash(sib.hash, data, len);
			free(data);
		} else {
			if((st = srvnode(f, sib.index)) == nil)
				return -1;
			sib = *st;
		}
		nodes[n++] = sib;
		parenthash(par.hash, (HXNode*)&cur, (HXNode*)&sib);
		par.index = ftparent(idx);
		par.size = cur.size + sib.size;
		cur = par;
		idx = par.index;
	}
}

static int
srvproof(HCFeed *f, uvlong target, uvlong index, HCNode *nodes, int max)
{
	int r;

	hc_lock(f);
	r = srvproof0(f, target, index, nodes, max);
	hc_unlock(f);
	return r;
}

static void
srvnodearray(u8 **pp, u8 *end, HCNode *nodes, int n)
{
	u8 *p;
	int i;

	p = *pp;
	if(p + 32 > end)
		return;
	p += putuint(p, n);
	for(i = 0; i < n; i++){
		/* one node is at most two 9-byte uints plus its 32-byte hash */
		if(p + 18 + 32 > end){
			*pp = p;
			return;
		}
		p += putuint(p, nodes[i].index);
		p += putuint(p, nodes[i].size);
		memmove(p, nodes[i].hash, 32);
		p += 32;
	}
	*pp = p;
}

static void
srvblock(PMChan *chan, HCFeed *f, uvlong req, uvlong fork, uvlong index,
	uvlong target)
{
	HCNode nodes[128];
	u8 *data, *body, *p, *end;
	uvlong len;
	int n, o;

	body = mallocz(SMaxFrame, 1);
	if(body == nil)
		sysfatal("hypercore serve: %r");
	if(target == 0 || target > f->length)
		target = f->length;
	if(index >= target || hc_getraw(f, index, &data, &len) < 0){
		o = putuint(body, req);
		pm_send(chan, 4, body, o);	/* noData */
		free(body);
		return;
	}
	n = srvproof(f, target, index, nodes, nelem(nodes));
	if(srvdbg())
		fprint(2, "serve: proof block %llud -> %d nodes\n", index, n);
	if(n < 0)
		n = 0;
	p = body;
	end = body + SMaxFrame - 64;
	if((uvlong)(end - p) > 64 + len + (uvlong)n * 60 + 16){
		p += putuint(p, HXBlock);
		p += putuint(p, req);
		p += putuint(p, fork);
		p += putuint(p, index);
		p += putuint(p, len);
		memmove(p, data, len);
		p += len;
		srvnodearray(&p, end, nodes, n);
		pm_send(chan, 3, body, p - body);
	}
	free(data);
	free(body);
}

/* Peaks of the tree at `length`, not the feed's current peaks. */
static int
srvpeaks(HCFeed *f, uvlong length, HCNode *roots, int max)
{
	uvlong idx[64];
	HCNode *node;
	int n, i;

	n = fullroots(2*length, idx, nelem(idx));
	if(n <= 0 || n > max)
		return -1;
	for(i = 0; i < n; i++){
		node = srvnode(f, idx[i]);
		if(node == nil)
			return -1;
		roots[i] = *node;
	}
	return n;
}

/*
 * A checkout asks for the signed tree at an older length.  A writable seed
 * recomputes that tree from its stored nodes and signs it on demand; a
 * read-only copy without the secret answers with an empty upgrade so the
 * client fails immediately instead of waiting for a timeout.
 */
static void
srvmanifest(PMChan *chan, HCFeed *f, uvlong req)
{
	u8 *body, *p, mb[2048];
	int n;

	n = hc_manifest_bytes(f, mb, sizeof mb);
	if(n < 0)
		return;
	body = mallocz(32 + n, 1);
	if(body == nil)
		sysfatal("hypercore serve: %r");
	p = body;
	p += putuint(p, HXManFlag);
	p += putuint(p, req);
	p += putuint(p, f->fork);
	memmove(p, mb, n);
	p += n;
	pm_send(chan, 3, body, p - body);
	free(body);
}

static void
srvupgrade(PMChan *chan, HCFeed *f, uvlong req, uvlong fork,
	uvlong start, uvlong length)
{
	u8 *body, *p, *end;
	HCNode roots[64];
	u8 th[32], sig[HCSigMax];
	int n, have, siglen;
	uvlong signfork;

	hc_lock(f);
	if(start != 0 || length > f->length){
		hc_unlock(f);
		return;
	}
	n = 0;
	have = 0;
	siglen = 0;
	signfork = f->fork;
	if(length == f->length && f->nroots > 0){
		n = f->nroots;
		if(n > nelem(roots)){
			hc_unlock(f);
			return;
		}
		memmove(roots, f->roots, n * sizeof(HCNode));
		memmove(th, f->treehash, 32);
		siglen = f->siglen;
		memmove(sig, f->signature, siglen);
		have = siglen > 0;
	} else if(length > 0 && f->writable){
		n = srvpeaks(f, length, roots, nelem(roots));
		if(n <= 0){
			hc_unlock(f);
			return;
		}
		treehash(th, (HXNode*)roots, n);
		if(hc_sign_tree(f, th, length, signfork, sig, sizeof sig,
			&siglen) < 0){
			hc_unlock(f);
			return;
		}
		have = 1;
	}
	body = mallocz(64 + 128*(n+1) + siglen + 16, 1);
	if(body == nil)
		sysfatal("hypercore serve: %r");
	p = body;
	end = body + 64 + 128*(n+1) + siglen + 16 - 8;
	p += putuint(p, HXUpgrade);
	p += putuint(p, req);
	p += putuint(p, signfork);
	p += putuint(p, start);
	p += putuint(p, length);
	srvnodearray(&p, end, roots, n);
	p += putuint(p, 0);		/* additionalNodes */
	if(have){
		p += putuint(p, siglen);
		memmove(p, sig, siglen);
		p += siglen;
	} else
		p += putuint(p, 0);
	hc_unlock(f);
	pm_send(chan, 3, body, p - body);
	free(body);
}

static SLink*
srvlink(HXSrv *s, PMChan *c)
{
	int i;

	if(c->idlen != 32)
		return nil;
	for(i = 0; i < s->nlink; i++)
		if(memcmp(s->link[i].feed->discovery, c->id, 32) == 0)
			return &s->link[i];
	return nil;
}

static void
srvmsg(void *v, PMChan *c, int type, u8 *buf, int len)
{
	HXSrv *s;
	SLink *l;
	Rd r;
	uvlong flags, req, fork, index, start, length, maxmissing;

	s = v;
	if(srvdbg())
		fprint(2, "serve: msg type %d len %d\n", type, len);
	l = c->userdata;
	if(l == nil){
		if(srvdbg())
			fprint(2, "serve: msg on an unbound channel\n");
		return;
	}
	r.p = buf;
	r.n = len;
	switch(type){
	case 0:	/* sync */
		if(rdu(&r, &flags) < 0 || rdu(&r, &fork) < 0
		|| rdu(&r, &length) < 0 || rdu(&r, &flags) < 0)
			return;
		l->remoteLength = length;
		l->remoteFork = fork;
		srvsync(c, l->feed, l);
		return;
	case 1:	/* request */
		if(rdu(&r, &flags) < 0 || rdu(&r, &req) < 0 || rdu(&r, &fork) < 0)
			return;
		if(flags & HXBlock){
			if(rdu(&r, &index) < 0)
				return;
			rdu(&r, &maxmissing);
			srvblock(c, l->feed, req, fork, index, l->remoteLength);
		} else if(flags & HXUpgrade){
			if(rdu(&r, &start) < 0 || rdu(&r, &length) < 0)
				return;
			srvupgrade(c, l->feed, req, fork, start, length);
		} else if(flags & HXManFlag)
			srvmanifest(c, l->feed, req);
		return;
	}
}

static void
srvopen(void *v, PMChan *c, u8 *hs, int hslen)
{
	HXSrv *s;
	SLink *l;

	s = v;
	if(srvdbg())
		fprint(2, "serve: open hslen %d idlen %d\n", hslen, c->idlen);
	if((l = srvlink(s, c)) == nil){
		if(srvdbg())
			fprint(2, "serve: open for an unknown feed\n");
		return;
	}
	if(hx_onopen(&l->core, c, hs, hslen) < 0){
		if(srvdbg())
			fprint(2, "serve: open rejected: %s\n", l->core.err);
		s->bad = 1;
		return;
	}
	c->userdata = l;
	srvsync(l->core.chan, l->feed, l);
}

/*
 * A serve session is bounded: a peer cannot hold the single session forever
 * by staying idle, and a stalled transfer is dropped.  Both limits are
 * milliseconds and can be overridden for tests.
 */
enum {
	SrvIdleLimitMs	= 60000,
	SrvSessionLimitMs = 600000,
};

/*
 * Milliseconds from the environment; 0 means "no limit", so a long transfer
 * can disable the backstop without the zero-duration trap.
 */
static uvlong
srvlimitms(char *name, uvlong def)
{
	char *v;
	uvlong ms;

	v = getenv(name);
	if(v != nil && v[0] != '\0')
		ms = strtoll(v, nil, 10);
	else
		ms = def;
	werrstr("");	/* an absent optional env var is not an error */
	if(ms == 0)
		return ~0ULL;
	return ms * 1000000ULL;
}

/* The protocol proper, after the transport has set up tx/rx. */
/* Pick up appends from another writer and tell the peers on this session. */
static void
srvrefresh(HXSrv *s)
{
	SLink *l;
	int i;

	for(i = 0; i < s->nlink; i++){
		l = &s->link[i];
		if(hc_refresh(l->feed) > 0 && l->core.chan != nil)
			srvsync(l->core.chan, l->feed, l);
	}
}

static int
srvproto(HXSrv *s, HCFeed **feeds, int nfeeds, char *err, int errlen)
{
	uvlong start, last, now, idletmo, sessiontmo;
	int n, m, tag, i;

	if(nfeeds <= 0 || nfeeds > SMaxLinks){
		snprint(err, errlen, "serve: bad feed count");
		return -1;
	}
	s->nlink = nfeeds;
	s->frame = mallocz(SMaxFrame + 16, 1);
	s->plain = mallocz(SMaxFrame + 16, 1);
	if(s->frame == nil || s->plain == nil){
		snprint(err, errlen, "serve: %r");
		free(s->frame);
		free(s->plain);
		return -1;
	}
	for(i = 0; i < nfeeds; i++){
		s->link[i].feed = feeds[i];
		hx_setup(&s->link[i].core, &s->pm, feeds[i]->key, 0,
			s->ns.hash);
	}
	pm_init(&s->pm, srvwrite, s, srvopen, srvmsg, nil);
	for(i = 0; i < nfeeds; i++)
		hx_open(&s->link[i].core);

	idletmo = srvlimitms("o9hxidlems", SrvIdleLimitMs);
	sessiontmo = srvlimitms("o9hxsessionms", SrvSessionLimitMs);
	start = nsec();
	last = start;
	for(;;){
		if(s->stop != nil && *s->stop)
			break;
		now = nsec();
		if(now - start > sessiontmo){
			snprint(err, errlen, "serve: session deadline");
			break;
		}
		if(now - last > idletmo){
			snprint(err, errlen, "serve: session idle timeout");
			break;
		}
		n = srvframe(s);
		if(n == SrvIdle){
			srvrefresh(s);
			continue;
		}
		if(n < 0)
			break;
		last = now;
		if(srvdbg())
			fprint(2, "serve: frame %d\n", n);
		m = ss_pull(s->rx, s->plain, s->frame + 3, n - 3, &tag);
		if(m < 0)
			break;
		if(m == 0)
			continue;
		if(pm_recv(&s->pm, s->plain, m) < 0 || s->bad)
			break;
	}
	for(i = 0; i < nfeeds; i++)
		hx_free(&s->link[i].core);
	free(s->frame);
	free(s->plain);
	s->frame = nil;
	s->plain = nil;
	return 0;
}

static int
fdr(void *v, u8 *b, int n)
{
	int fd;

	fd = (int)(vlong)v;
	return readn(fd, b, n) == n ? 0 : -1;
}

static int
fdw(void *v, u8 *b, int n)
{
	return srvwriten((int)(vlong)v, b, n);
}

int
hx_serve(int fd, struct HCFeed *feed, char *err, int errlen)
{
	/*
	 * Keep the handshake and the protocol in one HXSrv: the handshake
	 * needs ns, and the protocol needs tx/rx from it.
	 */
	HXSrv *s;
	u8 seed[32], buf[1024];
	int ol;

	s = mallocz(sizeof *s, 1);
	if(s == nil){
		snprint(err, errlen, "serve: %r");
		return -1;
	}
	s->io.read = fdr;
	s->io.write = fdw;
	s->io.ctx = (void*)(vlong)fd;
	randombytes(seed, sizeof seed);
	ns_init(&s->ns, 0, seed, nil);
	s->tx = &s->ns.tx;
	s->rx = &s->ns.rx;
	if(srvhsframe(s, buf, sizeof buf, 0) < 0){
		snprint(err, errlen, "serve: handshake 1: %r");
		goto fail;
	}
	if(ns_write_handshake(&s->ns, buf, &ol) < 0
	|| srvwriteall(s, buf, ol) < 0){
		snprint(err, errlen, "serve: handshake 2: %r");
		goto fail;
	}
	if(srvhsframe(s, buf, sizeof buf, 0) < 0){
		snprint(err, errlen, "serve: handshake 3: %r");
		goto fail;
	}
	if(ns_write_id(&s->ns, buf, &ol) < 0
	|| srvwriteall(s, buf, ol) < 0){
		snprint(err, errlen, "serve: id write: %r");
		goto fail;
	}
	if(srvhsframe(s, buf, sizeof buf, 1) < 0){
		snprint(err, errlen, "serve: id read: %r");
		goto fail;
	}
	{
		HCFeed *f[1];
		int r;

		f[0] = feed;
		r = srvproto(s, f, 1, err, errlen);
		free(s);
		return r;
	}

fail:
	free(s);
	return -1;
}

int
hx_serve_drive(int fd, struct HCFeed *meta, struct HCFeed *blob,
	char *err, int errlen)
{
	HXSrv *s;
	u8 seed[32], buf[1024];
	HCFeed *f[2];
	int ol, r;

	s = mallocz(sizeof *s, 1);
	if(s == nil){
		snprint(err, errlen, "serve: %r");
		return -1;
	}
	s->io.read = fdr;
	s->io.write = fdw;
	s->io.ctx = (void*)(vlong)fd;
	randombytes(seed, sizeof seed);
	ns_init(&s->ns, 0, seed, nil);
	s->tx = &s->ns.tx;
	s->rx = &s->ns.rx;
	if(srvhsframe(s, buf, sizeof buf, 0) < 0
	|| ns_write_handshake(&s->ns, buf, &ol) < 0
	|| srvwriteall(s, buf, ol) < 0
	|| srvhsframe(s, buf, sizeof buf, 0) < 0
	|| ns_write_id(&s->ns, buf, &ol) < 0
	|| srvwriteall(s, buf, ol) < 0
	|| srvhsframe(s, buf, sizeof buf, 1) < 0){
		snprint(err, errlen, "serve: handshake: %r");
		free(s);
		return -1;
	}
	f[0] = meta;
	f[1] = blob;
	r = srvproto(s, f, 2, err, errlen);
	free(s);
	return r;
}

/*
 * The server read waits for the client, not for protocol progress: an idle
 * drive sends nothing between requests, and the transport's own acks keep
 * the session alive.  A short timeout here closed every connection that
 * paused for five seconds.  Ten minutes still reaps a session whose peer
 * vanished without closing.
 */
enum { SrvIdleMs = 2000 };

static int
udxr(void *v, u8 *b, int n)
{
	Udx *u;
	int got, m;

	u = v;
	got = 0;
	while(got < n){
		m = udx_read(u, b + got, n - got, SrvIdleMs);
		if(m < 0)
			return -1;
		if(m == 0){
			if(got == 0)
				return SrvIdle;	/* nothing yet */
			return -1;		/* a frame that stalls */
		}
		got += m;
	}
	return 0;
}

static int
udxw(void *v, u8 *b, int n)
{
	return udx_write(v, b, n) < 0 ? -1 : 0;
}

/*
 * Serve over a holepunched UDX stream.  The caller has done the Noise IK
 * handshake and the secretstream header exchange; tx/rx are the resulting
 * streams, and ns.hash is the handshake hash used by the capabilities.
 */
int
hx_serve_udx(void *uu, void *tx, void *rx, u8 hash[64],
	struct HCFeed **feeds, int nfeeds, int *stop, char *err, int errlen)
{
	HXSrv *s;
	int r;

	s = mallocz(sizeof *s, 1);
	if(s == nil){
		snprint(err, errlen, "serve: %r");
		return -1;
	}
	s->io.read = udxr;
	s->io.write = udxw;
	s->io.ctx = uu;
	s->tx = tx;
	s->rx = rx;
	s->stop = stop;
	memmove(s->ns.hash, hash, 64);
	r = srvproto(s, feeds, nfeeds, err, errlen);
	free(s);
	return r;
}

/* ======================================================================
 * A raw feed client over TCP, the counterpart of hx_serve.
 */

typedef struct HXFed HXFed;
struct HXFed {
	int	fd;
	NStream	ns;
	PM	pm;
	HXCore	core;
	u8	*frame;
	u8	*plain;
	uvlong	length;
	char	err[160];
};

static int
fedwrite(HXFed *c, u8 *buf, int len)
{
	u8 hdr[3], *out;
	int n;

	out = mallocz(len + 64, 1);
	if(out == nil)
		sysfatal("feed: %r");
	n = ss_push(&c->ns.tx, out, buf, len, SSMessage);
	if(n > 0){
		hdr[0] = n, hdr[1] = n >> 8, hdr[2] = n >> 16;
		if(srvwriten(c->fd, hdr, 3) < 0 || srvwriten(c->fd, out, n) < 0)
			n = -1;
	}
	free(out);
	return n < 0 ? -1 : 0;
}

static void
fedpmwrite(void *v, u8 *buf, int len)
{
	fedwrite(v, buf, len);
}

static int
fedframe(HXFed *c, u8 *buf, int max)
{
	int n;

	if(readn(c->fd, buf, 3) != 3)
		return -1;
	n = buf[0] | buf[1] << 8 | buf[2] << 16;
	if(n <= 0 || n > max - 3)
		return -1;
	if(readn(c->fd, buf + 3, n) != n)
		return -1;
	return n + 3;
}

static int
fedpump(void *v)
{
	HXFed *c;
	int n, m, tag;

	c = v;
	if((n = fedframe(c, c->frame, SMaxFrame + 3)) < 0)
		return -1;
	m = ss_pull(&c->ns.rx, c->plain, c->frame + 3, n - 3, &tag);
	if(m < 0)
		return -1;
	if(m == 0)
		return 0;
	return pm_recv(&c->pm, c->plain, m);
}

static void
fedopen(void *v, PMChan *ch, u8 *hs, int hl)
{
	HXFed *c;

	c = v;
	if(hx_onopen(&c->core, ch, hs, hl) < 0)
		snprint(c->err, sizeof c->err, "%s", c->core.err);
}

static void
fedmsg(void *v, PMChan *ch, int type, u8 *buf, int len)
{
	HXFed *c;

	c = v;
	if(hx_onmsg(&c->core, ch, type, buf, len) < 0)
		snprint(c->err, sizeof c->err, "sync message rejected");
}

static int
fedhs(int fd, u8 *buf, int max, NStream *ns, int id)
{
	int n;

	if(readn(fd, buf, 3) != 3)
		return -1;
	n = buf[0] | buf[1] << 8 | buf[2] << 16;
	if(n <= 0 || n > max - 3)
		return -1;
	if(readn(fd, buf + 3, n) != n)
		return -1;
	if(id)
		return ns_read_id(ns, buf, n + 3);
	return ns_read_handshake(ns, buf, n + 3);
}

void*
hx_feeddial(char *addr, u8 *key, char *err, int errlen)
{
	return hx_feeddial_enc(addr, key, nil, err, errlen);
}

void*
hx_feeddial_enc(char *addr, u8 *key, u8 *enckey, char *err, int errlen)
{
	HXFed *c;
	u8 seed[32], buf[1024];
	uvlong deadline;
	int ol, tries;

	c = mallocz(sizeof *c, 1);
	if(c == nil){
		snprint(err, errlen, "feed: %r");
		return nil;
	}
	c->frame = mallocz(SMaxFrame + 4, 1);
	c->plain = mallocz(SMaxFrame + 4, 1);
	if(c->frame == nil || c->plain == nil){
		snprint(err, errlen, "feed: %r");
		goto fail;
	}
	c->fd = dial(addr, nil, nil, nil);
	if(c->fd < 0){
		snprint(err, errlen, "feed: dial %s: %r", addr);
		goto fail;
	}
	randombytes(seed, sizeof seed);
	ns_init(&c->ns, 1, seed, nil);
	if(ns_write_handshake(&c->ns, buf, &ol) < 0 || srvwriten(c->fd, buf, ol) < 0
	|| fedhs(c->fd, buf, sizeof buf, &c->ns, 0) < 0
	|| ns_write_handshake(&c->ns, buf, &ol) < 0 || srvwriten(c->fd, buf, ol) < 0
	|| ns_write_id(&c->ns, buf, &ol) < 0 || srvwriten(c->fd, buf, ol) < 0
	|| fedhs(c->fd, buf, sizeof buf, &c->ns, 1) < 0){
		snprint(err, errlen, "feed: handshake: %r");
		goto fail;
	}
	hx_setup(&c->core, &c->pm, key, 1, c->ns.hash);
	if(enckey != nil)
		hx_set_encryption(&c->core, enckey);
	pm_init(&c->pm, fedpmwrite, c, fedopen, fedmsg, nil);
	hx_open(&c->core);
	c->core.pump = fedpump;
	c->core.pumpctx = c;

	deadline = nsec() + 60000000000ULL;
	for(tries = 0; c->core.remoteLength == 0 && !c->core.failed; tries++){
		if(nsec() > deadline){
			snprint(err, errlen, "feed: no sync");
			goto fail;
		}
		if(fedpump(c) < 0){
			snprint(err, errlen, "feed: sync: %s",
				c->err[0] ? c->err : "connection closed");
			goto fail;
		}
	}
	if(c->core.failed || c->core.remoteLength == 0){
		snprint(err, errlen, "feed: sync failed: %s", c->core.err);
		goto fail;
	}
	if(c->core.remoteHasManifest){
		u8 mk[32];

		hx_request_manifest(&c->core);
		for(tries = 0; !c->core.manDone && !c->core.failed
		&& nsec() < deadline; tries++)
			if(fedpump(c) < 0)
				break;
		if(!c->core.manDone){
			snprint(err, errlen, "feed: no manifest: %s", c->core.err);
			goto fail;
		}
		hx_manifest_key(mk, &c->core.man);
		if(memcmp(mk, c->core.key, 32) != 0){
			snprint(err, errlen, "feed: manifest key mismatch");
			goto fail;
		}
		hx_verify_use(&c->core, &c->core.man, 0);
	} else
		hx_verify_compat(&c->core);
	c->length = c->core.remoteLength;
	return c;

fail:
	if(c->fd > 0)
		close(c->fd);
	hx_free(&c->core);
	free(c->frame);
	free(c->plain);
	free(c);
	return nil;
}

static int
fedreadn(int fd, u8 *b, int n)
{
	int got, m;

	got = 0;
	while(got < n){
		m = read(fd, b + got, n - got);
		if(m <= 0)
			return -1;
		got += m;
	}
	return 0;
}

int
hx_feedblock(void *v, uvlong index, u8 **data, int *len)
{
	HXFed *c;
	u8 *blk;
	int n;

	c = v;
	if(c == nil || data == nil || len == nil)
		return -1;
	*data = nil;
	*len = 0;
	blk = hx_fetch(&c->core, index, &n);
	if(blk == nil)
		return -1;
	*data = mallocz(n, 1);
	if(*data == nil && n > 0)
		return -1;
	if(n > 0)
		memmove(*data, blk, n);
	*len = n;
	return 0;
}

uvlong
hx_feedlen(void *v)
{
	HXFed *c;

	c = v;
	return c == nil ? 0 : c->length;
}

void
hx_feedclose(void *v)
{
	HXFed *c;

	c = v;
	if(c == nil)
		return;
	if(c->fd > 0)
		close(c->fd);
	free(c->frame);
	free(c->plain);
	free(c);
}
