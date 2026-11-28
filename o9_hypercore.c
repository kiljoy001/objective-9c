#include <u.h>
#include <libc.h>
#ifdef HC_HOST
#include <sys/stat.h>
#endif
#ifndef HC_HOST
#ifndef MONO_PLAN9
#define MONO_PLAN9
#endif
#endif
#include "monocypher.h"
#include "tweetnacl_p9.h"
#include "o9_hypercore.h"

/*
 * A local, cryptographically real Hypercore-compatible feed.
 *
 * Layout:
 *   dir/key          64 hex chars (32-byte Ed25519 public key)
 *   dir/secret       128 hex chars (64-byte Ed25519 secret key)
 *   dir/enckey       64 hex chars (default-encryption key), if encrypted
 *   dir/enc          "1" marker, so a blind copy is not read as plaintext
 *   dir/data         concatenated block bytes
 *   dir/blocks       16-byte records: uint64le offset, uint64le length
 *   dir/tree         48-byte records: uint64le index, uint64le size, hash[32]
 *   dir/head.tab     key=value head: length, byteLength, fork, treeHash, signature
 *
 * Merkle hashing follows Hypercore:
 *   leaf   = BLAKE2b(0x00 || uint64le(len) || data)
 *   parent = BLAKE2b(0x01 || uint64le(sizeA+sizeB) || hashA || hashB)
 *   tree   = BLAKE2b(0x02 || (peak.hash || uint64le(peak.index) || uint64le(peak.size))*)
 *
 * Compat signing (raw Ed25519 key):
 *   signable = TREE_NAMESPACE || treeHash || uint64le(length) || uint64le(fork)
 */

static uchar treens[32];
static int treensready;
static uchar defencns[32];
static int defencready;

/*
 * Hypercore's default block encryption (lib/default-encryption.js):
 * a per-feed key derived from (namespace, feed key, encryption key), an
 * 8-byte blinded-fork prefix, and XSalsa20 with nonce = index || blinded
 * fork.  A peer that has the feed key but not the encryption key can still
 * verify the tree (the hash covers the ciphertext) and cannot read a block.
 */
enum {
	EncPad = 8,
	EncNonce = 24,
};

static void
put64le(uchar *p, uvlong v)
{
	int i;

	for(i = 0; i < 8; i++)
		p[i] = (v >> (8*i)) & 0xff;
}

static uvlong
get64le(uchar *p)
{
	uvlong v;
	int i;

	v = 0;
	for(i = 7; i >= 0; i--)
		v = (v << 8) | p[i];
	return v;
}

static void
tohex(uchar *b, int n, char *o)
{
	static char h[] = "0123456789abcdef";
	int i;

	for(i = 0; i < n; i++){
		o[2*i] = h[b[i] >> 4];
		o[2*i+1] = h[b[i] & 15];
	}
	o[2*n] = 0;
}

static int
fromhex(char *h, uchar *o, int n)
{
	int i, hi, lo;
	char c;

	if(h == nil)
		return -1;
	for(i = 0; i < n; i++){
		c = h[2*i];
		if(c >= '0' && c <= '9') hi = c - '0';
		else if(c >= 'a' && c <= 'f') hi = c - 'a' + 10;
		else if(c >= 'A' && c <= 'F') hi = c - 'A' + 10;
		else return -1;
		c = h[2*i+1];
		if(c >= '0' && c <= '9') lo = c - '0';
		else if(c >= 'a' && c <= 'f') lo = c - 'a' + 10;
		else if(c >= 'A' && c <= 'F') lo = c - 'A' + 10;
		else return -1;
		o[i] = (hi << 4) | lo;
	}
	return 0;
}

/* The host build links its own randombytes (o9c/test/host_randombytes.c). */
#ifndef O9_PLAN9PORT
void
randombytes(u8 *p, u64 n)
{
	int fd, m, got;
	uchar *q;

	fd = open("/dev/random", OREAD);
	if(fd < 0){
		memset(p, 0, n);
		return;
	}
	q = p;
	got = 0;
	while(got < (int)n){
		m = read(fd, q, n - got);
		if(m <= 0)
			break;
		q += m;
		got += m;
	}
	close(fd);
	if(got < (int)n)
		memset(p + got, 0, n - got);
}
#endif

static void
inittreens(void)
{
	uchar base[32], buf[33];

	if(treensready)
		return;
	crypto_blake2b(base, 32, (uchar*)"hypercore", 9);
	memmove(buf, base, 32);
	buf[32] = 0;
	crypto_blake2b(treens, 32, buf, 33);
	treensready = 1;
}

static void
initdefenc(void)
{
	uchar base[32], buf[33];

	if(defencready)
		return;
	crypto_blake2b(base, 32, (uchar*)"hypercore", 9);
	memmove(buf, base, 32);
	buf[32] = 5;	/* DEFAULT_ENCRYPTION in caps.namespace('hypercore', 6) */
	crypto_blake2b(defencns, 32, buf, 33);
	defencready = 1;
}

static void
feedkeys(HCFeed *f, uchar block[32], uchar blind[32])
{
	crypto_blake2b_ctx c;

	if(!f->enc)
		return;
	initdefenc();
	crypto_blake2b_init(&c, 32);
	crypto_blake2b_update(&c, defencns, 32);
	crypto_blake2b_update(&c, f->key, 32);
	crypto_blake2b_update(&c, f->enckey, 32);
	crypto_blake2b_final(&c, block);
	crypto_blake2b(blind, 32, block, 32);
}

static int
encblock(HCFeed *f, uvlong index, uchar *plain, uvlong n,
	uchar **out, uvlong *outn)
{
	uchar block[32], blind[32], nonce[EncNonce], pad[EncPad], *b;

	if(!f->enc){
		b = mallocz(n + 1, 1);
		if(b == nil && n != 0)
			return -1;
		if(n > 0)
			memmove(b, plain, n);
		*out = b;
		*outn = n;
		return 0;
	}
	feedkeys(f, block, blind);
	put64le(pad, f->fork);
	memset(nonce, 0, sizeof nonce);
	put64le(nonce, index);
	crypto_stream_xor(pad, pad, EncPad, nonce, blind);
	memmove(nonce + EncPad, pad, EncPad);

	b = mallocz(EncPad + n + 1, 1);
	if(b == nil)
		return -1;
	memmove(b, pad, EncPad);
	if(n > 0){
		memmove(b + EncPad, plain, n);
		crypto_stream_xor(b + EncPad, b + EncPad, n, nonce, block);
	}
	*out = b;
	*outn = n + EncPad;
	return 0;
}

static int
decblock(HCFeed *f, uvlong index, uchar *cipher, uvlong n,
	uchar **out, uvlong *outn)
{
	uchar block[32], blind[32], nonce[EncNonce], *b;

	if(!f->enc){
		b = mallocz(n + 1, 1);
		if(b == nil && n != 0)
			return -1;
		if(n > 0)
			memmove(b, cipher, n);
		*out = b;
		*outn = n;
		return 0;
	}
	if(n < EncPad){
		werrstr("encrypted block is shorter than its padding");
		return -1;
	}
	feedkeys(f, block, blind);
	USED(blind);
	memset(nonce, 0, sizeof nonce);
	put64le(nonce, index);
	memmove(nonce + EncPad, cipher, EncPad);
	b = mallocz(n - EncPad + 1, 1);
	if(b == nil)
		return -1;
	if(n > EncPad)
		crypto_stream_xor(b, cipher + EncPad, n - EncPad, nonce, block);
	*out = b;
	*outn = n - EncPad;
	return 0;
}

static int nodeinprefix(HCNode*, uvlong);

static uchar manns[32], defsignerns[32], hyperdrivens[32];
static int mannsready;

static void
initmanns(void)
{
	uchar base[32], buf[33];

	if(mannsready)
		return;
	crypto_blake2b(base, 32, (uchar*)"hypercore", 9);
	memmove(buf, base, 32);
	buf[32] = 3;			/* MANIFEST namespace */
	crypto_blake2b(manns, 32, buf, 33);
	buf[32] = 4;			/* DEFAULT_NAMESPACE for signers */
	crypto_blake2b(defsignerns, 32, buf, 33);
	crypto_blake2b(base, 32, (uchar*)"hyperdrive", 10);
	memmove(buf, base, 32);
	buf[32] = 0;			/* hyperdrive/BLOBS */
	crypto_blake2b(hyperdrivens, 32, buf, 33);
	mannsready = 1;
}

static int
mput(uchar *p, uvlong n)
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
mget(uchar *b, int n, int *o, uvlong *v)
{
	uvlong x;
	int i, m;

	if(*o >= n)
		return -1;
	if(b[*o] <= 0xfc){
		*v = b[(*o)++];
		return 0;
	}
	if(b[*o] == 0xfd){
		if(n - *o < 3) return -1;
		*v = b[*o+1] | b[*o+2] << 8;
		m = 3;
	} else if(b[*o] == 0xfe){
		if(n - *o < 5) return -1;
		x = 0;
		for(i = 0; i < 4; i++)
			x |= (uvlong)b[*o+1+i] << (8*i);
		*v = x;
		m = 5;
	} else {
		if(n - *o < 9) return -1;
		x = 0;
		for(i = 0; i < 8; i++)
			x |= (uvlong)b[*o+1+i] << (8*i);
		*v = x;
		m = 9;
	}
	*o += m;
	return 0;
}

