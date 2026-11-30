/* vendored from hyper9 hyperbee.c: the Hyperbee metadata tree. */
#include <u.h>
#include <libc.h>
#include "o9_hyperbee.h"

typedef struct PB PB;
struct PB {
	u8	*p;
	int	n;
};

typedef struct Lvl Lvl;
struct Lvl {
	uvlong	*keys;
	int	nk;
	uvlong	*ch;	/* seq, offset pairs */
	int	nc;
};

static int
pbvar(PB *r, uvlong *v)
{
	uvlong x;
	int i, c;

	x = 0;
	for(i = 0; i < 10; i++){
		if(r->n < 1)
			return -1;
		c = *r->p++;
		r->n--;
		x |= (uvlong)(c & 0x7f) << (7*i);
		if((c & 0x80) == 0){
			*v = x;
			return 0;
		}
	}
	return -1;
}

static int
pbskip(PB *r, int wt)
{
	uvlong v;

	switch(wt){
	case 0:
		return pbvar(r, &v);
	case 1:
		if(r->n < 8) return -1;
		r->p += 8, r->n -= 8;
		return 0;
	case 2:
		if(pbvar(r, &v) < 0 || v > (uvlong)r->n) return -1;
		r->p += v, r->n -= v;
		return 0;
	case 5:
		if(r->n < 4) return -1;
		r->p += 4, r->n -= 4;
		return 0;
	}
	return -1;
}

static int
nodeparse(u8 *b, int n, u8 **idx, int *idxn, u8 **key, int *keyn, u8 **val, int *valn)
{
	PB r;
	uvlong tag, len;
	int f, wt;

	*idx = *key = *val = nil;
	*idxn = *keyn = *valn = 0;
	r.p = b, r.n = n;
	while(r.n > 0){
		if(pbvar(&r, &tag) < 0)
			return -1;
		f = tag >> 3;
		wt = tag & 7;
		if(wt == 2){
			if(pbvar(&r, &len) < 0 || len > (uvlong)r.n)
				return -1;
			if(f == 1){ *idx = r.p; *idxn = len; }
			else if(f == 2){ *key = r.p; *keyn = len; }
			else if(f == 3){ *val = r.p; *valn = len; }
			r.p += len, r.n -= len;
		} else if(pbskip(&r, wt) < 0)
			return -1;
	}
	return 0;
}

static int
pbfind(u8 *b, int n, int want, u8 **out, int *outlen)
{
	PB r;
	uvlong tag, len;
	int f, wt;

	r.p = b, r.n = n;
	while(r.n > 0){
		if(pbvar(&r, &tag) < 0)
			return -1;
		f = tag >> 3;
		wt = tag & 7;
		if(wt != 2){
			if(pbskip(&r, wt) < 0)
				return -1;
			continue;
		}
		if(pbvar(&r, &len) < 0 || len > (uvlong)r.n)
			return -1;
		if(f == want){
			*out = r.p;
			*outlen = len;
			return 0;
		}
		r.p += len, r.n -= len;
	}
	return -1;
}

int
hb_content_feed(HXCore *c, u8 out[32])
{
	u8 *hdr, *meta, *cf;
	int blen, mlen, cflen;

	if(c->remoteLength == 0)
		return -1;
	hdr = hx_fetch(c, 0, &blen);
	if(hdr == nil)
		return -1;
	if(pbfind(hdr, blen, 2, &meta, &mlen) < 0)
		return -1;
	if(pbfind(meta, mlen, 1, &cf, &cflen) < 0 || cflen != 32)
		return -1;
	memmove(out, cf, 32);
	return 0;
}

static int
addv(uvlong **a, int *n, uvlong v)
{
	*a = realloc(*a, (*n + 1) * sizeof(uvlong));
	if(*a == nil)
		sysfatal("hyperbee: %r");
	(*a)[(*n)++] = v;
	return 0;
}

static int
lvlparse(u8 *b, int n, Lvl *l)
{
	PB r, q;
	uvlong tag, len, v;
	int f, wt;

	memset(l, 0, sizeof *l);
	r.p = b, r.n = n;
	while(r.n > 0){
		if(pbvar(&r, &tag) < 0)
			return -1;
		f = tag >> 3;
		wt = tag & 7;
		if(wt != 2){
			if(pbskip(&r, wt) < 0)
				return -1;
			continue;
		}
		if(pbvar(&r, &len) < 0 || len > (uvlong)r.n)
			return -1;
		if(f == 1 || f == 2){
			q.p = r.p, q.n = len;
			while(q.n > 0){
				if(pbvar(&q, &v) < 0)
					return -1;
				if(f == 1)
					addv(&l->keys, &l->nk, v);
				else
					addv(&l->ch, &l->nc, v);
			}
		}
		r.p += len, r.n -= len;
	}
	return 0;
}

