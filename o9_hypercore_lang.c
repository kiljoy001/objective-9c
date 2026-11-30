#include <u.h>
#include <libc.h>
#ifndef HC_HOST
#ifndef MONO_PLAN9
#define MONO_PLAN9
#endif
#endif
#include "monocypher.h"
#include "o9.h"
#include "o9_hypercore.h"

/*
 * Language-level wrappers for the Hypercore feed core.  Path-based for now:
 * each call opens the feed directory, performs the operation, and closes it.
 * The wire format is the on-disk feed head/key/tree; the drive layer is a
 * Tabula .tab manifest pointing at block ranges.
 */

static int
hexparse(char *h, uchar *o, int n)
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

static char*
feeddir(O9String *s)
{
	return s != nil ? o9_string_data(s) : nil;
}

static void
put64le(uchar *p, uvlong v)
{
	int i;

	for(i = 0; i < 8; i++)
		p[i] = (v >> (8*i)) & 0xff;
}

static void
hexify(uchar *b, int n, char *out)
{
	static char hx[] = "0123456789abcdef";
	int i;

	for(i = 0; i < n; i++){
		out[2*i] = hx[b[i] >> 4];
		out[2*i+1] = hx[b[i] & 15];
	}
	out[2*n] = 0;
}

static void
hashhex(uchar *d, uvlong n, char *out)
{
	uchar h[32];

	crypto_blake2b(h, 32, d, n);
	hexify(h, 32, out);
}

static char*
readtext(char *path)
{
	int fd, m;
	uvlong n, got;
	char *b;

	fd = open(path, OREAD);
	if(fd < 0)
		return nil;
	n = seek(fd, 0, 2);
	if(n < 0 || seek(fd, 0, 0) < 0){
		close(fd);
		return nil;
	}
	b = mallocz(n + 1, 1);
	if(b == nil){
		close(fd);
		return nil;
	}
	for(got = 0; got < n; got += m){
		m = read(fd, b + got, n - got);
		if(m <= 0){
			free(b);
			close(fd);
			return nil;
		}
	}
	b[n] = 0;
	close(fd);
	return b;
}

static int
writetext(char *path, char *text)
{
	int fd, m;
	uvlong n, got;

	fd = create(path, OWRITE, 0666);
	if(fd < 0)
		return -1;
	n = strlen(text);
	got = 0;
	while(got < n){
		m = write(fd, text + got, n - got);
		if(m <= 0){
			close(fd);
			return -1;
		}
		got += m;
	}
	close(fd);
	return 0;
}

static char *driveheader =
	"schema=drive\n"
	"\tcol=path\n"
	"\tcol=size\n"
	"\tcol=mode\n"
	"\tcol=mtime\n"
	"\tcol=startBlock\n"
	"\tcol=blockCount\n"
	"\tcol=contentHash\n"
	"\n";

vlong
o9_hc_create(O9String *dir)
{
	HCFeed *f;

	if(feeddir(dir) == nil)
		return -1;
	if(hc_create(&f, feeddir(dir)) < 0)
		return -1;
	hc_close(f);
	return 0;
}

vlong
o9_hc_create_seed(O9String *dir, O9String *seedhex)
{
	HCFeed *f;
	uchar seed[32];
	char *h;

	if(feeddir(dir) == nil || seedhex == nil)
		return -1;
	h = o9_string_data(seedhex);
	if(o9_string_len(seedhex) != 64 || hexparse(h, seed, 32) < 0)
		return -1;
	if(hc_create_seed(&f, feeddir(dir), seed) < 0)
		return -1;
	hc_close(f);
	return 0;
}

vlong
o9_hc_create_manifest(O9String *dir, O9String *seeds, vlong quorum,
	vlong allowPatch)
{
	HCFeed *f;
	uchar **sd;
	char *h;
	int n, i;

	if(dir == nil || seeds == nil)
		return -1;
	h = o9_string_data(seeds);
	n = o9_string_len(seeds);
	if(n == 0 || n % 64 != 0 || n / 64 > 16)
		return -1;
	n /= 64;
	sd = mallocz(n * sizeof(uchar*), 1);
	if(sd == nil)
		return -1;
	for(i = 0; i < n; i++){
		sd[i] = mallocz(32, 1);
		if(sd[i] == nil || hexparse(h + 64*i, sd[i], 32) < 0){
			while(i >= 0)
				free(sd[i--]);
			free(sd);
			return -1;
		}
	}
	if(hc_create_manifest(&f, feeddir(dir), sd, n, (uvlong)quorum,
		allowPatch != 0, nil) < 0){
		for(i = 0; i < n; i++)
			free(sd[i]);
		free(sd);
		return -1;
	}
	for(i = 0; i < n; i++)
		free(sd[i]);
	free(sd);
	hc_close(f);
	return 0;
}

vlong
o9_hc_create_enc(O9String *dir)
{
	HCFeed *f;

	if(dir == nil)
		return -1;
	if(hc_create_enc(&f, feeddir(dir)) < 0)
		return -1;
	hc_close(f);
	return 0;
}

/* The capability is key || encryption key (64 or 128 hex chars). */
O9String*
o9_hc_capability(O9String *dir)
{
	HCFeed *f;
	char hex[129];
	int n;

	if(dir == nil || hc_open(&f, feeddir(dir)) < 0)
		return nil;
	hexify(f->key, 32, hex);
	n = 64;
	if(f->enc && f->haskey){
		hexify(f->enckey, 32, hex + 64);
		n = 128;
	}
	hc_close(f);
	return o9_string_new(hex, n);
}

O9String*
o9_hc_encryptionkey(O9String *dir)
{
	HCFeed *f;
	char hex[65];

	if(dir == nil || hc_open(&f, feeddir(dir)) < 0)
		return nil;
	if(!f->enc || !f->haskey){
		hc_close(f);
		return nil;
	}
	hexify(f->enckey, 32, hex);
	hc_close(f);
	return o9_string_new(hex, 64);
}