int
hc_has_manifest(HCFeed *f)
{
	return f != nil && f->hasman;
}

int
hc_manifest_bytes_of(HCManifest *m, uchar *out, int max)
{
	int o, i;

	o = 0;
	o += mput(out + o, m->version);
	o += mput(out + o, m->allowPatch ? 1 : 0);
	o += mput(out + o, 0);		/* blake2b */
	o += mput(out + o, m->quorum);
	o += mput(out + o, m->nsigners);
	for(i = 0; i < m->nsigners; i++){
		if(o + 66 > max)
			return -1;
		o += mput(out + o, 0);	/* ed25519 */
		memmove(out + o, m->signers[i].ns, 32);
		o += 32;
		memmove(out + o, m->signers[i].pk, 32);
		o += 32;
	}
	return o;
}

int
hc_manifest_bytes(HCFeed *f, uchar *out, int max)
{
	if(!f->hasman)
		return -1;
	return hc_manifest_bytes_of(&f->man, out, max);
}

static int
hc_manifest_parse(uchar *b, int n, HCManifest *m)
{
	uvlong version, flags, hash, quorum, nsig, sig, x;
	int o, i;

	o = 0;
	if(mget(b, n, &o, &version) < 0 || version == 0)
		return -1;
	if(mget(b, n, &o, &flags) < 0 || mget(b, n, &o, &hash) < 0
	|| mget(b, n, &o, &quorum) < 0 || mget(b, n, &o, &nsig) < 0)
		return -1;
	if(hash != 0 || quorum == 0 || nsig == 0 || nsig > 16)
		return -1;
	memset(m, 0, sizeof *m);
	m->version = version;
	m->allowPatch = flags & 1;
	m->quorum = quorum;
	m->nsigners = nsig;
	m->signers = mallocz(nsig * sizeof(HCMSigner), 1);
	if(m->signers == nil)
		return -1;
	for(i = 0; i < (int)nsig; i++){
		if(mget(b, n, &o, &sig) < 0 || sig != 0 || n - o < 64){
			free(m->signers);
			m->signers = nil;
			return -1;
		}
		memmove(m->signers[i].ns, b + o, 32);
		o += 32;
		memmove(m->signers[i].pk, b + o, 32);
		o += 32;
	}
	/* prologue/linked/userData flags are rejected for now */
	if(flags & ~1){
		free(m->signers);
		m->signers = nil;
		return -1;
	}
	USED(x);
	return o;
}

void
hc_manifest_hash_of(HCManifest *m, uchar out[32])
{
	uchar buf[2048];
	int n;

	initmanns();
	memmove(buf, manns, 32);
	n = hc_manifest_bytes_of(m, buf + 32, sizeof buf - 32);
	if(n < 0)
		memset(buf + 32, 0, 32), n = 0;
	crypto_blake2b(out, 32, buf, 32 + n);
}

void
hc_content_signer_ns(uchar out[32], uchar meta_key[32], uchar ns[32])
{
	uchar buf[96];

	initmanns();
	memmove(buf, hyperdrivens, 32);
	memmove(buf + 32, meta_key, 32);
	memmove(buf + 64, ns, 32);
	crypto_blake2b(out, 32, buf, 96);
}

static void
hc_manifest_hash(HCFeed *f, uchar out[32])
{
	hc_manifest_hash_of(&f->man, out);
}

static int
sigverify(uchar *sig, uchar *msg, int mlen, uchar pk[32])
{
	uchar sm[144], out[144];
	u64 outlen;
	int r;

	if(mlen + 64 > (int)sizeof sm)
		return -1;
	memmove(sm, sig, 64);
	memmove(sm + 64, msg, mlen);
	r = crypto_sign_open(out, &outlen, sm, 64 + mlen, pk);
	return r == 0 && outlen == (u64)mlen ? 0 : -1;
}

static int
verify_manifest_head(HCFeed *f)
{
	uchar mh[32], msg[80], *p;
	uvlong nproof, signer, patch, count;
	int o, i, ok, seen[16];

	if(!f->hasman || f->siglen <= 0)
		return -1;
	hc_manifest_hash(f, mh);
	memmove(msg, mh, 32);
	memmove(msg + 32, f->treehash, 32);
	put64le(msg + 64, f->length);
	put64le(msg + 72, f->fork);
	p = f->signature;
	o = f->siglen;
	memset(seen, 0, sizeof seen);
	ok = 0;
	{
		int q = 0;
		if(mget(p, o, &q, &nproof) < 0 || nproof > 16)
			return -1;
		o = q;
	}
	for(i = 0; i < (int)nproof; i++){
		uchar *sp;

		if(mget(p, f->siglen, &o, &signer) < 0 || o + 64 > f->siglen)
			return -1;
		sp = p + o;
		o += 64;
		if(mget(p, f->siglen, &o, &patch) < 0)
			return -1;
		USED(patch);
		if(signer < (uvlong)f->man.nsigners && !seen[signer]
		&& sigverify(sp, msg, 80, f->man.signers[signer].pk) == 0){
			seen[signer] = 1;
			ok++;
		}
	}
	if(mget(p, f->siglen, &o, &count) < 0 || count > 128)
		return -1;
	for(i = 0; i < (int)count; i++){
		uvlong idx, size;
		if(mget(p, f->siglen, &o, &idx) < 0 || mget(p, f->siglen, &o, &size) < 0
		|| f->siglen - o < 32)
			return -1;
		o += 32;
	}
	return ok >= (int)f->man.quorum ? 0 : -1;
}

int
hc_verify_patch(HCFeed *f, uchar *sig, int siglen, uvlong from)
{
	uchar mh[32], msg[80];
	uvlong nproof, signer, patch, count, plen;
	int o, i, ok, seen[16];

	if(!f->hasman || sig == nil || siglen <= 0 || from > f->length)
		return -1;
	hc_manifest_hash(f, mh);
	memmove(msg, mh, 32);
	memmove(msg + 32, f->treehash, 32);
	put64le(msg + 64, f->length);
	put64le(msg + 72, f->fork);
	plen = f->length - from;
	o = 0;
	memset(seen, 0, sizeof seen);
	ok = 0;
	if(mget(sig, siglen, &o, &nproof) < 0 || nproof == 0 || nproof > 16)
		return -1;
	for(i = 0; i < (int)nproof; i++){
		uchar *sp;

		if(mget(sig, siglen, &o, &signer) < 0 || o + 64 > siglen)
			return -1;
		sp = sig + o;
		o += 64;
		if(mget(sig, siglen, &o, &patch) < 0 || patch != plen)
			return -1;
		if(signer < (uvlong)f->man.nsigners && !seen[signer]
		&& sigverify(sp, msg, 80, f->man.signers[signer].pk) == 0){
			seen[signer] = 1;
			ok++;
		}
	}
	if(mget(sig, siglen, &o, &count) < 0 || count > 65536)
		return -1;
	for(i = 0; i < (int)count; i++){
		uvlong idx, size;

		if(mget(sig, siglen, &o, &idx) < 0
		|| mget(sig, siglen, &o, &size) < 0
		|| siglen - o < 32)
			return -1;
		o += 32;
	}
	if(plen > 0 && count == 0)
		return -1;
	return ok >= (int)f->man.quorum ? 0 : -1;
}

static void
leafhash(uchar *data, uvlong n, uchar out[32])
{
	uchar *buf;

	buf = mallocz(9 + n, 1);
	if(buf == nil){
		memset(out, 0, 32);
		return;
	}
	buf[0] = 0;
	put64le(buf + 1, n);
	if(n)
		memmove(buf + 9, data, n);
	crypto_blake2b(out, 32, buf, 9 + n);
	free(buf);
}

static void
parenthash(HCNode *a, HCNode *b, uchar out[32])
{
	uchar buf[73];
	HCNode *t;

	if(a->index > b->index){
		t = a;
		a = b;
		b = t;
	}
	buf[0] = 1;
	put64le(buf + 1, a->size + b->size);
	memmove(buf + 9, a->hash, 32);
	memmove(buf + 41, b->hash, 32);
	crypto_blake2b(out, 32, buf, 73);
}

static void
treehash(HCNode *roots, int nroots, uchar out[32])
{
	uchar *buf, *p;
	int i;

	buf = mallocz(1 + 48*nroots, 1);
	if(buf == nil){
		memset(out, 0, 32);
		return;
	}
	p = buf;
	*p++ = 2;
	for(i = 0; i < nroots; i++){
		memmove(p, roots[i].hash, 32);
		p += 32;
		put64le(p, roots[i].index);
		p += 8;
		put64le(p, roots[i].size);
		p += 8;
	}
	crypto_blake2b(out, 32, buf, p - buf);
	free(buf);
}