static void
lvlfrees(Lvl *lv, int n)
{
	int i;

	for(i = 0; i < n; i++){
		free(lv[i].keys);
		free(lv[i].ch);
	}
	free(lv);
}

static int
yoloparse(u8 *b, int n, Lvl **out, int *nout)
{
	PB r;
	uvlong tag, len;
	Lvl *lv, *nlv;
	int f, wt, nl;

	lv = nil;
	nl = 0;
	r.p = b, r.n = n;
	while(r.n > 0){
		if(pbvar(&r, &tag) < 0)
			goto bad;
		f = tag >> 3;
		wt = tag & 7;
		if(wt != 2){
			if(pbskip(&r, wt) < 0)
				goto bad;
			continue;
		}
		if(pbvar(&r, &len) < 0 || len > (uvlong)r.n)
			goto bad;
		if(f == 1){
			nlv = realloc(lv, (nl + 1) * sizeof(Lvl));
			if(nlv == nil)
				sysfatal("hyperbee: %r");
			lv = nlv;
			if(lvlparse(r.p, len, &lv[nl]) < 0)
				goto bad;
			nl++;
		}
		r.p += len, r.n -= len;
	}
	*out = lv;
	*nout = nl;
	return 0;

bad:
	lvlfrees(lv, nl);
	return -1;
}

/*
 * Read-only Hyperbee lookup.  The root is the last block of the feed and
 * carries a YoloIndex describing the whole tree; child pointers are
 * (block sequence, level offset).
 */
int
hb_get(HXCore *c, u8 *key, int klen, u8 **val, int *vlen)
{
	uvlong seq, keyseq;
	u8 *blk, *idx, *k, *v, *b2;
	u8 kbuf[1024], kcur[1024];
	u8 *vcur;
	int blen, idxn, kn, vn, kcurn, vcurn, off, depth, lo, hi, mid, cmp;
	int nlv, nk, nc;
	Lvl *lv;

	if(c->remoteLength == 0)
		return -1;
	seq = c->remoteLength - 1;
	off = 0;

	for(depth = 0; depth < 64; depth++){
		blk = hx_fetch(c, seq, &blen);
		if(blk == nil)
			return -1;
		if(nodeparse(blk, blen, &idx, &idxn, &k, &kn, &v, &vn) < 0)
			return -1;
		if(kn > (int)sizeof kcur)
			return -1;
		memmove(kcur, k, kn);
		kcurn = kn;
		vcur = mallocz(vn, 1);
		if(vcur == nil)
			sysfatal("hyperbee: %r");
		memmove(vcur, v, vn);
		vcurn = vn;

		if(yoloparse(idx, idxn, &lv, &nlv) < 0){
			free(vcur);
			return -1;
		}
		if(off < 0 || off >= nlv){
			lvlfrees(lv, nlv);
			free(vcur);
			return -1;
		}
		nk = lv[off].nk;
		nc = lv[off].nc / 2;

		lo = 0;
		hi = nk;
		keyseq = 0;
		while(lo < hi){
			mid = (lo + hi) / 2;
			keyseq = lv[off].keys[mid];
			if(keyseq == seq){
				memmove(kbuf, kcur, kcurn);
				kn = kcurn;
			} else {
				b2 = hx_fetch(c, keyseq, &blen);
				if(b2 == nil){
					lvlfrees(lv, nlv);
					free(vcur);
					return -1;
				}
				if(nodeparse(b2, blen, &idx, &idxn, &k, &kn, &v, &vn) < 0
				|| kn > (int)sizeof kbuf){
					lvlfrees(lv, nlv);
					free(vcur);
					return -1;
				}
				memmove(kbuf, k, kn);
			}
			cmp = memcmp(kbuf, key, kn < klen ? kn : klen);
			if(cmp == 0)
				cmp = kn - klen;
			if(cmp == 0){
				if(keyseq == seq){
					*val = vcur;
					*vlen = vcurn;
				} else {
					b2 = hx_fetch(c, keyseq, &blen);
					if(b2 == nil || nodeparse(b2, blen, &idx, &idxn, &k, &kn, &v, &vn) < 0){
						lvlfrees(lv, nlv);
						free(vcur);
						return -1;
					}
					*val = mallocz(vn, 1);
					if(*val == nil)
						sysfatal("hyperbee: %r");
					memmove(*val, v, vn);
					*vlen = vn;
					free(vcur);
				}
				lvlfrees(lv, nlv);
				return 0;
			}
			if(cmp < 0)
				lo = mid + 1;
			else
				hi = mid;
		}

		if(lo >= nc){
			lvlfrees(lv, nlv);
			free(vcur);
			return -1;
		}
		seq = lv[off].ch[2*lo];
		mid = lv[off].ch[2*lo + 1];
		lvlfrees(lv, nlv);
		free(vcur);
		off = mid;
	}
	return -1;
}