vlong
o9_hc_open_verify(O9String *dir)
{
	HCFeed *f;
	int r;

	if(feeddir(dir) == nil)
		return -1;
	if(hc_open(&f, feeddir(dir)) < 0)
		return -1;
	r = hc_verify(f);
	hc_close(f);
	return r < 0 ? 0 : 1;
}

vlong
o9_hc_append(O9String *dir, O9String *data)
{
	HCFeed *f;
	uvlong idx;

	if(feeddir(dir) == nil || data == nil)
		return -1;
	if(hc_open(&f, feeddir(dir)) < 0)
		return -1;
	if(hc_append(f, (uchar*)o9_string_data(data), o9_string_len(data), &idx) < 0){
		hc_close(f);
		return -1;
	}
	hc_close(f);
	return idx;
}

O9String*
o9_hc_get(O9String *dir, vlong index)
{
	HCFeed *f;
	uchar *data;
	uvlong n;
	O9String *s;

	if(feeddir(dir) == nil || index < 0)
		return nil;
	if(hc_open(&f, feeddir(dir)) < 0)
		return nil;
	if(hc_get(f, index, &data, &n) < 0){
		hc_close(f);
		return nil;
	}
	s = o9_string_new((char*)data, n);
	free(data);
	hc_close(f);
	return s;
}

vlong
o9_hc_bytelen(O9String *dir)
{
	HCFeed *f;
	vlong n;

	if(feeddir(dir) == nil)
		return -1;
	if(hc_open(&f, feeddir(dir)) < 0)
		return -1;
	n = f->bytelen;
	if(f->enc && (uvlong)8 * f->length <= f->bytelen)
		n -= (vlong)(8 * f->length);
	hc_close(f);
	return n;
}

O9String*
o9_hc_leafhash(O9String *data)
{
	uchar *buf, h[32];
	char hex[65];
	uvlong n;

	if(data == nil)
		return nil;
	n = o9_string_len(data);
	buf = mallocz(9 + n, 1);
	if(buf == nil)
		return nil;
	buf[0] = 0;
	put64le(buf + 1, n);
	if(n)
		memmove(buf + 9, o9_string_data(data), n);
	crypto_blake2b(h, 32, buf, 9 + n);
	free(buf);
	hexify(h, 32, hex);
	return o9_string_from_c(hex);
}

vlong
o9_hc_blocklen(O9String *dir, vlong index)
{
	HCFeed *f;
	uvlong n;

	if(feeddir(dir) == nil || index < 0)
		return -1;
	if(hc_open(&f, feeddir(dir)) < 0)
		return -1;
	if(hc_blocklen(f, index, &n) < 0){
		hc_close(f);
		return -1;
	}
	hc_close(f);
	return n;
}

O9String*
o9_hc_blockhash(O9String *dir, vlong index)
{
	HCFeed *f;
	uchar h[32];
	char *hex;
	O9String *s;

	if(feeddir(dir) == nil || index < 0)
		return nil;
	if(hc_open(&f, feeddir(dir)) < 0)
		return nil;
	if(hc_blockhash(f, index, h) < 0){
		hc_close(f);
		return nil;
	}
	hex = mallocz(65, 1);
	if(hex != nil)
		hexify(h, 32, hex);
	hc_close(f);
	if(hex == nil)
		return nil;
	s = o9_string_take(hex);
	return s;
}

vlong
o9_hc_length(O9String *dir)
{
	HCFeed *f;
	vlong n;

	if(feeddir(dir) == nil)
		return -1;
	if(hc_open(&f, feeddir(dir)) < 0)
		return -1;
	n = f->length;
	hc_close(f);
	return n;
}

static O9String*
feedhex(O9String *dir, int which)
{
	HCFeed *f;
	char *h;
	O9String *s;

	if(feeddir(dir) == nil)
		return nil;
	if(hc_open(&f, feeddir(dir)) < 0)
		return nil;
	switch(which){
	case 0: h = hc_keyhex(f); break;
	case 1: h = hc_discoveryhex(f); break;
	case 2: h = hc_treehashhex(f); break;
	default: h = hc_signaturehex(f); break;
	}
	hc_close(f);
	if(h == nil)
		return nil;
	s = o9_string_take(h);
	return s;
}

O9String* o9_hc_key(O9String *dir)       { return feedhex(dir, 0); }
O9String* o9_hc_discovery(O9String *dir) { return feedhex(dir, 1); }
O9String* o9_hc_root(O9String *dir)      { return feedhex(dir, 2); }
O9String* o9_hc_signature(O9String *dir) { return feedhex(dir, 3); }

vlong
o9_hc_verify(O9String *dir)
{
	HCFeed *f;
	int r;

	if(feeddir(dir) == nil)
		return -1;
	if(hc_open(&f, feeddir(dir)) < 0)
		return -1;
	r = hc_verify(f);
	hc_close(f);
	return r < 0 ? 0 : 1;
}

vlong
o9_hc_truncate(O9String *dir, vlong length)
{
	HCFeed *f;
	int r;

	if(dir == nil || length < 0)
		return -1;
	if(hc_open(&f, feeddir(dir)) < 0)
		return -1;
	r = hc_truncate(f, (uvlong)length);
	if(r == 0)
		r = hc_verify(f) < 0 ? -1 : 0;
	hc_close(f);
	return r;
}