static void
discoverykey(uchar key[32], uchar out[32])
{
	crypto_blake2b_keyed(out, 32, key, 32, (uchar*)"hypercore", 9);
}

int
hc_sign_tree(HCFeed *f, uchar th[32], uvlong length, uvlong fork,
	uchar *out, int max, int *outlen)
{
	uchar msg[80], sm[144], mh[32];
	u64 smlen;
	int i, o, avail;

	if(!f->hasman){
		inittreens();
		memmove(msg, treens, 32);
		memmove(msg + 32, th, 32);
		put64le(msg + 64, length);
		put64le(msg + 72, fork);
		crypto_sign(sm, &smlen, msg, 80, f->seckey);
		if(max < 64)
			return -1;
		memmove(out, sm, 64);
		if(outlen != nil)
			*outlen = 64;
		return 0;
	}

	/* v1 manifest: every available signer signs the new tree head. */
	initmanns();
	hc_manifest_hash(f, mh);
	memmove(msg, mh, 32);
	memmove(msg + 32, th, 32);
	put64le(msg + 64, length);
	put64le(msg + 72, fork);
	avail = 0;
	for(i = 0; i < f->man.nsigners; i++)
		if(f->man.signers[i].hask)
			avail++;
	if(avail < (int)f->man.quorum || avail > 16)
		return -1;
	o = 0;
	if(max < 16 + avail * 80 + 8)
		return -1;
	o += mput(out + o, avail);
	for(i = 0; i < f->man.nsigners; i++){
		if(!f->man.signers[i].hask)
			continue;
		o += mput(out + o, i);
		crypto_sign(sm, &smlen, msg, 80, f->man.signers[i].sk);
		memmove(out + o, sm, 64);
		o += 64;
		o += mput(out + o, 0);	/* no patch */
	}
	o += mput(out + o, 0);		/* patch node array */
	if(outlen != nil)
		*outlen = o;
	return 0;
}

int
hc_sign_patch(HCFeed *f, uvlong from, uchar *out, int max, int *outlen)
{
	uchar msg[80], sm[144], mh[32];
	u64 smlen;
	uvlong i, patch;
	int j, o, avail, count;

	if(!f->hasman || from > f->length)
		return -1;
	hc_manifest_hash(f, mh);
	memmove(msg, mh, 32);
	memmove(msg + 32, f->treehash, 32);
	put64le(msg + 64, f->length);
	put64le(msg + 72, f->fork);
	avail = 0;
	for(j = 0; j < f->man.nsigners; j++)
		if(f->man.signers[j].hask)
			avail++;
	if(avail < (int)f->man.quorum || avail > 16)
		return -1;
	patch = f->length - from;
	count = 0;
	for(i = 0; i < (uvlong)f->nnodes; i++)
		if(nodeinprefix(&f->nodes[i], f->length))
			count++;
	if(max < 16 + avail * 80 + 10 + count * 50)
		return -1;
	o = 0;
	o += mput(out + o, avail);
	for(j = 0; j < f->man.nsigners; j++){
		if(!f->man.signers[j].hask)
			continue;
		o += mput(out + o, j);
		crypto_sign(sm, &smlen, msg, 80, f->man.signers[j].sk);
		memmove(out + o, sm, 64);
		o += 64;
		o += mput(out + o, patch);
	}
	o += mput(out + o, count);
	for(i = 0; i < (uvlong)f->nnodes; i++){
		HCNode *n = &f->nodes[i];

		if(!nodeinprefix(n, f->length))
			continue;
		o += mput(out + o, n->index);
		o += mput(out + o, n->size);
		memmove(out + o, n->hash, 32);
		o += 32;
	}
	if(outlen != nil)
		*outlen = o;
	return 0;
}

static void
signhead(HCFeed *f)
{
	if(hc_sign_tree(f, f->treehash, f->length, f->fork,
		f->signature, HCSigMax, &f->siglen) < 0)
		f->siglen = 0;
}

static int
verifyhead(uchar key[32], uchar treehash[32], uvlong length, uvlong fork,
	uchar sig[64])
{
	uchar msg[80], sm[144], out[144];
	u64 smlen, mlen;

	inittreens();
	memmove(msg, treens, 32);
	memmove(msg + 32, treehash, 32);
	put64le(msg + 64, length);
	put64le(msg + 72, fork);
	memmove(sm, sig, 64);
	memmove(sm + 64, msg, 80);
	smlen = 144;
	if(crypto_sign_open(out, &mlen, sm, smlen, key) != 0)
		return -1;
	return 0;
}

static uvlong
flatdepth(uvlong index)
{
	uvlong d;

	d = 0;
	index++;
	while((index & 1) == 0){
		d++;
		index >>= 1;
	}
	return d;
}

static uvlong
flatoffset(uvlong index, uvlong depth)
{
	if((index & 1) == 0)
		return index / 2;
	return (((index + 1) >> depth) - 1) / 2;
}

static uvlong
flatindex(uvlong depth, uvlong offset)
{
	return (1 + 2*offset) * ((uvlong)1 << depth) - 1;
}

static int
fullroots(uvlong index, uvlong *out, int max)
{
	uvlong offset, factor;
	int n;

	if(index & 1)
		return -1;
	index /= 2;
	offset = 0;
	factor = 1;
	n = 0;
	while(index != 0 && n < max){
		while(factor * 2 <= index)
			factor *= 2;
		out[n++] = offset + factor - 1;
		offset += 2*factor;
		index -= factor;
		factor = 1;
	}
	return n;
}

static void
pathjoin(char *buf, int n, char *dir, char *name)
{
	snprint(buf, n, "%s/%s", dir, name);
}

static int
readall(char *path, uchar **out, uvlong *len)
{
	int fd, m;
	uvlong n, got;
	uchar *b;

	fd = open(path, OREAD);
	if(fd < 0)
		return -1;
	n = seek(fd, 0, 2);
	if(n < 0){
		close(fd);
		return -1;
	}
	if(seek(fd, 0, 0) < 0){
		close(fd);
		return -1;
	}
	b = mallocz(n + 1, 1);
	if(b == nil){
		close(fd);
		return -1;
	}
	for(got = 0; got < n; got += m){
		m = read(fd, b + got, n - got);
		if(m <= 0){
			free(b);
			close(fd);
			return -1;
		}
	}
	close(fd);
	b[n] = 0;
	*out = b;
	*len = n;
	return 0;
}

static int
writeallmode(char *path, uchar *buf, uvlong len, ulong mode)
{
	int fd, m;
	uvlong got;

	fd = create(path, OWRITE, mode);
	if(fd < 0)
		return -1;
	got = 0;
	while(got < len){
		m = write(fd, buf + got, len - got);
		if(m <= 0){
			close(fd);
			return -1;
		}
		got += m;
	}
	close(fd);
	return 0;
}

static int
writeall(char *path, uchar *buf, uvlong len)
{
	return writeallmode(path, buf, len, 0666);
}

static int
appendall(char *path, uchar *buf, uvlong len)
{
	int fd, m;
	uvlong got;

	fd = open(path, OWRITE);
	if(fd < 0)
		return -1;
	if(seek(fd, 0, 2) < 0){
		close(fd);
		return -1;
	}
	got = 0;
	while(got < len){
		m = write(fd, buf + got, len - got);
		if(m <= 0){
			close(fd);
			return -1;
		}
		got += m;
	}
	close(fd);
	return 0;
}

static char*
getkv(char *text, char *key)
{
	char *p, *e;
	int n;

	n = strlen(key);
	for(p = text; p != nil && *p != 0; p = e){
		e = strchr(p, '\n');
		if(e == nil)
			e = p + strlen(p);
		if(strncmp(p, key, n) == 0 && p[n] == '=')
			return smprint("%.*s", (int)(e - (p + n + 1)), p + n + 1);
		if(*e == 0)
			break;
		e++;
	}
	return nil;
}

static int
grownodes(HCFeed *f, int need)
{
	HCNode *n;
	int cap;

	if(f->nnodes + need <= f->mnodes)
		return 0;
	cap = f->mnodes ? f->mnodes : 64;
	while(cap < f->nnodes + need)
		cap *= 2;
	n = realloc(f->nodes, cap * sizeof(HCNode));
	if(n == nil)
		return -1;
	f->nodes = n;
	f->mnodes = cap;
	return 0;
}

static HCNode*
addnode(HCFeed *f, HCNode *n)
{
	if(grownodes(f, 1) < 0)
		return nil;
	f->nodes[f->nnodes] = *n;
	return &f->nodes[f->nnodes++];
}

static HCNode*
findnode(HCFeed *f, uvlong index)
{
	int i;

	for(i = 0; i < f->nnodes; i++)
		if(f->nodes[i].index == index)
			return &f->nodes[i];
	return nil;
}

