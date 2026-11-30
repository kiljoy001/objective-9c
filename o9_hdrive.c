/* vendored from hyper9 hyperdrive.c: drive metadata (entry + blob
 * feeds, path lookup, ranges).  hd_/HDrive/HStat are prefixed hdv_/HX*. */
#include <u.h>
#include <libc.h>
#include "o9_hdrive.h"
#include "o9_hyperbee.h"

static int
jfind(u8 *b, int n, char *name, int *pos)
{
	int i, len;

	len = strlen(name);
	for(i = 0; i + len + 1 < n; i++){
		if(b[i] == '"' && memcmp(b + i + 1, name, len) == 0
		&& b[i + 1 + len] == '"'){
			*pos = i + 2 + len;
			return 0;
		}
	}
	return -1;
}

static int
jbool(u8 *b, int n, char *name, int *v)
{
	int p;

	if(jfind(b, n, name, &p) < 0)
		return -1;
	while(p < n && (b[p] == ' ' || b[p] == '\t' || b[p] == '\n' || b[p] == '\r'))
		p++;
	if(p >= n || b[p] != ':')
		return -1;
	p++;
	while(p < n && (b[p] == ' ' || b[p] == '\t' || b[p] == '\n' || b[p] == '\r'))
		p++;
	if(p + 4 <= n && memcmp(b + p, "true", 4) == 0){
		*v = 1;
		return 0;
	}
	if(p + 5 <= n && memcmp(b + p, "false", 5) == 0){
		*v = 0;
		return 0;
	}
	return -1;
}

static int
jint(u8 *b, int n, char *name, long long *v)
{
	long long x;
	int p, neg;

	if(jfind(b, n, name, &p) < 0)
		return -1;
	while(p < n && (b[p] == ' ' || b[p] == '\t' || b[p] == '\n' || b[p] == '\r'))
		p++;
	if(p >= n || b[p] != ':')
		return -1;
	p++;
	while(p < n && (b[p] == ' ' || b[p] == '\t' || b[p] == '\n' || b[p] == '\r'))
		p++;
	neg = 0;
	if(p < n && b[p] == '-'){
		neg = 1;
		p++;
	}
	if(p >= n || b[p] < '0' || b[p] > '9')
		return -1;
	x = 0;
	while(p < n && b[p] >= '0' && b[p] <= '9'){
		x = x * 10 + (b[p] - '0');
		p++;
	}
	*v = neg ? -x : x;
	return 0;
}

void
hdv_setup(HXDrive *d, PM *pm, u8 *key, u8 *blobkey, u8 hash[64])
{
	hdv_setup_enc(d, pm, key, blobkey, hash, nil);
}

void
hdv_setup_enc(HXDrive *d, PM *pm, u8 *key, u8 *blobkey, u8 hash[64],
	u8 *enckey)
{
	d->enc = 0;
	d->checkout = 0;
	d->version = 0;
	d->blobversion = 0;
	memset(d->enckey, 0, sizeof d->enckey);
	if(enckey != nil){
		memmove(d->enckey, enckey, 32);
		d->enc = 1;
	}
	hx_setup(&d->meta, pm, key, 1, hash);
	if(d->enc)
		hx_set_encryption(&d->meta, d->enckey);
	if(blobkey != nil)
		hdv_setupblob(d, pm, blobkey, hash);
}

void
hdv_setupblob(HXDrive *d, PM *pm, u8 *blobkey, u8 hash[64])
{
	hx_setup(&d->blob, pm, blobkey, 1, hash);
	if(d->enc)
		hx_set_encryption(&d->blob, d->enckey);
	if(d->checkout && d->blobversion > 0)
		hx_set_checkout(&d->blob, d->blobversion);
}

void
hdv_checkout(HXDrive *d, uvlong version)
{
	d->checkout = 1;
	d->version = version;
	hx_set_checkout(&d->meta, version);
}

void
hdv_checkoutblob(HXDrive *d, uvlong blobversion)
{
	d->blobversion = blobversion;
	if(d->blob.pm != nil)
		hx_set_checkout(&d->blob, blobversion);
}

typedef struct BlobCtx BlobCtx;
struct BlobCtx {
	uvlong	max;
};