O9String*
o9_hc_partial_sign(O9String *dir, vlong from)
{
	HCFeed *f;
	uchar *sig;
	char *hex;
	int n, sl;
	O9String *r;

	if(dir == nil || from < 0)
		return nil;
	if(hc_open(&f, feeddir(dir)) < 0)
		return nil;
	n = f->nnodes * 50 + 256;
	sig = mallocz(n, 1);
	if(sig == nil){
		hc_close(f);
		return nil;
	}
	if(hc_sign_patch(f, (uvlong)from, sig, n, &sl) < 0){
		free(sig);
		hc_close(f);
		return nil;
	}
	hex = mallocz(2*sl + 1, 1);
	if(hex == nil){
		free(sig);
		hc_close(f);
		return nil;
	}
	{
		static char hx[] = "0123456789abcdef";
		int i;

		for(i = 0; i < sl; i++){
			hex[2*i] = hx[sig[i] >> 4];
			hex[2*i+1] = hx[sig[i] & 15];
		}
		hex[2*sl] = 0;
	}
	r = o9_string_new(hex, 2*sl);
	free(hex);
	free(sig);
	hc_close(f);
	return r;
}

O9String*
o9_hc_proof(O9String *dir, vlong index)
{
	HCFeed *f;
	char *p;
	int err;

	if(feeddir(dir) == nil || index < 0)
		return nil;
	if(hc_open(&f, feeddir(dir)) < 0)
		return nil;
	p = hc_proof(f, index, &err);
	hc_close(f);
	if(p == nil)
		return nil;
	return o9_string_take(p);
}

vlong
o9_hc_verifyproof(O9String *key, O9String *proof)
{
	if(key == nil || proof == nil)
		return -1;
	return hc_verifyproof(o9_string_data(key), o9_string_data(proof));
}

/* ---- Tabula drive manifest ------------------------------------------- */

static char*
entryfield(char *entry, char *key, char *out, int n)
{
	char *p, *e;
	int k;

	k = strlen(key);
	for(p = entry; p != nil && *p != 0; p = e){
		e = strchr(p, '\n');
		if(e == nil)
			e = p + strlen(p);
		while(*p == '\t' || *p == ' ')
			p++;
		if(strncmp(p, key, k) == 0 && p[k] == '='){
			snprint(out, n, "%.*s", (int)(e - (p + k + 1)), p + k + 1);
			return out;
		}
		if(*e == 0)
			break;
		e++;
	}
	return nil;
}

static char*
findentry(char *manifest, char *path)
{
	char *p, *e;
	int n;

	n = strlen(path);
	for(p = manifest; p != nil && *p != 0; p = e){
		e = strstr(p, "\npath=");
		if(e != nil)
			e++;
		if(strncmp(p, "path=", 5) == 0 && strncmp(p + 5, path, n) == 0 &&
		   (p[5+n] == '\n' || p[5+n] == 0))
			return p;
		if(e == nil)
			break;
		p = e;
	}
	return nil;
}

vlong
o9_hc_drive_add(O9String *feeddirs, O9String *manifest, O9String *path, O9String *content)
{
	HCFeed *f;
	uvlong start, idx, count;
	char *m, *old, *mfile;
	char hex[65], pathbuf[1024], mpath[1024];
	int fd;

	if(feeddirs == nil || manifest == nil || path == nil || content == nil)
		return -1;
	if(feeddir(feeddirs) == nil)
		return -1;
	if(hc_open(&f, feeddir(feeddirs)) < 0)
		return -1;
	start = f->length;
	{
		uvlong off, len;
		uchar *data;

		data = (uchar*)o9_string_data(content);
		len = o9_string_len(content);
		if(len == 0){
			if(hc_append(f, data, 0, &idx) < 0){
				hc_close(f);
				return -1;
			}
			count = 1;
		} else {
			count = 0;
			for(off = 0; off < len; off += 32768){
				uvlong chunk = len - off;
				if(chunk > 32768)
					chunk = 32768;
				if(hc_append(f, data + off, chunk, &idx) < 0){
					hc_close(f);
					return -1;
				}
				count++;
			}
		}
	}
	hc_close(f);
	hashhex((uchar*)o9_string_data(content), o9_string_len(content), hex);

	/* the manifest lives at <feeddir>/<manifest> unless it is absolute */
	if(o9_string_data(manifest)[0] == '/')
		snprint(mpath, sizeof mpath, "%s", o9_string_data(manifest));
	else
		snprint(mpath, sizeof mpath, "%s/%s", feeddir(feeddirs), o9_string_data(manifest));

	m = readtext(mpath);
	old = m != nil ? findentry(m, o9_string_data(path)) : nil;
	if(old != nil){
		free(m);
		werrstr("drive entry already exists: %s", o9_string_data(path));
		return -1;
	}
	snprint(pathbuf, sizeof pathbuf, "path=%s\n"
		"\tsize=%lld\n"
		"\tmode=0644\n"
		"\tmtime=0\n"
		"\tstartBlock=%llud\n"
		"\tblockCount=%llud\n"
		"\tcontentHash=%s\n\n",
		o9_string_data(path), o9_string_len(content), start, count, hex);

	if(m == nil)
		mfile = smprint("%s%s", driveheader, pathbuf);
	else
		mfile = smprint("%s%s", m, pathbuf);
	free(m);
	if(mfile == nil)
		return -1;
	fd = writetext(mpath, mfile);
	free(mfile);
	return fd < 0 ? -1 : (vlong)start;
}