static int
growroots(HCFeed *f, int need)
{
	HCNode *n;
	int cap;

	if(f->nroots + need <= f->mroots)
		return 0;
	cap = f->mroots ? f->mroots : 16;
	while(cap < f->nroots + need)
		cap *= 2;
	n = realloc(f->roots, cap * sizeof(HCNode));
	if(n == nil)
		return -1;
	f->roots = n;
	f->mroots = cap;
	return 0;
}

static int
addroot(HCFeed *f, HCNode *n)
{
	if(growroots(f, 1) < 0)
		return -1;
	f->roots[f->nroots++] = *n;
	return 0;
}

static int
loadroots(HCFeed *f)
{
	uvlong idx[128];
	int n, i;
	HCNode *node;

	n = fullroots(2 * f->length, idx, nelem(idx));
	if(n < 0)
		return -1;
	f->nroots = 0;
	for(i = 0; i < n; i++){
		node = findnode(f, idx[i]);
		if(node == nil)
			return -1;
		if(addroot(f, node) < 0)
			return -1;
	}
	return 0;
}

static int
savehead(HCFeed *f)
{
	char path[600], *key, *disc, *th, *sig, *text;

	pathjoin(path, sizeof path, f->dir, "head.tab");
	key = mallocz(65, 1);
	disc = mallocz(65, 1);
	th = mallocz(65, 1);
	sig = mallocz(2 * (f->siglen > 0 ? f->siglen : 1) + 1, 1);
	if(key == nil || disc == nil || th == nil || sig == nil){
		free(key); free(disc); free(th); free(sig);
		return -1;
	}
	tohex(f->key, 32, key);
	tohex(f->discovery, 32, disc);
	tohex(f->treehash, 32, th);
	tohex(f->signature, f->siglen, sig);
	text = smprint("schema=hypercore\n"
		"key=%s\n"
		"discovery=%s\n"
		"length=%llud\n"
		"byteLength=%llud\n"
		"fork=%llud\n"
		"treeHash=%s\n"
		"signature=%s\n",
		key, disc, f->length, f->bytelen, f->fork, th, sig);
	free(key); free(disc); free(th); free(sig);
	if(text == nil)
		return -1;
	{
		int r = writeall(path, (uchar*)text, strlen(text));
		free(text);
		return r;
	}
}

static int
loadhead(HCFeed *f)
{
	char path[600], *text, *v;
	uvlong len;

	pathjoin(path, sizeof path, f->dir, "head.tab");
	if(readall(path, (uchar**)&text, &len) < 0){
		werrstr("invalid feed head: head.tab");
		return -1;
	}
	v = getkv(text, "key");
	if(v == nil || fromhex(v, f->key, 32) < 0){
		werrstr("invalid feed head: key");
		free(v); free(text); return -1;
	}
	free(v);
	v = getkv(text, "discovery");
	if(v == nil || fromhex(v, f->discovery, 32) < 0){
		werrstr("invalid feed head: discovery");
		free(v); free(text); return -1;
	}
	free(v);
	v = getkv(text, "length");
	if(v == nil){ werrstr("invalid feed head: length"); free(text); return -1; }
	f->length = strtoull(v, nil, 10);
	free(v);
	v = getkv(text, "byteLength");
	if(v == nil){ werrstr("invalid feed head: byteLength"); free(text); return -1; }
	f->bytelen = strtoull(v, nil, 10);
	free(v);
	v = getkv(text, "fork");
	if(v == nil){ werrstr("invalid feed head: fork"); free(text); return -1; }
	f->fork = strtoull(v, nil, 10);
	free(v);
	v = getkv(text, "treeHash");
	if(v == nil || fromhex(v, f->treehash, 32) < 0){
		werrstr("invalid feed head: treeHash");
		free(v); free(text); return -1;
	}
	free(v);
	v = getkv(text, "signature");
	if(v == nil){ werrstr("invalid feed head: signature"); free(text); return -1; }
	{
		int sl = strlen(v);
		int sr = fromhex(v, f->signature, sl / 2);

		if(sl % 2 != 0 || sl / 2 > HCSigMax || sr < 0){
			werrstr("invalid feed head: signature");
			free(v);
			free(text);
			return -1;
		}
		f->siglen = sl / 2;
	}
	free(v);
	free(text);
	discoverykey(f->key, f->discovery);
	return 0;
}

static int
loadblocks(HCFeed *f)
{
	char path[600];
	uchar *b;
	uvlong n;
	int count, i;

	pathjoin(path, sizeof path, f->dir, "blocks");
	if(readall(path, &b, &n) < 0)
		return -1;
	if(n % 16 != 0){
		free(b);
		return -1;
	}
	count = n / 16;
	if((uvlong)count != f->length){
		free(b);
		return -1;
	}
	f->boff = mallocz(count * sizeof(uvlong), 1);
	f->blen = mallocz(count * sizeof(uvlong), 1);
	if((f->boff == nil || f->blen == nil) && count != 0){
		free(b);
		return -1;
	}
	for(i = 0; i < count; i++){
		f->boff[i] = get64le(b + 16*i);
		f->blen[i] = get64le(b + 16*i + 8);
	}
	free(b);
	return 0;
}

static int
loadtree(HCFeed *f)
{
	char path[600];
	uchar *b;
	uvlong n;
	int count, i;

	pathjoin(path, sizeof path, f->dir, "tree");
	if(readall(path, &b, &n) < 0)
		return -1;
	if(n % 48 != 0){
		free(b);
		return -1;
	}
	count = n / 48;
	f->nodes = mallocz(count * sizeof(HCNode), 1);
	if(f->nodes == nil && count != 0){
		free(b);
		return -1;
	}
	f->mnodes = count;
	f->nnodes = count;
	for(i = 0; i < count; i++){
		f->nodes[i].index = get64le(b + 48*i);
		f->nodes[i].size = get64le(b + 48*i + 8);
		memmove(f->nodes[i].hash, b + 48*i + 16, 32);
	}
	free(b);
	return 0;
}

static int
readblock(HCFeed *f, uvlong index, uchar **data, uvlong *len)
{
	char path[600];
	uchar *b;
	uvlong off, l;
	int fd, m;
	uvlong got;

	if(index >= f->length)
		return -1;
	off = f->boff[index];
	l = f->blen[index];
	pathjoin(path, sizeof path, f->dir, "data");
	fd = open(path, OREAD);
	if(fd < 0)
		return -1;
	if(seek(fd, off, 0) < 0){
		close(fd);
		return -1;
	}
	b = mallocz(l + 1, 1);
	if(b == nil){
		close(fd);
		return -1;
	}
	for(got = 0; got < l; got += m){
		m = read(fd, b + got, l - got);
		if(m <= 0){
			free(b);
			close(fd);
			return -1;
		}
	}
	close(fd);
	b[l] = 0;
	*data = b;
	*len = l;
	return 0;
}

int
hc_create(HCFeed **fp, char *dir)
{
	uchar seed[32];

	randombytes(seed, 32);
	return hc_create_seed(fp, dir, seed);
}

static int
writeenckey(HCFeed *f)
{
	char path[600], hex[65];

	tohex(f->enckey, 32, hex);
	pathjoin(path, sizeof path, f->dir, "enckey");
	if(writeallmode(path, (uchar*)hex, 64, 0600) < 0)
		return -1;
	/* The marker remains when a blind copy omits enckey, so appends and
	 * local reads fail instead of silently treating ciphertext as data. */
	pathjoin(path, sizeof path, f->dir, "enc");
	return writeall(path, (uchar*)"1", 1);
}

int
hc_create_seed_enc(HCFeed **fp, char *dir, uchar seed[32], uchar enckey[32])
{
	HCFeed *f;

	*fp = nil;
	if(hc_create_seed(&f, dir, seed) < 0)
		return -1;
	f->enc = 1;
	f->haskey = 1;
	memmove(f->enckey, enckey, 32);
	if(writeenckey(f) < 0){
		hc_close(f);
		return -1;
	}
	*fp = f;
	return 0;
}

/*
 * Create a feed whose stored blocks are Hypercore default-encrypted.  The
 * encryption key is generated here and kept next to the secret: opening the
 * directory later loads it, so the same publisher can append without being
 * handed the key again.  Peers need it separately; it is the other half of
 * the drive's read capability.
 */
int
hc_create_enc(HCFeed **fp, char *dir)
{
	uchar seed[32], ek[32];

	randombytes(seed, 32);
	randombytes(ek, 32);
	return hc_create_seed_enc(fp, dir, seed, ek);
}