static int
walk(HXCore *c, uvlong seq, int off, int (*cb)(void*,u8*,int,u8*,int), void *ctx, int depth)
{
	uvlong *keys, *ch, keyseq;
	u8 *blk, *idx, *k, *v, *b2, *kcur, *vcur;
	int blen, idxn, kn, vn, kcurn, vcurn, nlv, nk, nc, i, rc;
	Lvl *lv;

	if(depth > 64)
		return -1;
	blk = hx_fetch(c, seq, &blen);
	if(blk == nil)
		return -1;
	if(nodeparse(blk, blen, &idx, &idxn, &k, &kn, &v, &vn) < 0)
		return -1;
	kcur = mallocz(kn, 1);
	vcur = mallocz(vn, 1);
	if(kcur == nil || vcur == nil)
		sysfatal("hyperbee: %r");
	memmove(kcur, k, kn);
	memmove(vcur, v, vn);
	kcurn = kn;
	vcurn = vn;
	if(yoloparse(idx, idxn, &lv, &nlv) < 0){
		free(kcur);
		free(vcur);
		return -1;
	}
	if(off < 0 || off >= nlv){
		lvlfrees(lv, nlv);
		free(kcur);
		free(vcur);
		return -1;
	}
	keys = lv[off].keys;
	ch = lv[off].ch;
	nk = lv[off].nk;
	nc = lv[off].nc / 2;
	rc = 0;
	for(i = 0; i <= nk; i++){
		if(i < nc){
			rc = walk(c, ch[2*i], ch[2*i+1], cb, ctx, depth+1);
			if(rc < 0)
				break;
		}
		if(i < nk){
			keyseq = keys[i];
			if(keyseq == seq)
				rc = cb(ctx, kcur, kcurn, vcur, vcurn);
			else {
				b2 = hx_fetch(c, keyseq, &blen);
				if(b2 == nil || nodeparse(b2, blen, &idx, &idxn, &k, &kn, &v, &vn) < 0)
					rc = -1;
				else
					rc = cb(ctx, k, kn, v, vn);
			}
			if(rc < 0)
				break;
		}
	}
	lvlfrees(lv, nlv);
	free(kcur);
	free(vcur);
	return rc;
}

int
hb_iterate(HXCore *c, int (*cb)(void*,u8*,int,u8*,int), void *ctx)
{
	if(c->remoteLength == 0)
		return -1;
	return walk(c, c->remoteLength - 1, 0, cb, ctx, 0);
}

/*
 * Snapshot lookup: the published metadata at a checkout is a prefix of the
 * feed, so scan blocks 1..version-1 directly instead of following the
 * YoloIndex in the last block (which a prefix does not contain).  Block 0
 * is the drive header and the final block of a full generation is the
 * index; the latter has no key and is skipped.
 */
int
hb_iterate_version(HXCore *c, uvlong version,
	int (*cb)(void*,u8*,int,u8*,int), void *ctx)
{
	u8 *blk, *idx, *k, *v;
	int blen, idxn, kn, vn, rc;
	uvlong seq;

	if(version == 0 || version > c->remoteLength)
		return -1;
	for(seq = 1; seq < version; seq++){
		blk = hx_fetch(c, seq, &blen);
		if(blk == nil)
			return -1;
		if(nodeparse(blk, blen, &idx, &idxn, &k, &kn, &v, &vn) < 0)
			return -1;
		if(kn == 0)
			continue;
		rc = cb(ctx, k, kn, v, vn);
		if(rc < 0)
			return rc;
	}
	return 0;
}

int
hb_getv(HXCore *c, u8 *key, int klen, uvlong version, u8 **val, int *vlen)
{
	u8 *blk, *idx, *k, *v, *out;
	int blen, idxn, kn, vn;
	uvlong seq;

	if(version == 0 || version > c->remoteLength)
		return -1;
	for(seq = 1; seq < version; seq++){
		blk = hx_fetch(c, seq, &blen);
		if(blk == nil)
			return -1;
		if(nodeparse(blk, blen, &idx, &idxn, &k, &kn, &v, &vn) < 0)
			return -1;
		if(kn == 0)
			continue;
		if(kn == klen && memcmp(k, key, klen) == 0){
			out = mallocz(vn, 1);
			if(out == nil && vn != 0)
				return -1;
			if(vn > 0)
				memmove(out, v, vn);
			*val = out;
			*vlen = vn;
			return 0;
		}
	}
	return -1;
}