O9String*
o9_hc_drive_read(O9String *feeddirs, O9String *manifest, O9String *path)
{
	HCFeed *f;
	char *m, *entry, *v, *mpath, *buf, *nb;
	char sblock[64], bcount[64];
	uvlong start, count, total;
	uvlong i;

	if(feeddirs == nil || manifest == nil || path == nil)
		return nil;
	mpath = o9_string_data(manifest);
	if(mpath[0] != '/')
		mpath = smprint("%s/%s", feeddir(feeddirs), mpath);
	else
		mpath = strdup(mpath);
	if(mpath == nil)
		return nil;
	m = readtext(mpath);
	free(mpath);
	if(m == nil)
		return nil;
	entry = findentry(m, o9_string_data(path));
	if(entry == nil){
		free(m);
		return nil;
	}
	v = entryfield(entry, "startBlock", sblock, sizeof sblock);
	if(v == nil){ free(m); return nil; }
	start = strtoull(v, nil, 10);
	v = entryfield(entry, "blockCount", bcount, sizeof bcount);
	if(v == nil){ free(m); return nil; }
	count = strtoull(v, nil, 10);
	free(m);

	if(hc_open(&f, feeddir(feeddirs)) < 0)
		return nil;
	buf = nil;
	total = 0;
	for(i = 0; i < count; i++){
		uchar *d;
		uvlong n;
		if(hc_get(f, start + i, &d, &n) < 0){
			free(buf);
			hc_close(f);
			return nil;
		}
		nb = realloc(buf, total + n + 1);
		if(nb == nil){
			free(d);
			free(buf);
			hc_close(f);
			return nil;
		}
		buf = nb;
		memmove(buf + total, d, n);
		total += n;
		buf[total] = 0;
		free(d);
	}
	hc_close(f);
	if(buf == nil)
		buf = strdup("");
	{
		O9String *s = o9_string_new(buf, total);
		free(buf);
		return s;
	}
}

O9String*
o9_hc_discovery_from_key(O9String *keyhex)
{
	uchar key[32], out[32];
	char *hex;
	char *k;

	if(keyhex == nil || o9_string_len(keyhex) != 64)
		return nil;
	k = o9_string_data(keyhex);
	if(hexparse(k, key, 32) < 0)
		return nil;
	crypto_blake2b_keyed(out, 32, key, 32, (uchar*)"hypercore", 9);
	hex = mallocz(65, 1);
	if(hex == nil)
		return nil;
	hexify(out, 32, hex);
	return o9_string_take(hex);
}

static char*
manifestpath(O9String *feeddirs, O9String *manifest)
{
	if(o9_string_data(manifest)[0] == '/')
		return strdup(o9_string_data(manifest));
	return smprint("%s/%s", feeddir(feeddirs), o9_string_data(manifest));
}

vlong
o9_hc_drive_count(O9String *feeddirs, O9String *manifest)
{
	char *mpath, *m, *p, *e;
	int n;

	if(feeddirs == nil || manifest == nil)
		return -1;
	mpath = manifestpath(feeddirs, manifest);
	if(mpath == nil)
		return -1;
	m = readtext(mpath);
	free(mpath);
	if(m == nil)
		return 0;
	n = 0;
	for(p = m; p != nil && *p != 0; p = e){
		if(strncmp(p, "path=", 5) == 0)
			n++;
		e = strchr(p, '\n');
		if(e == nil)
			break;
		e++;
	}
	free(m);
	return n;
}

O9String*
o9_hc_drive_entry(O9String *feeddirs, O9String *manifest, vlong index, O9String *field)
{
	char *mpath, *m, *p, *e, *entry;
	char val[512];
	int n;
	O9String *s;

	if(feeddirs == nil || manifest == nil || field == nil || index < 0)
		return nil;
	mpath = manifestpath(feeddirs, manifest);
	if(mpath == nil)
		return nil;
	m = readtext(mpath);
	free(mpath);
	if(m == nil)
		return nil;
	n = 0;
	entry = nil;
	for(p = m; p != nil && *p != 0; p = e){
		if(strncmp(p, "path=", 5) == 0){
			if(n == index){
				entry = p;
				break;
			}
			n++;
		}
		e = strchr(p, '\n');
		if(e == nil)
			break;
		e++;
	}
	if(entry == nil){
		free(m);
		return nil;
	}
	if(strcmp(o9_string_data(field), "path") == 0){
		e = strchr(entry, '\n');
		snprint(val, sizeof val, "%.*s", (int)(e - (entry + 5)), entry + 5);
	} else if(entryfield(entry, o9_string_data(field), val, sizeof val) == nil){
		free(m);
		return nil;
	}
	s = o9_string_from_c(val);
	free(m);
	return s;
}

vlong
o9_hc_drive_entryint(O9String *feeddirs, O9String *manifest, vlong index, O9String *field)
{
	O9String *s;
	vlong v;

	s = o9_hc_drive_entry(feeddirs, manifest, index, field);
	if(s == nil)
		return -1;
	v = o9_intvalue(s, 0);
	o9_string_release(s);
	return v;
}

O9String*
o9_hc_drive_manifest(O9String *feeddirs, O9String *manifest)
{
	char *mpath, *m;

	if(feeddirs == nil || manifest == nil)
		return nil;
	if(o9_string_data(manifest)[0] == '/')
		mpath = strdup(o9_string_data(manifest));
	else
		mpath = smprint("%s/%s", feeddir(feeddirs), o9_string_data(manifest));
	if(mpath == nil)
		return nil;
	m = readtext(mpath);
	free(mpath);
	if(m == nil)
		m = strdup("");
	if(m == nil)
		return nil;
	return o9_string_take(m);
}

/* ---- Publishing a .tab drive as a v9 Hyperdrive ----------------------
 *
 * The meta feed is a Hyperbee: block 0 is the drive header (protobuf
 * field 2 -> field 1 = the content feed key), every other block is one
 * key/value node ("files\0/path" -> JSON), and the last block carries the
 * YoloIndex that lists every entry block by sequence.  The blob feed is
 * the file bytes in 64 KiB blocks, which is what blockOffset/blockLength
 * count.
 */

void randombytes(uchar*, uvlong);

static int debugpublish = -1;

typedef struct PubEntry PubEntry;
struct PubEntry {
	char	*key;
	int	klen;
	char	*val;
	int	vlen;
};