int
hc_create_manifest_full(HCFeed **fp, char *dir, HCManifest *m, uchar **seeds,
	uchar *enckey)
{
	HCFeed *f;
	uchar mh[32], buf[2048];
	char path[600], sp[600], keyhex[65], skhex[129];
	int i, n, dfd;

	*fp = nil;
	if(m == nil || m->nsigners <= 0 || m->nsigners > 16
	|| m->quorum == 0 || m->quorum > (uvlong)m->nsigners)
		return -1;
	if(access(dir, AEXIST) == 0){
		werrstr("feed already exists: %s", dir);
		return -1;
	}
	dfd = create(dir, OREAD, DMDIR|0777);
	if(dfd < 0)
		return -1;
	close(dfd);
	f = mallocz(sizeof *f, 1);
	if(f == nil)
		return -1;
	snprint(f->dir, sizeof f->dir, "%s", dir);
	f->hasman = 1;
	f->man.version = m->version;
	f->man.allowPatch = m->allowPatch;
	f->man.nsigners = m->nsigners;
	f->man.quorum = m->quorum;
	f->man.signers = mallocz(m->nsigners * sizeof(HCMSigner), 1);
	if(f->man.signers == nil){
		free(f);
		return -1;
	}
	for(i = 0; i < m->nsigners; i++){
		if(seeds == nil || seeds[i] == nil){
			hc_close(f);
			return -1;
		}
		memmove(f->man.signers[i].ns, m->signers[i].ns, 32);
		crypto_sign_seed_keypair(f->man.signers[i].pk,
			f->man.signers[i].sk, seeds[i]);
		f->man.signers[i].hask = 1;
	}
	n = hc_manifest_bytes_of(&f->man, buf, sizeof buf);
	if(n < 0)
		goto fail;
	pathjoin(path, sizeof path, f->dir, "manifest");
	if(writeall(path, buf, n) < 0)
		goto fail;
	hc_manifest_hash_of(&f->man, mh);
	memmove(f->key, mh, 32);
	discoverykey(f->key, f->discovery);
	tohex(f->key, 32, keyhex);
	pathjoin(path, sizeof path, f->dir, "key");
	if(writeall(path, (uchar*)keyhex, 64) < 0)
		goto fail;
	for(i = 0; i < m->nsigners; i++){
		tohex(f->man.signers[i].sk, 64, skhex);
		snprint(sp, sizeof sp, "%s/signer%d.secret", f->dir, i);
		if(writeallmode(sp, (uchar*)skhex, 128, 0600) < 0)
			goto fail;
	}
	pathjoin(path, sizeof path, f->dir, "data");
	if(writeall(path, nil, 0) < 0)
		goto fail;
	pathjoin(path, sizeof path, f->dir, "blocks");
	if(writeall(path, nil, 0) < 0)
		goto fail;
	pathjoin(path, sizeof path, f->dir, "tree");
	if(writeall(path, nil, 0) < 0)
		goto fail;
	f->writable = 1;
	f->length = 0;
	f->bytelen = 0;
	f->fork = 0;
	if(enckey != nil){
		f->enc = 1;
		f->haskey = 1;
		memmove(f->enckey, enckey, 32);
		if(writeenckey(f) < 0)
			goto fail;
	}
	treehash(nil, 0, f->treehash);
	signhead(f);
	if(savehead(f) < 0)
		goto fail;
	*fp = f;
	return 0;
fail:
	hc_close(f);
	return -1;
}

int
hc_create_manifest(HCFeed **fp, char *dir, uchar **seeds, int nsigners,
	uvlong quorum, int allowPatch, uchar *enckey)
{
	HCManifest m;
	HCMSigner *sg;
	int i, r;

	if(nsigners <= 0 || nsigners > 16)
		return -1;
	initmanns();
	memset(&m, 0, sizeof m);
	m.version = 1;
	m.allowPatch = allowPatch;
	m.nsigners = nsigners;
	m.quorum = quorum != 0 ? quorum : (uvlong)(nsigners / 2 + 1);
	sg = mallocz(nsigners * sizeof *sg, 1);
	if(sg == nil)
		return -1;
	for(i = 0; i < nsigners; i++)
		memmove(sg[i].ns, defsignerns, 32);
	m.signers = sg;
	r = hc_create_manifest_full(fp, dir, &m, seeds, enckey);
	free(sg);
	return r;
}

int
hc_create_seed(HCFeed **fp, char *dir, uchar seed[32])
{
	HCFeed *f;
	char path[600], *key, *sec;

	*fp = nil;
	if(access(dir, AEXIST) == 0){
		werrstr("feed already exists: %s", dir);
		return -1;
	}
	{
		int dfd = create(dir, OREAD, DMDIR|0777);
		if(dfd < 0)
			return -1;
		close(dfd);
	}
	f = mallocz(sizeof(*f), 1);
	if(f == nil)
		return -1;
	snprint(f->dir, sizeof f->dir, "%s", dir);
	if(crypto_sign_seed_keypair(f->key, f->seckey, seed) != 0){
		free(f);
		return -1;
	}
	discoverykey(f->key, f->discovery);
	f->writable = 1;
	f->length = 0;
	f->bytelen = 0;
	f->fork = 0;
	treehash(nil, 0, f->treehash);
	signhead(f);

	key = mallocz(65, 1);
	sec = mallocz(129, 1);
	if(key == nil || sec == nil){
		free(key); free(sec); free(f);
		return -1;
	}
	tohex(f->key, 32, key);
	tohex(f->seckey, 64, sec);
	pathjoin(path, sizeof path, f->dir, "key");
	if(writeall(path, (uchar*)key, strlen(key)) < 0) goto fail;
	pathjoin(path, sizeof path, f->dir, "secret");
	if(writeallmode(path, (uchar*)sec, strlen(sec), 0600) < 0) goto fail;
	pathjoin(path, sizeof path, f->dir, "data");
	if(writeall(path, nil, 0) < 0) goto fail;
	pathjoin(path, sizeof path, f->dir, "blocks");
	if(writeall(path, nil, 0) < 0) goto fail;
	pathjoin(path, sizeof path, f->dir, "tree");
	if(writeall(path, nil, 0) < 0) goto fail;
	free(key); free(sec);
	if(savehead(f) < 0){
		free(f);
		return -1;
	}
	*fp = f;
	return 0;
fail:
	free(key); free(sec); free(f);
	return -1;
}

int
hc_open(HCFeed **fp, char *dir)
{
	HCFeed *f;
	char path[600], *v;
	uchar *key, *sec;
	uvlong n;
	int i;

	*fp = nil;
	f = mallocz(sizeof(*f), 1);
	if(f == nil)
		return -1;
	snprint(f->dir, sizeof f->dir, "%s", dir);
	pathjoin(path, sizeof path, f->dir, "key");
	if(readall(path, &key, &n) < 0 || n < 64 || fromhex((char*)key, f->key, 32) < 0){
		free(key); free(f);
		return -1;
	}
	free(key);
	key = nil;
	pathjoin(path, sizeof path, f->dir, "manifest");
	f->hasman = 0;
	if(readall(path, &key, &n) == 0){
		uchar mh[32];
		int avail;

		if(n > 2048 || hc_manifest_parse(key, (int)n, &f->man) < 0){
			free(key);
			hc_close(f);
			werrstr("feed manifest is malformed");
			return -1;
		}
		free(key);
		key = nil;
		f->hasman = 1;
		hc_manifest_hash(f, mh);
		if(memcmp(mh, f->key, 32) != 0){
			hc_close(f);
			werrstr("feed key is not the manifest hash");
			return -1;
		}
		avail = 0;
		for(i = 0; i < f->man.nsigners; i++){
			char sp[600];

			snprint(sp, sizeof sp, "%s/signer%d.secret", f->dir, i);
			if(readall(sp, (uchar**)&v, &n) == 0){
				if(n >= 128 && fromhex(v, f->man.signers[i].sk, 64) == 0){
					f->man.signers[i].hask = 1;
					avail++;
				}
				free(v);
			}
		}
		f->writable = avail >= (int)f->man.quorum;
	}
	pathjoin(path, sizeof path, f->dir, "enckey");
	f->enc = 0;
	f->haskey = 0;
	if(readall(path, &key, &n) == 0){
		if(n < 64 || fromhex((char*)key, f->enckey, 32) < 0){
			free(key);
			free(f);
			werrstr("feed encryption key is malformed");
			return -1;
		}
		f->enc = 1;
		f->haskey = 1;
		free(key);
		key = nil;
	}
	pathjoin(path, sizeof path, f->dir, "enc");
	if(readall(path, &key, &n) == 0){
		f->enc = 1;
		free(key);
		key = nil;
	}
	pathjoin(path, sizeof path, f->dir, "secret");
	if(!f->hasman)
		f->writable = 0;
	if(!f->hasman && readall(path, &sec, &n) == 0){
		if(n < 128 || fromhex((char*)sec, f->seckey, 64) < 0){
			free(sec); free(f);
			return -1;
		}
		if(memcmp(f->seckey + 32, f->key, 32) != 0){
			free(sec); free(f);
			werrstr("feed secret does not match public key");
			return -1;
		}
		f->writable = 1;
		free(sec);
	}
	if(loadhead(f) < 0){
		hc_close(f);
		return -1;
	}
	if(loadblocks(f) < 0){
		werrstr("loadblocks failed");
		hc_close(f);
		return -1;
	}
	if(loadtree(f) < 0){
		werrstr("loadtree failed");
		hc_close(f);
		return -1;
	}
	if(loadroots(f) < 0){
		werrstr("loadroots failed");
		hc_close(f);
		return -1;
	}
	if((f->hasman ? verify_manifest_head(f)
	: verifyhead(f->key, f->treehash, f->length, f->fork, f->signature)) < 0){
		hc_close(f);
		werrstr("invalid feed head signature");
		return -1;
	}
	*fp = f;
	return 0;
}

