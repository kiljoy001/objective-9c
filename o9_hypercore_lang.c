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