static int
pbvar(uchar *p, uvlong v)
{
	int o;

	o = 0;
	do {
		uchar c;

		c = v & 0x7f;
		v >>= 7;
		if(v != 0)
			c |= 0x80;
		p[o++] = c;
	} while(v != 0);
	return o;
}

static int
pbfield(uchar *p, int field, uchar *data, int len)
{
	int o;

	o = 0;
	p[o++] = (field << 3) | 2;
	o += pbvar(p + o, len);
	memmove(p + o, data, len);
	return o + len;
}

static int
pubcmp(const void *va, const void *vb)
{
	PubEntry *a, *b;
	int n, r;

	a = (PubEntry*)va;
	b = (PubEntry*)vb;
	n = a->klen < b->klen ? a->klen : b->klen;
	r = memcmp(a->key, b->key, n);
	if(r != 0)
		return r;
	return a->klen - b->klen;
}

static int
readblocks(HCFeed *f, uvlong start, uvlong count, uchar **out, uvlong *len)
{
	uchar *buf, *d, *nb;
	uvlong i, total;
	int n;

	buf = nil;
	total = 0;
	for(i = 0; i < count; i++){
		uvlong bl;

		if(hc_get(f, start + i, &d, &bl) < 0){
			free(buf);
			return -1;
		}
		n = bl;
		nb = realloc(buf, total + n);
		if(nb == nil){
			free(d);
			free(buf);
			return -1;
		}
		buf = nb;
		memmove(buf + total, d, n);
		total += n;
		free(d);
	}
	*out = buf;
	*len = total;
	return 0;
}

static int
mkseed(uchar seed[32], O9String *hex)
{
	char *h;

	if(hex == nil || o9_string_len(hex) == 0){
		randombytes(seed, 32);
		return 0;
	}
	h = o9_string_data(hex);
	if(o9_string_len(hex) != 64 || hexparse(h, seed, 32) < 0)
		return -1;
	return 0;
}

static void
entfree(PubEntry *ents, int n)
{
	int i;

	for(i = 0; i < n; i++){
		free(ents[i].key);
		free(ents[i].val);
	}
	free(ents);
}

static int
mkfeed(HCFeed **f, char *dir, uchar seed[32], uchar *enckey)
{
	if(enckey == nil)
		return hc_create_seed(f, dir, seed);
	return hc_create_seed_enc(f, dir, seed, enckey);
}