/*
 * A seed opened the feed once; a writer in another handle may append (or
 * truncate) it later.  Re-open into a private HCFeed and swap the view under
 * the feed lock.  The head is the commit point: hc_append writes data,
 * blocks and tree before head.tab, so an open never sees a half record.
 */
int
hc_refresh(HCFeed *f)
{
	char path[600], *text, *v;
	uchar *raw, th[32];
	uvlong n, len, fork;
	HCFeed *nf;

	if(f == nil)
		return -1;
	pathjoin(path, sizeof path, f->dir, "head.tab");
	if(readall(path, &raw, &n) < 0)
		return -1;
	text = (char*)raw;
	v = getkv(text, "length");
	if(v == nil){ free(raw); return -1; }
	len = strtoull(v, nil, 10);
	free(v);
	v = getkv(text, "fork");
	if(v == nil){ free(raw); return -1; }
	fork = strtoull(v, nil, 10);
	free(v);
	v = getkv(text, "treeHash");
	if(v == nil || fromhex(v, th, 32) < 0){
		free(v);
		free(raw);
		return -1;
	}
	free(v);
	free(raw);
	if(len == f->length && fork == f->fork
	&& memcmp(th, f->treehash, 32) == 0)
		return 0;
	if(hc_open(&nf, f->dir) < 0)
		return -1;
	hc_lock(f);
	memmove(f->dir, nf->dir, sizeof f->dir);
	memmove(f->key, nf->key, 32);
	memmove(f->seckey, nf->seckey, 64);
	memmove(f->discovery, nf->discovery, 32);
	memmove(f->enckey, nf->enckey, 32);
	f->enc = nf->enc;
	f->haskey = nf->haskey;
	memmove(f->treehash, nf->treehash, 32);
	memmove(f->signature, nf->signature, HCSigMax);
	f->siglen = nf->siglen;
	free(f->man.signers);
	f->man = nf->man;
	f->hasman = nf->hasman;
	nf->man.signers = nil;
	f->length = nf->length;
	f->bytelen = nf->bytelen;
	f->fork = nf->fork;
	f->writable = nf->writable;
	free(f->boff);
	free(f->blen);
	free(f->nodes);
	free(f->roots);
	f->boff = nf->boff;
	f->blen = nf->blen;
	f->nodes = nf->nodes;
	f->roots = nf->roots;
	f->nnodes = nf->nnodes;
	f->mnodes = nf->mnodes;
	f->nroots = nf->nroots;
	f->mroots = nf->mroots;
	nf->boff = nil;
	nf->blen = nil;
	nf->nodes = nil;
	nf->roots = nil;
	hc_unlock(f);
	free(nf);
	return 1;
}

/*
 * Rewrite path with its first n bytes.  Plan 9 has create(2) truncation but
 * no portable rename in the base libc, so keep the prefix in memory; a
 * truncate is a rare writer operation.
 */
static int
copyprefix(char *path, uvlong n)
{
	uchar *buf;
	int in, out, m;
	uvlong got;

	buf = mallocz(n + 1, 1);
	if(buf == nil && n != 0)
		return -1;
	in = open(path, OREAD);
	if(in < 0){
		free(buf);
		return -1;
	}
	got = 0;
	while(got < n){
		m = read(in, buf + got, n - got);
		if(m <= 0)
			break;
		got += m;
	}
	close(in);
	if(got != n){
		free(buf);
		return -1;
	}
	out = create(path, OWRITE, 0666);
	if(out < 0){
		free(buf);
		return -1;
	}
	if(n > 0 && write(out, buf, n) != n){
		close(out);
		free(buf);
		return -1;
	}
	close(out);
	free(buf);
	return 0;
}

static int
nodeinprefix(HCNode *n, uvlong length)
{
	uvlong d, o, f;

	d = flatdepth(n->index);
	if(d > 62)
		return 0;
	f = 1ULL << d;
	o = flatoffset(n->index, d);
	return o + 1 <= length / f;
}

int
hc_truncate(HCFeed *f, uvlong length)
{
	char path[600];
	HCNode *nn;
	uvlong bytelen;
	int i, j;

	if(!f->writable){
		werrstr("feed is read-only (missing secret)");
		return -1;
	}
	if(f->enc && !f->haskey){
		werrstr("feed is encrypted and its key is not here");
		return -1;
	}
	if(length > f->length)
		return -1;
	if(length == f->length)
		return 0;
	hc_lock(f);
	bytelen = length == 0 ? 0 : f->boff[length-1] + f->blen[length-1];
	nn = mallocz(f->nnodes * sizeof *nn, 1);
	if(nn == nil && f->nnodes != 0){
		hc_unlock(f);
		return -1;
	}
	j = 0;
	for(i = 0; i < f->nnodes; i++)
		if(nodeinprefix(&f->nodes[i], length))
			nn[j++] = f->nodes[i];

	/* Write the prefix files before the new head becomes visible. */
	pathjoin(path, sizeof path, f->dir, "data");
	if(copyprefix(path, bytelen) < 0){
		free(nn);
		hc_unlock(f);
		return -1;
	}
	pathjoin(path, sizeof path, f->dir, "blocks");
	if(copyprefix(path, 16 * length) < 0){
		free(nn);
		hc_unlock(f);
		return -1;
	}
	pathjoin(path, sizeof path, f->dir, "tree");
	if(copyprefix(path, (uvlong)j * 48) < 0){
		free(nn);
		hc_unlock(f);
		return -1;
	}

	free(f->nodes);
	f->nodes = nn;
	f->nnodes = j;
	f->mnodes = j;
	f->length = length;
	f->bytelen = bytelen;
	f->fork++;
	free(f->roots);
	f->roots = nil;
	f->nroots = 0;
	f->mroots = 0;
	if(loadroots(f) < 0){
		hc_unlock(f);
		return -1;
	}
	treehash(f->roots, f->nroots, f->treehash);
	signhead(f);
	if(savehead(f) < 0){
		hc_unlock(f);
		return -1;
	}
	hc_unlock(f);
	return 0;
}

int
hc_blocklen(HCFeed *f, uvlong index, uvlong *n)
{
	uvlong l;

	hc_lock(f);
	if(index >= f->length){
		hc_unlock(f);
		return -1;
	}
	l = f->blen[index];
	hc_unlock(f);
	if(n != nil){
		if(f->enc){
			if(l < EncPad)
				return -1;
			*n = l - EncPad;
		} else
			*n = l;
	}
	return 0;
}

int
hc_blockhash(HCFeed *f, uvlong index, uchar out[32])
{
	HCNode *node;
	int r;

	hc_lock(f);
	if(index >= f->length){
		hc_unlock(f);
		return -1;
	}
	node = findnode(f, 2*index);
	if(node == nil){
		hc_unlock(f);
		return -1;
	}
	memmove(out, node->hash, 32);
	r = 0;
	hc_unlock(f);
	return r;
}

void
hc_close(HCFeed *f)
{
	if(f == nil)
		return;
	free(f->boff);
	free(f->blen);
	free(f->nodes);
	free(f->roots);
	free(f->man.signers);
	free(f);
}