static int
bloblengthcb(void *v, u8 *key, int klen, u8 *val, int vlen)
{
	BlobCtx *b;
	long long bo, bl;
	uvlong end;

	USED(key);
	USED(klen);
	b = v;
	if(jint(val, vlen, "blockOffset", &bo) < 0
	|| jint(val, vlen, "blockLength", &bl) < 0)
		return 0;
	if(bo < 0 || bl < 0 || (uvlong)bo > (1ULL << 40)
	|| (uvlong)bl > (1ULL << 30))
		return 0;
	end = (uvlong)bo + (uvlong)bl;
	if(end > b->max)
		b->max = end;
	return 0;
}

/*
 * The blob length a metadata snapshot needs: the highest block end any
 * visible entry references.  Entries added after the snapshot are not
 * scanned, so their blobs stay outside the checkout.
 */
int
hdv_blobversion(HXDrive *d, uvlong *n)
{
	BlobCtx b;

	b.max = 0;
	if(hb_iterate_version(&d->meta, d->version, bloblengthcb, &b) < 0)
		return -1;
	*n = b.max;
	return 0;
}

void
hdv_open(HXDrive *d)
{
	hx_open(&d->meta);
	if(d->blob.pm != nil)
		hx_open(&d->blob);
}

int
hdv_get(HXDrive *d, char *path, u8 **data, int *len)
{
	u8 key[600], *val, *blk, *all, *out;
	int klen, vlen, blen, i, total;
	long long bo, bl, byt;

	if(path[0] != '/')
		return -1;
	if(strlen(path) + 7 > sizeof key)
		return -1;
	memmove(key, "files", 5);
	key[5] = 0;
	strcpy((char*)key + 6, path);
	klen = 6 + strlen(path);

	if(d->checkout){
		if(hb_getv(&d->meta, key, klen, d->version, &val, &vlen) < 0)
			return -1;
	} else if(hb_get(&d->meta, key, klen, &val, &vlen) < 0)
		return -1;
	if(jint(val, vlen, "blockOffset", &bo) < 0
	|| jint(val, vlen, "blockLength", &bl) < 0
	|| jint(val, vlen, "byteLength", &byt) < 0){
		free(val);
		return -1;
	}
	free(val);
	if(bo < 0 || bl < 0 || byt < 0 || bl > 1<<20)
		return -1;

	all = nil;
	total = 0;
	for(i = 0; i < bl; i++){
		int ahead = (int)(bl - i);

		if(ahead > 8)
			ahead = 8;
		if(d->checkout && (uvlong)(bo + i) >= d->blobversion){
			free(all);
			return -1;
		}
		hx_prefetch(&d->blob, bo + i, ahead);
		blk = hx_fetch(&d->blob, bo + i, &blen);
		if(blk == nil){
			free(all);
			return -1;
		}
		/* The metadata is a claim by the drive: bound the assembled
		 * size so a hostile blockLength cannot wrap the int total. */
		if(blen < 0 || total > (1<<30) - blen){
			free(all);
			return -1;
		}
		all = realloc(all, total + blen);
		if(all == nil)
			sysfatal("hyperdrive: %r");
		memmove(all + total, blk, blen);
		total += blen;
	}

	if(byt > total)
		byt = total;
	out = mallocz(byt, 1);
	if(out == nil)
		sysfatal("hyperdrive: %r");
	memmove(out, all, byt);
	free(all);
	*data = out;
	*len = byt;
	return 0;
}

int
hdv_readrange(HXDrive *d, char *path, uvlong off, int len, u8 *out, int *got)
{
	u8 key[600], *val, *blk;
	int klen, vlen, m, n, chunk, blen, inblock;
	long long bo, byt;
	uvlong block;

	*got = 0;
	if(path[0] != '/' || len <= 0)
		return -1;
	if(strlen(path) + 7 > sizeof key)
		return -1;
	memmove(key, "files", 5);
	key[5] = 0;
	strcpy((char*)key + 6, path);
	klen = 6 + strlen(path);
	if(d->checkout){
		if(hb_getv(&d->meta, key, klen, d->version, &val, &vlen) < 0)
			return -1;
	} else if(hb_get(&d->meta, key, klen, &val, &vlen) < 0)
		return -1;
	if(jint(val, vlen, "blockOffset", &bo) < 0
	|| jint(val, vlen, "byteLength", &byt) < 0){
		free(val);
		return -1;
	}
	free(val);
	if(bo < 0 || byt < 0)
		return -1;
	if(off >= (uvlong)byt)
		return 0;
	n = len;
	if((uvlong)n > (uvlong)byt - off)
		n = byt - off;

	/* Hyperblobs' default block size. */
	block = bo + off / 65536;
	inblock = off % 65536;
	m = 0;
	while(m < n){
		if(d->checkout && block >= d->blobversion)
			return -1;
		hx_prefetch(&d->blob, block, 8);
		blk = hx_fetch(&d->blob, block, &blen);
		if(blk == nil)
			return -1;
		chunk = blen - inblock;
		if(chunk <= 0)
			return -1;
		if(chunk > n - m)
			chunk = n - m;
		memmove(out + m, blk + inblock, chunk);
		m += chunk;
		block++;
		inblock = 0;
	}
	*got = m;
	return 0;
}