static vlong
publish(O9String *srcdir, O9String *srcman, O9String *metadir,
	O9String *blobdir, O9String *mseed, O9String *bseed, uchar *enckey,
	uchar **signerSeeds, int nsigners, uvlong quorum, int allowPatch)
{
	HCFeed *src, *meta, *blob;
	PubEntry *ents;
	char *mpath, *m, *p, *e, *v, line[2048];
	char field[64], pbuf[1024];
	uchar seed[32], sp[64];
	uchar *hdr, *data, *body, *lev, *pk, *ix;
	uvlong idx, start, count, i, boff, blen, nent;
	int n, hlen, b, o, ll, pl, il, last, ok;

	if(debugpublish < 0){
		char *d = getenv("o9hxdebug");

		debugpublish = d != nil && *d != 0 && strcmp(d, "0") != 0;
	}
	if(srcdir == nil || srcman == nil || metadir == nil || blobdir == nil)
		return -1;
	if(hc_open(&src, feeddir(srcdir)) < 0)
		return -1;
	if((mpath = manifestpath(srcdir, srcman)) == nil){
		hc_close(src);
		return -1;
	}
	m = readtext(mpath);
	free(mpath);
	if(m == nil){
		if(debugpublish)
			fprint(2, "publish: cannot read the manifest: %r\n");
		hc_close(src);
		return -1;
	}
	if(debugpublish)
		fprint(2, "publish: manifest %d bytes: [%.*s]\n",
			(int)strlen(m), (int)(strlen(m) < 120 ? strlen(m) : 120), m);

	if(signerSeeds != nil){
		HCManifest cm;
		int j;

		if(hc_create_manifest(&meta, feeddir(metadir), signerSeeds,
			nsigners, quorum, allowPatch, enckey) < 0){
			free(m);
			hc_close(src);
			return -1;
		}
		memset(&cm, 0, sizeof cm);
		cm.version = meta->man.version;
		cm.allowPatch = meta->man.allowPatch;
		cm.quorum = meta->man.quorum;
		cm.nsigners = meta->man.nsigners;
		cm.signers = mallocz(cm.nsigners * sizeof(HCMSigner), 1);
		if(cm.signers == nil){
			hc_close(meta);
			free(m);
			hc_close(src);
			return -1;
		}
		for(j = 0; j < cm.nsigners; j++){
			hc_content_signer_ns(cm.signers[j].ns, meta->key,
				meta->man.signers[j].ns);
			memmove(cm.signers[j].pk, meta->man.signers[j].pk, 32);
		}
		if(hc_create_manifest_full(&blob, feeddir(blobdir), &cm,
			signerSeeds, enckey) < 0){
			free(cm.signers);
			hc_close(meta);
			free(m);
			hc_close(src);
			return -1;
		}
		free(cm.signers);
	} else {
		if(mkseed(seed, bseed) < 0 || mkfeed(&blob, feeddir(blobdir), seed, enckey) < 0){
			free(m);
			hc_close(src);
			return -1;
		}
		if(mkseed(seed, mseed) < 0 || mkfeed(&meta, feeddir(metadir), seed, enckey) < 0){
			hc_close(blob);
			free(m);
			hc_close(src);
			return -1;
		}
	}
	ents = nil;
	nent = 0;
	ok = 0;

	/* block 0: header, field 2 { field 1 = content key } */
	sp[0] = 0x0a;
	sp[1] = 32;
	memmove(sp + 2, blob->key, 32);
	hdr = mallocz(64, 1);
	if(hdr == nil)
		sysfatal("publish: %r");
	hlen = pbfield(hdr, 2, sp, 34);
	n = hc_append(meta, hdr, hlen, &idx);
	free(hdr);
	if(n < 0){
		werrstr("publish: header append: %r");
		goto out;
	}

	for(p = m; p != nil && *p != 0; ){
		char *path, *nl, *rend;
		int plen;

		if(strncmp(p, "path=", 5) != 0){
			nl = strchr(p, '\n');
			if(nl == nil)
				break;
			p = nl + 1;
			continue;
		}
		/* the entry runs to the blank line */
		rend = strstr(p, "\n\n");
		if(rend == nil)
			rend = p + strlen(p);
		path = p + 5;
		nl = memchr(path, '\n', rend - path);
		plen = nl != nil ? nl - path : rend - path;
		if(plen <= 0 || plen >= (int)sizeof pbuf){
			werrstr("publish: bad path");
			goto out;
		}
		memmove(pbuf, path, plen);
		pbuf[plen] = 0;
		if(rend - p >= (int)sizeof line){
			werrstr("publish: entry too long");
			goto out;
		}
		memmove(line, p, rend - p);
		line[rend - p] = 0;

		v = entryfield(line, "startBlock", field, sizeof field);
		if(v == nil || (start = strtoull(v, nil, 10)) < 0){
			werrstr("publish: no startBlock for %s", pbuf);
			goto out;
		}
		v = entryfield(line, "blockCount", field, sizeof field);
		if(v == nil || (count = strtoull(v, nil, 10)) < 0){
			werrstr("publish: no blockCount for %s", pbuf);
			goto out;
		}
		if(debugpublish)
			fprint(2, "publish: entry %s start %llud count %llud\n",
				pbuf, start, count);
		if(readblocks(src, start, count, &data, &blen) < 0){
			werrstr("publish: read %s: %r", pbuf);
			goto out;
		}
		boff = blob->length;
		for(i = 0; i < blen; i += 65536){
			uvlong chunk = blen - i;

			if(chunk > 65536)
				chunk = 65536;
			if(hc_append(blob, data + i, chunk, &idx) < 0){
				free(data);
				werrstr("publish: blob append: %r");
				goto out;
			}
		}
		free(data);
		if(debugpublish)
			fprint(2, "publish: %s -> %llud bytes at %llud\n",
				pbuf, blen, boff);

		if(debugpublish)
			fprint(2, "publish: allocating entry %d\n", (int)nent);
		ents = realloc(ents, (nent + 1) * sizeof *ents);
		if(ents == nil)
			sysfatal("publish: %r");
		ents[nent].klen = 6 + plen;
		ents[nent].key = mallocz(ents[nent].klen + 1, 1);
		if(ents[nent].key == nil)
			sysfatal("publish: %r");
		memmove(ents[nent].key, "files", 5);
		ents[nent].key[5] = 0;
		memmove(ents[nent].key + 6, pbuf, plen);
		if(debugpublish)
			fprint(2, "publish: key %d bytes\n", ents[nent].klen);
		v = smprint("{\"blockOffset\":%llud,\"blockLength\":%llud,\"byteLength\":%llud}",
			boff, (blen + 65535) / 65536, blen);
		if(v == nil)
			sysfatal("publish: %r");
		ents[nent].val = v;
		ents[nent].vlen = strlen(v);
		if(debugpublish)
			fprint(2, "publish: value %d bytes\n", ents[nent].vlen);
		nent++;

		p = rend;
		if(*p == '\n')
			p++;
		if(*p == '\n')
			p++;
	}
	free(m);
	m = nil;

	if(nent == 0){
		werrstr("publish: drive has no files");
		goto out;
	}
	if(debugpublish)
		fprint(2, "publish: %d entries\n", (int)nent);
	if(debugpublish)
		fprint(2, "publish: sorting %d entries\n", (int)nent);
	qsort(ents, nent, sizeof *ents, pubcmp);

	for(b = 0; b < (int)nent; b++){
		last = b == (int)nent - 1;
		body = mallocz(ents[b].klen + ents[b].vlen + 64 + nent*10, 1);
		if(body == nil)
			sysfatal("publish: %r");
		o = 0;
		if(last){
			pk = mallocz(nent*10 + 8, 1);
			if(pk == nil)
				sysfatal("publish: %r");
			pl = 0;
			for(n = 0; n < (int)nent; n++)
				pl += pbvar(pk + pl, 1 + n);
			lev = mallocz(pl + 16, 1);
			if(lev == nil)
				sysfatal("publish: %r");
			ll = pbfield(lev, 1, pk, pl);
			free(pk);
			ix = mallocz(ll + 16, 1);
			if(ix == nil)
				sysfatal("publish: %r");
			il = pbfield(ix, 1, lev, ll);
			free(lev);
			o += pbfield(body + o, 1, ix, il);
			free(ix);
		}
		o += pbfield(body + o, 2, (uchar*)ents[b].key, ents[b].klen);
		o += pbfield(body + o, 3, (uchar*)ents[b].val, ents[b].vlen);
		if(hc_append(meta, body, o, &idx) < 0){
			free(body);
			werrstr("publish: meta append: %r");
			goto out;
		}
		free(body);
	}
	ok = 1;

out:
	if(!ok && debugpublish)
		fprint(2, "publish failed: %r\n");
	if(m != nil)
		free(m);
	entfree(ents, nent);
	hc_close(meta);
	hc_close(blob);
	hc_close(src);
	return ok ? 0 : -1;
}