static int
hc_append1(HCFeed *f, uchar *data, uvlong n)
{
	char path[600];
	uchar rec[16], nodes[48*65], *stored;
	uvlong off, depth, offset, sib, sn;
	HCNode leaf, p, a, b;
	int nnew, start, i;

	off = f->bytelen;
	if(encblock(f, f->length, data, n, &stored, &sn) < 0)
		return -1;
	pathjoin(path, sizeof path, f->dir, "data");
	if(appendall(path, stored, sn) < 0){
		free(stored);
		return -1;
	}
	put64le(rec, off);
	put64le(rec + 8, sn);
	pathjoin(path, sizeof path, f->dir, "blocks");
	if(appendall(path, rec, 16) < 0){
		free(stored);
		return -1;
	}

	leaf.index = 2 * f->length;
	leaf.size = sn;
	leafhash(stored, sn, leaf.hash);
	free(stored);
	if(addnode(f, &leaf) == nil)
		return -1;
	if(addroot(f, &leaf) < 0)
		return -1;

	depth = 0;
	offset = f->length;
	nnew = 0;
	while(f->nroots >= 2){
		sib = flatindex(depth, offset ^ 1);
		if(f->roots[f->nroots-2].index != sib)
			break;
		a = f->roots[f->nroots-2];
		b = f->roots[f->nroots-1];
		if(a.index > b.index){
			p = a; a = b; b = p;
		}
		p.index = flatindex(depth + 1, offset >> 1);
		p.size = a.size + b.size;
		parenthash(&a, &b, p.hash);
		if(addnode(f, &p) == nil)
			return -1;
		f->roots[f->nroots-2] = p;
		f->nroots--;
		depth++;
		offset >>= 1;
		nnew++;
	}

	/* append the new leaf and parent nodes to the tree file */
	pathjoin(path, sizeof path, f->dir, "tree");
	{
		uchar *b = nodes;
		HCNode *nn;
		start = f->nnodes - (1 + nnew);
		for(i = start; i < f->nnodes; i++){
			nn = &f->nodes[i];
			put64le(b, nn->index);
			put64le(b + 8, nn->size);
			memmove(b + 16, nn->hash, 32);
			b += 48;
		}
		if(appendall(path, nodes, (b - nodes)) < 0)
			return -1;
	}

	{
		uvlong *bo = realloc(f->boff, (f->length + 1) * sizeof(uvlong));
		uvlong *bl = realloc(f->blen, (f->length + 1) * sizeof(uvlong));
		if(bo == nil || bl == nil)
			return -1;
		f->boff = bo;
		f->blen = bl;
		f->boff[f->length] = off;
		f->blen[f->length] = sn;
	}
	f->length++;
	f->bytelen += sn;
	return 0;
}

/*
 * Append several blocks and publish one head.  The drive writer uses this
 * to add an entry and its index together, so a refreshing seed never sees
 * an entry as the last block without the index.
 */
int
hc_appendv(HCFeed *f, uchar **data, uvlong *len, int n, uvlong *index)
{
	uvlong first;
	int i;

	if(!f->writable){
		werrstr("feed is read-only (missing secret)");
		return -1;
	}
	if(f->enc && !f->haskey){
		werrstr("feed is encrypted and its key is not here");
		return -1;
	}
	if(n <= 0)
		return -1;
	first = f->length;
	for(i = 0; i < n; i++)
		if(hc_append1(f, data[i], len[i]) < 0)
			return -1;
	treehash(f->roots, f->nroots, f->treehash);
	signhead(f);
	if(savehead(f) < 0)
		return -1;
	if(index != nil)
		*index = first;
	return 0;
}

int
hc_append(HCFeed *f, uchar *data, uvlong n, uvlong *index)
{
	return hc_appendv(f, &data, &n, 1, index);
}

void
hc_lock(HCFeed *f)
{
	qlock(&f->lk);
}

void
hc_unlock(HCFeed *f)
{
	qunlock(&f->lk);
}

int
hc_getraw_nolock(HCFeed *f, uvlong index, uchar **data, uvlong *n)
{
	return readblock(f, index, data, n);
}

int
hc_getraw(HCFeed *f, uvlong index, uchar **data, uvlong *n)
{
	int r;

	hc_lock(f);
	r = readblock(f, index, data, n);
	hc_unlock(f);
	return r;
}

int
hc_get(HCFeed *f, uvlong index, uchar **data, uvlong *n)
{
	uchar *raw, *plain;
	uvlong rn, pn;

	if(f->enc && !f->haskey){
		werrstr("feed is encrypted and its key is not here");
		return -1;
	}
	hc_lock(f);
	if(readblock(f, index, &raw, &rn) < 0){
		hc_unlock(f);
		return -1;
	}
	hc_unlock(f);
	if(!f->enc){
		*data = raw;
		if(n != nil)
			*n = rn;
		return 0;
	}
	if(decblock(f, index, raw, rn, &plain, &pn) < 0){
		free(raw);
		return -1;
	}
	free(raw);
	*data = plain;
	if(n != nil)
		*n = pn;
	return 0;
}

static char *hc_proof0(HCFeed*, uvlong, int*);

char*
hc_proof(HCFeed *f, uvlong index, int *err)
{
	char *p;

	hc_lock(f);
	p = hc_proof0(f, index, err);
	hc_unlock(f);
	return p;
}

static int
hc_verify0(HCFeed *f)
{
	uchar *data;
	uvlong off, len;
	HCNode *node, *a, *b, calc;
	char path[600];
	int fd, i;

	/* verify every leaf against data and every parent against its children */
	for(i = 0; i < f->length; i++){
		off = f->boff[i];
		len = f->blen[i];
		pathjoin(path, sizeof path, f->dir, "data");
		fd = open(path, OREAD);
		if(fd < 0) return -1;
		if(seek(fd, off, 0) < 0){ close(fd); return -1; }
		data = mallocz(len + 1, 1);
		if(data == nil){ close(fd); return -1; }
		{
			uvlong got;
			int m;
			for(got = 0; got < len; got += m){
				m = read(fd, data + got, len - got);
				if(m <= 0){ free(data); close(fd); return -1; }
			}
		}
		close(fd);
		node = findnode(f, 2*i);
		if(node == nil || node->size != len){
			free(data); return -1;
		}
		leafhash(data, len, calc.hash);
		free(data);
		if(memcmp(calc.hash, node->hash, 32) != 0)
			return -1;
	}

	for(i = 0; i < f->nnodes; i++){
		node = &f->nodes[i];
		if((node->index & 1) == 0)
			continue;
		uvlong depth = flatdepth(node->index);
		uvlong offc = flatoffset(node->index, depth);
		uvlong li = flatindex(depth - 1, offc * 2);
		uvlong ri = flatindex(depth - 1, offc * 2 + 1);
		a = findnode(f, li);
		b = findnode(f, ri);
		if(a == nil || b == nil || node->size != a->size + b->size){
			return -1;
		}
		parenthash(a, b, calc.hash);
		if(memcmp(calc.hash, node->hash, 32) != 0)
			return -1;
	}

	if(loadroots(f) < 0)
		return -1;
	treehash(f->roots, f->nroots, calc.hash);
	if(memcmp(calc.hash, f->treehash, 32) != 0)
		return -1;
	if(f->hasman)
		return verify_manifest_head(f);
	return verifyhead(f->key, f->treehash, f->length, f->fork, f->signature);
}

int
hc_verify(HCFeed *f)
{
	int r;

	hc_lock(f);
	r = hc_verify0(f);
	hc_unlock(f);
	return r;
}

char*
hc_keyhex(HCFeed *f)
{
	char *s = mallocz(65, 1);
	if(s) tohex(f->key, 32, s);
	return s;
}

char*
hc_discoveryhex(HCFeed *f)
{
	char *s = mallocz(65, 1);
	if(s) tohex(f->discovery, 32, s);
	return s;
}

char*
hc_treehashhex(HCFeed *f)
{
	char *s = mallocz(65, 1);
	if(s) tohex(f->treehash, 32, s);
	return s;
}

char*
hc_signaturehex(HCFeed *f)
{
	char *s = mallocz(2 * (f->siglen > 0 ? f->siglen : 1) + 1, 1);
	if(s) tohex(f->signature, f->siglen, s);
	return s;
}

/* append formatted text to a growing buffer */
static int
appendf(char **buf, int *len, int *cap, char *fmt, ...)
{
	va_list arg;
	char *s, *nb;
	int n;

	va_start(arg, fmt);
	s = vsmprint(fmt, arg);
	va_end(arg);
	if(s == nil)
		return -1;
	n = strlen(s);
	if(*len + n + 1 > *cap){
		*cap = (*len + n + 1) * 2;
		nb = realloc(*buf, *cap);
		if(nb == nil){
			free(s);
			return -1;
		}
		*buf = nb;
	}
	memmove(*buf + *len, s, n);
	*len += n;
	(*buf)[*len] = 0;
	free(s);
	return 0;
}