typedef struct StatCtx StatCtx;
struct StatCtx {
	u8	*prefix;
	int	plen;
	int	found;
};

static int
childcb(void *v, u8 *key, int klen, u8 *val, int vlen)
{
	StatCtx *s;

	USED(val);
	USED(vlen);
	s = v;
	if(klen >= s->plen && memcmp(key, s->prefix, s->plen) == 0){
		s->found = 1;
		return -1;
	}
	return 0;
}

int
hdv_stat(HXDrive *d, char *path, HXStat *st)
{
	u8 key[600], prefix[600];
	u8 *val;
	int klen, vlen, plen, i;
	long long v;
	StatCtx s;

	memset(st, 0, sizeof *st);
	if(path[0] != '/')
		return -1;
	if(strcmp(path, "/") == 0){
		st->isdir = 1;
		st->mode = DMDIR | 0755;
		return 0;
	}
	if(strlen(path) + 7 > sizeof key)
		return -1;
	memmove(key, "files", 5);
	key[5] = 0;
	strcpy((char*)key + 6, path);
	klen = 6 + strlen(path);

	if((d->checkout
	? hb_getv(&d->meta, key, klen, d->version, &val, &vlen)
	: hb_get(&d->meta, key, klen, &val, &vlen)) == 0){
		st->mode = 0644;
		if(jbool(val, vlen, "executable", &i) == 0 && i)
			st->mode = 0755;
		if(jint(val, vlen, "byteLength", &v) == 0 && v >= 0)
			st->size = v;
		free(val);
		return 0;
	}

	memmove(prefix, "files", 5);
	prefix[5] = 0;
	strcpy((char*)prefix + 6, path);
	plen = 6 + strlen(path);
	prefix[plen++] = '/';
	s.prefix = prefix;
	s.plen = plen;
	s.found = 0;
	if(d->checkout)
		hb_iterate_version(&d->meta, d->version, childcb, &s);
	else
		hb_iterate(&d->meta, childcb, &s);
	if(s.found){
		st->isdir = 1;
		st->mode = DMDIR | 0755;
		return 0;
	}
	return -1;
}

typedef struct ListCtx ListCtx;
struct ListCtx {
	u8	*prefix;
	int	plen;
	void	(*cb)(void*,char*,int);
	void	*ctx;
	char	last[256];
};

static int
listcb(void *v, u8 *key, int klen, u8 *val, int vlen)
{
	ListCtx *l;
	char name[256];
	int i, n;

	USED(val);
	USED(vlen);
	l = v;
	if(klen < l->plen || memcmp(key, l->prefix, l->plen) != 0)
		return 0;
	i = l->plen;
	while(i < klen && key[i] != '/')
		i++;
	n = i - l->plen;
	if(n <= 0 || n >= (int)sizeof name)
		return 0;
	memmove(name, key + l->plen, n);
	name[n] = 0;
	if(strcmp(name, l->last) == 0)
		return 0;
	strncpy(l->last, name, sizeof l->last - 1);
	l->cb(l->ctx, name, i < klen);
	return 0;
}

int
hdv_list(HXDrive *d, char *path, void (*cb)(void*,char*,int), void *ctx)
{
	u8 prefix[600];
	ListCtx l;
	int plen;

	memset(&l, 0, sizeof l);
	l.cb = cb;
	l.ctx = ctx;
	memmove(prefix, "files", 5);
	prefix[5] = 0;
	plen = 6;
	if(strcmp(path, "/") == 0){
		prefix[plen++] = '/';
	} else {
		/* 6 bytes of "files\0", the path and its trailing slash. */
		if(strlen(path) + 7 > sizeof prefix)
			return -1;
		strcpy((char*)prefix + plen, path);
		plen += strlen(path);
		prefix[plen++] = '/';
	}
	l.prefix = prefix;
	l.plen = plen;
	if(d->checkout)
		return hb_iterate_version(&d->meta, d->version, listcb, &l);
	return hb_iterate(&d->meta, listcb, &l);
}