vlong
o9_hc_publish(O9String *srcdir, O9String *srcman, O9String *metadir,
	O9String *blobdir, O9String *mseed, O9String *bseed)
{
	return publish(srcdir, srcman, metadir, blobdir, mseed, bseed, nil,
		nil, 0, 0, 0);
}

/*
 * Publish with Hypercore default encryption on both the metadata and blob
 * feeds.  An empty key generates one; either way the key lands in each feed
 * directory, so hccapability(metadir) returns drive key || encryption key.
 */
/*
 * Append a file to an already published drive.  The metadata format is
 * log-structured: append one entry block and one flat index block that
 * names every live entry, deduplicated by key with the highest sequence
 * winning.  hc_appendv publishes both blocks under one signed head, so a
 * refreshing seed never sees the entry without its index.
 */
typedef struct Ent Ent;
struct Ent {
	uchar	*key;
	int	klen;
	uvlong	seq;
};

static int
pbvarread(uchar *b, int n, int *o, uvlong *v)
{
	uvlong x;
	int i, c;

	x = 0;
	for(i = 0; i < 10; i++){
		if(*o >= n)
			return -1;
		c = b[(*o)++];
		x |= (uvlong)(c & 0x7f) << (7*i);
		if((c & 0x80) == 0){
			*v = x;
			return 0;
		}
	}
	return -1;
}

static int
entryfields(uchar *b, int n, uchar **key, int *kn, uchar **val, int *vn)
{
	uvlong tag, len, skip;
	int o, f, wt, i;

	*key = *val = nil;
	*kn = *vn = 0;
	o = 0;
	while(o < n){
		if(pbvarread(b, n, &o, &tag) < 0)
			return -1;
		f = tag >> 3;
		wt = tag & 7;
		if(wt == 2){
			if(pbvarread(b, n, &o, &len) < 0 || len > (uvlong)(n - o))
				return -1;
			if(f == 2){ *key = b + o; *kn = len; }
			else if(f == 3){ *val = b + o; *vn = len; }
			o += len;
		} else if(wt == 0){
			if(pbvarread(b, n, &o, &skip) < 0)
				return -1;
		} else if(wt == 1 || wt == 5){
			i = wt == 1 ? 8 : 4;
			if(n - o < i)
				return -1;
			o += i;
		} else
			return -1;
	}
	return 0;
}

static int
entkeycmp(const void *va, const void *vb)
{
	const Ent *a, *b;
	int n, r;

	a = va;
	b = vb;
	n = a->klen < b->klen ? a->klen : b->klen;
	r = memcmp(a->key, b->key, n);
	if(r != 0)
		return r;
	if(a->klen != b->klen)
		return a->klen - b->klen;
	if(a->seq < b->seq)
		return -1;
	return a->seq > b->seq;
}

static int
entsame(Ent *a, Ent *b)
{
	return a->klen == b->klen && memcmp(a->key, b->key, a->klen) == 0;
}

static void
entfreeall(Ent *e, int n)
{
	int i;

	for(i = 0; i < n; i++)
		free(e[i].key);
	free(e);
}

static int
collectentries(HCFeed *f, Ent **out, int *nout)
{
	Ent *e;
	uchar *d, *k, *v;
	uvlong i, dl;
	int n, cap, kn, vn;

	e = nil;
	n = 0;
	cap = 0;
	for(i = 1; i < f->length; i++){
		if(hc_get(f, i, &d, &dl) < 0)
			goto fail;
		if(entryfields(d, (int)dl, &k, &kn, &v, &vn) == 0 && kn > 0){
			if(n == cap){
				cap = cap * 2 + 8;
				e = realloc(e, cap * sizeof *e);
				if(e == nil){
					free(d);
					goto fail;
				}
			}
			e[n].key = mallocz(kn, 1);
			if(e[n].key == nil){
				free(d);
				goto fail;
			}
			memmove(e[n].key, k, kn);
			e[n].klen = kn;
			e[n].seq = i;
			n++;
		}
		free(d);
	}
	*out = e;
	*nout = n;
	return 0;
fail:
	entfreeall(e, n);
	return -1;
}

/* Keep the latest sequence for each key; qsort ordered by key then seq. */
static int
dedupentries(Ent *e, int n)
{
	int i, j, k, t;

	qsort(e, n, sizeof *e, entkeycmp);
	j = 0;
	for(i = 0; i < n; ){
		k = i;
		while(i < n && entsame(&e[k], &e[i]))
			i++;
		for(t = k; t < i - 1; t++)
			free(e[t].key);
		if(j != i - 1)
			e[j] = e[i - 1];
		j++;
	}
	return j;
}

static int
buildindex(Ent *e, int n, uchar **out, int *outlen)
{
	uchar *pk, *lev, *ix, *body;
	int pl, ll, il, ol, i;

	pk = mallocz(n * 10 + 1, 1);
	if(pk == nil)
		return -1;
	pl = 0;
	for(i = 0; i < n; i++)
		pl += pbvar(pk + pl, e[i].seq);
	lev = mallocz(pl + 16, 1);
	if(lev == nil){ free(pk); return -1; }
	ll = pbfield(lev, 1, pk, pl);
	free(pk);
	ix = mallocz(ll + 16, 1);
	if(ix == nil){ free(lev); return -1; }
	il = pbfield(ix, 1, lev, ll);
	free(lev);
	body = mallocz(il + 16, 1);
	if(body == nil){ free(ix); return -1; }
	ol = pbfield(body, 1, ix, il);
	free(ix);
	*out = body;
	*outlen = ol;
	return 0;
}