static char*
hc_proof0(HCFeed *f, uvlong index, int *err)
{
	uchar *data, *blocks;
	char *hex;
	uvlong n, off, len, curindex, cursize, depth, offset, sib;
	HCNode *node, *sibnode, *peak;
	char *out, *pathstr, *peakstr;
	int olen, ocap, plen, pcap, qlen, qcap, ispeak, i;
	char tmp[80];

	if(err) *err = -1;
	if(index >= f->length){
		werrstr("block index out of range");
		return nil;
	}
	if(readblock(f, index, &data, &len) < 0)
		return nil;
	pathjoin(tmp, sizeof tmp, f->dir, "blocks");
	if(readall(tmp, &blocks, &n) < 0){ free(data); return nil; }
	off = get64le(blocks + 16*index);
	free(blocks);
	(void)off;

	node = findnode(f, 2*index);
	if(node == nil){ free(data); return nil; }
	curindex = node->index;
	cursize = node->size;

	/* path to the containing peak */
	pathstr = nil; plen = 0; pcap = 0;
	depth = 0;
	offset = index;
	while(1){
		ispeak = 0;
		for(i = 0; i < f->nroots; i++)
			if(f->roots[i].index == curindex){ ispeak = 1; break; }
		if(ispeak)
			break;
		sib = flatindex(depth, offset ^ 1);
		sibnode = findnode(f, sib);
		if(sibnode == nil){ free(pathstr); free(data); return nil; }
		hex = mallocz(65, 1);
		if(hex == nil){ free(pathstr); free(data); return nil; }
		tohex(sibnode->hash, 32, hex);
		if(plen)
			appendf(&pathstr, &plen, &pcap, ",");
		appendf(&pathstr, &plen, &pcap, "%llud:%s", sibnode->size, hex);
		free(hex);
		curindex = flatindex(depth + 1, offset >> 1);
		cursize += sibnode->size;
		depth++;
		offset >>= 1;
	}
	if(pathstr == nil)
		pathstr = strdup("");

	peakstr = nil; qlen = 0; qcap = 0;
	for(i = 0; i < f->nroots; i++){
		peak = &f->roots[i];
		hex = mallocz(65, 1);
		if(hex == nil){ free(pathstr); free(data); return nil; }
		tohex(peak->hash, 32, hex);
		if(qlen)
			appendf(&peakstr, &qlen, &qcap, ",");
		appendf(&peakstr, &qlen, &qcap, "%llud:%llud:%s", peak->index, peak->size, hex);
		free(hex);
	}
	if(peakstr == nil)
		peakstr = strdup("");

	hex = mallocz(2*len + 1, 1);
	if(hex == nil){ free(pathstr); free(peakstr); free(data); return nil; }
	tohex(data, len, hex);
	out = nil; olen = 0; ocap = 0;
	{
		char *key = hc_keyhex(f);
		char *th = hc_treehashhex(f);
		char *sig = hc_signaturehex(f);
		char *bh = mallocz(65, 1);
		if(bh) tohex(node->hash, 32, bh);
		appendf(&out, &olen, &ocap,
			"schema=hcproof\n"
			"key=%s\n"
			"length=%llud\n"
			"fork=%llud\n"
			"treeHash=%s\n"
			"signature=%s\n"
			"blockIndex=%llud\n"
			"blockLength=%llud\n"
			"blockHash=%s\n"
			"data=%s\n"
			"path=%s\n"
			"peaks=%s\n",
			key ? key : "", f->length, f->fork, th ? th : "", sig ? sig : "",
			index, len, bh ? bh : "", hex, pathstr, peakstr);
		free(key); free(th); free(sig); free(bh);
	}
	free(hex); free(pathstr); free(peakstr); free(data);
	if(err) *err = 0;
	return out;
}

static int
getkvull(char *text, char *key, uvlong *out)
{
	char *v;

	v = getkv(text, key);
	if(v == nil)
		return -1;
	*out = strtoull(v, nil, 10);
	free(v);
	return 0;
}

static int
parseproof(char *proof, char **key, uvlong *length, uvlong *fork,
	char **treehash, char **sig, uvlong *bindex, uvlong *blen,
	char **bhash, char **data, char **path, char **peaks)
{
	*key = getkv(proof, "key");
	getkvull(proof, "fork", fork);
	getkvull(proof, "length", length);
	*treehash = getkv(proof, "treeHash");
	*sig = getkv(proof, "signature");
	getkvull(proof, "blockIndex", bindex);
	getkvull(proof, "blockLength", blen);
	*bhash = getkv(proof, "blockHash");
	*data = getkv(proof, "data");
	*path = getkv(proof, "path");
	*peaks = getkv(proof, "peaks");
	return 0;
}

int
hc_verifyproof(char *keyhex, char *proof)
{
	char *key, *treehash, *sig, *bhash, *data, *path, *peaks;
	char *p, *comma, *colon, *hex;
	uchar k[32], th[32], sg[64], bh[32], cur[32], sib[32], calc[32];
	uchar *db;
	uvlong length, fork, bindex, blen, cursize, depth, offset, sibsize, peakindex, peaksize;
	int dbn, ok;

	if(proof == nil)
		return -1;
	key = treehash = sig = bhash = data = path = peaks = nil;
	length = fork = bindex = blen = 0;
	parseproof(proof, &key, &length, &fork, &treehash, &sig, &bindex, &blen,
		&bhash, &data, &path, &peaks);
	if(keyhex != nil){
		if(key != nil && strcmp(key, keyhex) != 0)
			goto bad;
		if(key == nil)
			key = strdup(keyhex);
	}
	if(key == nil || treehash == nil || sig == nil || bhash == nil || data == nil ||
	   path == nil || peaks == nil)
		goto bad;
	if(fromhex(key, k, 32) < 0 || fromhex(treehash, th, 32) < 0 ||
	   fromhex(sig, sg, 64) < 0 || fromhex(bhash, bh, 32) < 0)
		goto bad;

	dbn = strlen(data) / 2;
	db = mallocz(dbn + 1, 1);
	if(db == nil)
		goto bad;
	if(fromhex(data, db, dbn) < 0){
		free(db);
		goto bad;
	}
	leafhash(db, dbn, calc);
	free(db);
	if(memcmp(calc, bh, 32) != 0)
		goto bad;
	if((uvlong)dbn != blen)
		goto bad;

	memmove(cur, bh, 32);
	cursize = blen;
	depth = 0;
	offset = bindex;
	for(p = path; p != nil && *p != 0; ){
		comma = strchr(p, ',');
		if(comma != nil) *comma = 0;
		colon = strchr(p, ':');
		if(colon == nil) goto bad;
		*colon = 0;
		sibsize = strtoull(p, nil, 10);
		hex = colon + 1;
		if(fromhex(hex, sib, 32) < 0) goto bad;
		{
			HCNode a, b, parent;
			a.index = flatindex(depth, offset ^ 1);
			a.size = sibsize;
			memmove(a.hash, sib, 32);
			b.index = flatindex(depth, offset);
			b.size = cursize;
			memmove(b.hash, cur, 32);
			if(a.index > b.index){
				HCNode t = a; a = b; b = t;
			}
			parent.size = a.size + b.size;
			parenthash(&a, &b, parent.hash);
			memmove(cur, parent.hash, 32);
			cursize = parent.size;
		}
		depth++;
		offset >>= 1;
		if(comma != nil) p = comma + 1;
		else p = nil;
	}

	/* find the matching peak (parse a copy; the original is bagged below) */
	ok = 0;
	{
	char *pcheck = strdup(peaks);
	for(p = pcheck; p != nil && *p != 0; ){
		comma = strchr(p, ',');
		if(comma != nil) *comma = 0;
		colon = strchr(p, ':');
		if(colon == nil) goto bad;
		*colon = 0;
		peakindex = strtoull(p, nil, 10);
		hex = colon + 1;
		colon = strchr(hex, ':');
		if(colon == nil) goto bad;
		*colon = 0;
		peaksize = strtoull(hex, nil, 10);
		hex = colon + 1;
		if(peakindex == flatindex(depth, offset) && peaksize == cursize){
			if(fromhex(hex, sib, 32) < 0) goto bad;
			if(memcmp(sib, cur, 32) == 0) ok = 1;
		}
		if(comma != nil) p = comma + 1;
		else p = nil;
	}
	free(pcheck);
	}
	if(!ok)
		goto bad;

	/* bag all peaks */
	{
		uchar *buf, *q;
		int np;
		np = 0;
		for(p = peaks; p != nil && *p != 0; p = comma ? comma + 1 : nil){
			comma = strchr(p, ',');
			np++;
			if(comma == nil) break;
		}
		buf = mallocz(1 + 48*np, 1);
		if(buf == nil) goto bad;
		q = buf;
		*q++ = 2;
		for(p = peaks; p != nil && *p != 0; ){
			comma = strchr(p, ',');
			if(comma != nil) *comma = 0;
			colon = strchr(p, ':');
			if(colon == nil){ free(buf); goto bad; }
			*colon = 0;
			peakindex = strtoull(p, nil, 10);
			hex = colon + 1;
			colon = strchr(hex, ':');
			if(colon == nil){ free(buf); goto bad; }
			*colon = 0;
			peaksize = strtoull(hex, nil, 10);
			hex = colon + 1;
			if(fromhex(hex, sib, 32) < 0){ free(buf); goto bad; }
			memmove(q, sib, 32); q += 32;
			put64le(q, peakindex); q += 8;
			put64le(q, peaksize); q += 8;
			if(comma != nil) p = comma + 1;
			else p = nil;
		}
		crypto_blake2b(calc, 32, buf, q - buf);
		free(buf);
		if(memcmp(calc, th, 32) != 0)
			goto bad;
	}

	if(verifyhead(k, th, length, fork, sg) < 0)
		goto bad;
	free(key); free(treehash); free(sig); free(bhash); free(data); free(path); free(peaks);
	return 1;
bad:
	free(key); free(treehash); free(sig); free(bhash); free(data); free(path); free(peaks);
	return 0;
}