vlong
o9_hc_drive_put(O9String *metadir, O9String *blobdir, O9String *path,
	O9String *content)
{
	HCFeed *meta, *blob;
	Ent *ents, *ne;
	uchar *key, *val, *entry, *idx, *blocks[2];
	uvlong lens[2], boff, bl, n, off, chunk, index;
	int klen, elen, ilen, vlen, nent;
	char pathbuf[600];

	if(metadir == nil || blobdir == nil || path == nil || content == nil)
		return -1;
	if(o9_string_data(path)[0] != '/'
	|| strlen(o9_string_data(path)) + 7 > sizeof pathbuf)
		return -1;
	if(hc_open(&meta, o9_string_data(metadir)) < 0)
		return -1;
	if(hc_open(&blob, o9_string_data(blobdir)) < 0){
		hc_close(meta);
		return -1;
	}
	ents = nil;
	nent = 0;
	entry = idx = nil;
	n = o9_string_len(content);
	boff = blob->length;
	bl = (n + 65535) / 65536;
	for(off = 0; off < n; off += chunk){
		chunk = n - off;
		if(chunk > 65536)
			chunk = 65536;
		if(hc_append(blob, (uchar*)o9_string_data(content) + off, chunk,
			&index) < 0)
			goto fail;
	}

	if(collectentries(meta, &ents, &nent) < 0)
		goto fail;
	USED(pathbuf);
	klen = 6 + strlen(o9_string_data(path));
	key = mallocz(klen, 1);
	if(key == nil)
		goto fail;
	memmove(key, "files", 5);
	key[5] = 0;
	memmove(key + 6, o9_string_data(path), strlen(o9_string_data(path)));

	ne = realloc(ents, (nent + 1) * sizeof *ents);
	if(ne == nil){
		free(key);
		goto fail;
	}
	ents = ne;
	ents[nent].key = key;
	ents[nent].klen = klen;
	ents[nent].seq = meta->length;	/* the entry is the next block */
	nent++;
	nent = dedupentries(ents, nent);

	val = (uchar*)smprint("{\"blockOffset\":%llud,\"blockLength\":%llud,\"byteLength\":%llud}",
		boff, bl, n);
	if(val == nil)
		goto fail;
	vlen = strlen((char*)val);
	elen = 32 + klen + vlen;
	entry = mallocz(elen, 1);
	if(entry == nil){ free(val); goto fail; }
	elen = pbfield(entry, 2, key, klen);
	elen += pbfield(entry + elen, 3, val, vlen);
	free(val);
	if(buildindex(ents, nent, &idx, &ilen) < 0)
		goto fail;
	blocks[0] = entry;
	blocks[1] = idx;
	lens[0] = elen;
	lens[1] = ilen;
	if(hc_appendv(meta, blocks, lens, 2, &index) < 0)
		goto fail;
	entfreeall(ents, nent);
	free(entry);
	free(idx);
	hc_close(meta);
	hc_close(blob);
	return 0;
fail:
	entfreeall(ents, nent);
	free(entry);
	free(idx);
	hc_close(meta);
	hc_close(blob);
	return -1;
}

static vlong
publishmanifest0(O9String *srcdir, O9String *srcman,
	O9String *metadir, O9String *blobdir, O9String *seeds, vlong quorum,
	vlong allowPatch, O9String *ekey)
{
	uchar **sd, ek[32], *ekp;
	char *h;
	int n, i;
	vlong r;

	if(srcdir == nil || srcman == nil || metadir == nil || blobdir == nil
	|| seeds == nil)
		return -1;
	h = o9_string_data(seeds);
	n = o9_string_len(seeds);
	if(n == 0 || n % 64 != 0 || n / 64 > 16)
		return -1;
	n /= 64;
	sd = mallocz(n * sizeof(uchar*), 1);
	if(sd == nil)
		return -1;
	for(i = 0; i < n; i++){
		sd[i] = mallocz(32, 1);
		if(sd[i] == nil || hexparse(h + 64*i, sd[i], 32) < 0){
			while(i >= 0)
				free(sd[i--]);
			free(sd);
			return -1;
		}
	}
	ekp = nil;
	if(ekey != nil && o9_string_len(ekey) != 0){
		if(o9_string_len(ekey) != 64
		|| hexparse(o9_string_data(ekey), ek, 32) < 0){
			for(i = 0; i < n; i++)
				free(sd[i]);
			free(sd);
			return -1;
		}
		ekp = ek;
	}
	r = publish(srcdir, srcman, metadir, blobdir, nil, nil, ekp,
		sd, n, (uvlong)quorum, allowPatch != 0);
	for(i = 0; i < n; i++)
		free(sd[i]);
	free(sd);
	return r;
}

vlong
o9_hc_publish_manifest(O9String *srcdir, O9String *srcman,
	O9String *metadir, O9String *blobdir, O9String *seeds, vlong quorum,
	vlong allowPatch)
{
	return publishmanifest0(srcdir, srcman, metadir, blobdir, seeds,
		quorum, allowPatch, nil);
}

vlong
o9_hc_publish_manifest_enc(O9String *srcdir, O9String *srcman,
	O9String *metadir, O9String *blobdir, O9String *seeds, vlong quorum,
	vlong allowPatch, O9String *ekey)
{
	return publishmanifest0(srcdir, srcman, metadir, blobdir, seeds,
		quorum, allowPatch, ekey);
}

vlong
o9_hc_publish_enc(O9String *srcdir, O9String *srcman, O9String *metadir,
	O9String *blobdir, O9String *mseed, O9String *bseed, O9String *ekey)
{
	uchar enckey[32];

	if(ekey == nil || o9_string_len(ekey) == 0)
		randombytes(enckey, 32);
	else if(o9_string_len(ekey) != 64
	|| hexparse(o9_string_data(ekey), enckey, 32) < 0){
		werrstr("publish: encryption key is not 32 bytes of hex");
		return -1;
	}
	return publish(srcdir, srcman, metadir, blobdir, mseed, bseed, enckey,
		nil, 0, 0, 0);
}
