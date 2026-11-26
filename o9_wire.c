#include <u.h>
#include <libc.h>
#include <thread.h>
#ifndef MONO_PLAN9
#define MONO_PLAN9
#endif
#include "monocypher.h"
#include "tweetnacl_p9.h"
#include "o9_noise.h"
#include "o9_secretstream.h"
#include "o9_nstream.h"
#include "o9_hclient.h"
#include "o9_hswarm.h"
#include "o9_swarmproc.h"
#include "o9_seedproc.h"
#include "o9_hcwire.h"
#include "o9.h"

/*
 * Language surface for the vendored Noise stream (o9_nstream.c).
 *
 * Everything on the boundary is lowercase hex, like the rest of o9's
 * crypto: seeds, public keys, frames, stream ids.  A handle is an index
 * into a small table of NStream state; the class wrapper in
 * stdlib/noise.o9 owns the lifetime.
 */

enum { MaxStream = 64 };

static NStream *streams[MaxStream];

static int
fromhex(const char *in, uchar *out, int max)
{
	int n, hi, lo;

	if(in == nil)
		return -1;
	for(n = 0; n < max; n++){
		if(in[2*n] == '\0')
			break;
		hi = in[2*n];
		lo = in[2*n+1];
		if(hi >= '0' && hi <= '9') hi -= '0';
		else if(hi >= 'a' && hi <= 'f') hi = hi - 'a' + 10;
		else if(hi >= 'A' && hi <= 'F') hi = hi - 'A' + 10;
		else return -1;
		if(lo >= '0' && lo <= '9') lo -= '0';
		else if(lo >= 'a' && lo <= 'f') lo = lo - 'a' + 10;
		else if(lo >= 'A' && lo <= 'F') lo = lo - 'A' + 10;
		else return -1;
		out[n] = (hi << 4) | lo;
	}
	return n;
}

static O9String*
hexstring(uchar *in, int n)
{
	static char digit[] = "0123456789abcdef";
	char *out;
	int i;

	out = malloc(2*n + 1);
	if(out == nil)
		return nil;
	for(i = 0; i < n; i++){
		out[2*i] = digit[(in[i] >> 4) & 0xf];
		out[2*i+1] = digit[in[i] & 0xf];
	}
	out[2*n] = '\0';
	return o9_string_take(out);
}

static NStream*
getstream(vlong h)
{
	if(h < 0 || h >= MaxStream)
		return nil;
	return streams[h];
}

static vlong
newstream(NStream *s)
{
	int i;

	for(i = 0; i < MaxStream; i++){
		if(streams[i] == nil){
			streams[i] = s;
			return i;
		}
	}
	return -1;
}

/* nzinit(seedhex, initiator, remotepubhex) -> handle or -1. */
vlong
o9_nz_init(O9String *seedhex, vlong initiator, O9String *remotepub)
{
	uchar seed[32], pub[32], *pp;
	NStream *s;
	int n;

	if(seedhex == nil)
		return -1;
	if(fromhex(o9_string_data(seedhex), seed, sizeof seed) != 32)
		return -1;
	pp = nil;
	if(remotepub != nil && o9_string_len(remotepub) > 0){
		if(fromhex(o9_string_data(remotepub), pub, sizeof pub) != 32)
			return -1;
		pp = pub;
	}
	s = mallocz(sizeof *s, 1);
	if(s == nil)
		return -1;
	ns_init(s, initiator != 0, seed, pp);
	n = newstream(s);
	if(n < 0){
		free(s);
		return -1;
	}
	return n;
}

/* nzephemeral(handle, seedhex) -> 0, for deterministic tests. */
vlong
o9_nz_ephemeral(vlong h, O9String *seedhex)
{
	uchar seed[32];
	NStream *s;

	s = getstream(h);
	if(s == nil || seedhex == nil)
		return -1;
	if(fromhex(o9_string_data(seedhex), seed, sizeof seed) != 32)
		return -1;
	noise_set_ephemeral(&s->noise, seed);
	return 0;
}

/* nzwritehandshake(handle) -> hex frame, or nil. */
O9String*
o9_nz_write_handshake(vlong h)
{
	uchar out[512];
	NStream *s;
	int n;

	s = getstream(h);
	if(s == nil)
		return nil;
	if(ns_write_handshake(s, out, &n) < 0)
		return nil;
	return hexstring(out, n);
}

/* nzreadhandshake(handle, framehex) -> 0 ok, -1 bad. */
vlong
o9_nz_read_handshake(vlong h, O9String *frame)
{
	uchar *buf;
	NStream *s;
	int n, r;

	s = getstream(h);
	if(s == nil || frame == nil)
		return -1;
	r = o9_string_len(frame) / 2;
	buf = malloc(r + 1);
	if(buf == nil)
		return -1;
	if(fromhex(o9_string_data(frame), buf, r) < 0){
		free(buf);
		return -1;
	}
	n = ns_read_handshake(s, buf, r);
	free(buf);
	return n < 0 ? -1 : 0;
}

/* nzwriteid(handle) -> hex frame, or nil. */
O9String*
o9_nz_write_id(vlong h)
{
	uchar out[512];
	NStream *s;
	int n;

	s = getstream(h);
	if(s == nil)
		return nil;
	if(ns_write_id(s, out, &n) < 0)
		return nil;
	return hexstring(out, n);
}

/* nzreadid(handle, framehex) -> 0 ok, -1 bad. */
vlong
o9_nz_read_id(vlong h, O9String *frame)
{
	uchar *buf;
	NStream *s;
	int n, r;

	s = getstream(h);
	if(s == nil || frame == nil)
		return -1;
	r = o9_string_len(frame) / 2;
	buf = malloc(r + 1);
	if(buf == nil)
		return -1;
	if(fromhex(o9_string_data(frame), buf, r) < 0){
		free(buf);
		return -1;
	}
	n = ns_read_id(s, buf, r);
	free(buf);
	return n < 0 ? -1 : 0;
}

/* nzhash(handle) -> 64-byte handshake hash, hex. */
O9String*
o9_nz_hash(vlong h)
{
	NStream *s;

	s = getstream(h);
	if(s == nil)
		return nil;
	return hexstring(s->hash, 64);
}

/* nztxid(handle) / nzrxid(handle) -> 32-byte stream ids, hex. */
O9String*
o9_nz_txid(vlong h)
{
	NStream *s;

	s = getstream(h);
	if(s == nil)
		return nil;
	return hexstring(s->txid, 32);
}

O9String*
o9_nz_rxid(vlong h)
{
	NStream *s;

	s = getstream(h);
	if(s == nil)
		return nil;
	return hexstring(s->rxid, 32);
}

/* nzsend(handle, datahex) -> hex frame, or nil. */
O9String*
o9_nz_send(vlong h, O9String *datahex)
{
	uchar *data, *out;
	NStream *s;
	int n, m;

	s = getstream(h);
	if(s == nil || datahex == nil)
		return nil;
	n = o9_string_len(datahex) / 2;
	data = malloc(n + 1);
	out = malloc(n + 64);
	if(data == nil || out == nil){
		free(data);
		free(out);
		return nil;
	}
	if(fromhex(o9_string_data(datahex), data, n) < 0){
		free(data);
		free(out);
		return nil;
	}
	m = ns_write(s, out, data, n);
	free(data);
	if(m < 0){
		free(out);
		return nil;
	}
	{
		O9String *r = hexstring(out, m);
		free(out);
		return r;
	}
}

/* nzrecv(handle, framehex) -> hex payload, or nil when the tag fails. */
O9String*
o9_nz_recv(vlong h, O9String *framehex)
{
	uchar *frame, *out;
	NStream *s;
	int n, m, tag;

	s = getstream(h);
	if(s == nil || framehex == nil)
		return nil;
	n = o9_string_len(framehex) / 2;
	frame = malloc(n + 1);
	out = malloc(n + 1);
	if(frame == nil || out == nil){
		free(frame);
		free(out);
		return nil;
	}
	if(fromhex(o9_string_data(framehex), frame, n) < 0){
		free(frame);
		free(out);
		return nil;
	}
	m = ns_read(s, out, frame, n, &tag);
	free(frame);
	if(m < 0 || tag != SSMessage){
		free(out);
		return nil;
	}
	{
		O9String *r = hexstring(out, m);
		free(out);
		return r;
	}
}

/* nzns(which) -> 32-byte namespace value (0 initiator, 1 responder, 2 send). */
O9String*
o9_nz_ns(vlong which)
{
	uchar a[32], b[32], c[32];

	ns_namespace(a, b, c);
	if(which == 0)
		return hexstring(a, 32);
	if(which == 1)
		return hexstring(b, 32);
	return hexstring(c, 32);
}

/* nzsid(hashhex, initiator) -> 32-byte stream id, hex. */
O9String*
o9_nz_sid(O9String *hashhex, vlong initiator)
{
	uchar hash[64], id[32];

	if(hashhex == nil)
		return nil;
	if(fromhex(o9_string_data(hashhex), hash, sizeof hash) != 64)
		return nil;
	ns_streamid(id, hash, initiator != 0);
	return hexstring(id, 32);
}

/* nzfree(handle) -> 0. */
vlong
o9_nz_free(vlong h)
{
	if(h < 0 || h >= MaxStream)
		return -1;
	if(streams[h] != nil){
		memset(streams[h], 0, sizeof *streams[h]);
		free(streams[h]);
		streams[h] = nil;
	}
	return 0;
}

/*
 * Hyperdrive over the wire: one TCP peer, Noise, protomux and the
 * hypercore sync protocol.  The handle owns the socket and both cores.
 */

enum { MaxHyper = 4 };

static HXHyper *hypers[MaxHyper];
static char hyperr[MaxHyper][256];
static char hyperrlast[256];

static HXHyper*
gethyper(vlong h)
{
	if(h < 0 || h >= MaxHyper)
		return nil;
	return hypers[h];
}

/* hxdial(addr, drivekeyhex) -> handle, or -1 with hxerr(). */
vlong
o9_hx_dial(O9String *addr, O9String *keyhex)
{
	uchar key[32];
	HXHyper *s;
	int i;

	if(addr == nil || keyhex == nil){
		snprint(hyperrlast, sizeof hyperrlast, "hyper: missing address or key");
		return -1;
	}
	if(fromhex(o9_string_data(keyhex), key, sizeof key) != 32){
		snprint(hyperrlast, sizeof hyperrlast, "hyper: drive key is not 32 bytes of hex");
		return -1;
	}
	s = mallocz(sizeof *s, 1);
	if(s == nil)
		return -1;
	if(hcx_dial(s, o9_string_data(addr)) < 0){
		snprint(hyperrlast, sizeof hyperrlast, "%s", s->err);
		free(s);
		return -1;
	}
	if(hcx_attach(s, key) < 0){
		snprint(hyperrlast, sizeof hyperrlast, "%s", s->err);
		hcx_close(s);
		free(s);
		return -1;
	}
	for(i = 0; i < MaxHyper; i++){
		if(hypers[i] == nil){
			hypers[i] = s;
			hyperr[i][0] = '\0';
			return i;
		}
	}
	hcx_close(s);
	free(s);
	return -1;
}

/* hxread(handle, path) -> hex file bytes, or nil. */
O9String*
o9_hx_read(vlong h, O9String *path)
{
	HXHyper *s;
	uchar *data;
	int len;

	s = gethyper(h);
	if(s == nil || path == nil)
		return nil;
	data = nil;
	len = 0;
	if(hcx_read(s, o9_string_data(path), &data, &len) < 0)
		return nil;
	if(data == nil)
		return o9_string_new("", 0);
	{
		O9String *r = hexstring(data, len);
		free(data);
		return r;
	}
}

typedef struct NameBuf NameBuf;
struct NameBuf {
	char *p;
	int n;
	int cap;
};

/* hdv_list's third argument is isdir, not a length. */
static void
collect(void *v, char *name, int isdir)
{
	NameBuf *b;
	char *np;
	int len;

	USED(isdir);
	len = strlen(name);
	b = v;
	if(b->n + len + 2 > b->cap){
		b->cap = (b->n + len + 2) * 2;
		np = realloc(b->p, b->cap);
		if(np == nil)
			return;
		b->p = np;
	}
	memmove(b->p + b->n, name, len);
	b->n += len;
	b->p[b->n++] = '\n';
}

/* hxlist(handle, path) -> newline-separated names, or nil. */
O9String*
o9_hx_list(vlong h, O9String *path)
{
	HXHyper *s;
	NameBuf b;
	O9String *r;

	s = gethyper(h);
	if(s == nil || path == nil)
		return nil;
	b.p = malloc(256);
	b.n = 0;
	b.cap = 256;
	if(b.p == nil)
		return nil;
	if(hcx_readdir(s, o9_string_data(path), collect, &b) < 0){
		free(b.p);
		return nil;
	}
	r = o9_string_new(b.p, b.n);
	free(b.p);
	return r;
}

/* hxerr(handle) -> last attach/dial error text. */
O9String*
o9_hx_err(vlong h)
{
	USED(h);
	return o9_string_new(hyperrlast, strlen(hyperrlast));
}

vlong
o9_hx_close(vlong h)
{
	if(h < 0 || h >= MaxHyper)
		return -1;
	if(hypers[h] != nil){
		hcx_close(hypers[h]);
		free(hypers[h]);
		hypers[h] = nil;
	}
	return 0;
}

/*
 * Drives reached through the swarm (DHT + holepunch + UDX).
 */

enum { MaxSwarm = 8, MaxSwarmRange = 1 << 20 };

static int swarms[MaxSwarm];	/* helper drive slot plus one; 0 is free */
static int swarmgen[MaxSwarm];	/* helper epoch the slot belongs to */
static char swarmkey[MaxSwarm][65];
static int swarmref[MaxSwarm];
static char swarmerr[256];

/* A handle from a helper that has since gone is dead, not reusable. */
static int
swarmlive(int i)
{
	return swarms[i] != 0 && swarmgen[i] == swarm_epoch();
}

vlong
o9_hx_swarm(O9String *keyhex)
{
	uchar key[32];
	char canon[65];
	int fd, slot, i, gen;

	if(keyhex == nil){
		snprint(swarmerr, sizeof swarmerr, "swarm: no drive key");
		return -1;
	}
	if(fromhex(o9_string_data(keyhex), key, sizeof key) != 32){
		snprint(swarmerr, sizeof swarmerr, "swarm: drive key is not 32 bytes of hex");
		return -1;
	}
	/* One spelling per key, so "AB.." and "ab.." share a drive. */
	for(i = 0; i < 32; i++)
		snprint(canon + 2*i, 3, "%02x", key[i]);
	canon[64] = 0;
	/*
	 * One helper per drive: reopening the same key shares the connection
	 * instead of paying for another DHT walk and punch.
	 */
	for(i = 0; i < MaxSwarm; i++){
		if(swarmlive(i) && strcmp(swarmkey[i], canon) == 0){
			swarmref[i]++;
			return i;
		}
	}
	for(i = 0; i < MaxSwarm; i++){
		if(swarms[i] != 0 && !swarmlive(i)){
			swarms[i] = 0;
			swarmkey[i][0] = 0;
			swarmref[i] = 0;
		}
		if(swarms[i] == 0)
			break;
	}
	if(i == MaxSwarm){
		snprint(swarmerr, sizeof swarmerr, "swarm: too many open drives");
		return -1;
	}
	fd = swarm_helper();
	if(fd < 0){
		snprint(swarmerr, sizeof swarmerr, "swarm: cannot start o9hxdrive");
		return -1;
	}
	gen = swarm_epoch();
	slot = swarm_pipe_open(fd, canon, swarmerr, sizeof swarmerr);
	if(slot < 0)
		return -1;
	if(swarm_epoch() != gen){
		snprint(swarmerr, sizeof swarmerr, "swarm: helper restarted during open");
		return -1;
	}
	swarms[i] = slot + 1;
	swarmgen[i] = gen;
	snprint(swarmkey[i], sizeof swarmkey[i], "%s", canon);
	swarmref[i] = 1;
	return i;
}

O9String*
o9_hx_swarmread(vlong h, O9String *path)
{
	uchar *data;
	int len;
	O9String *r;

	if(h < 0 || h >= MaxSwarm || !swarmlive(h) || path == nil)
		return nil;
	data = nil;
	len = 0;
	if(swarm_pipe_read(swarm_helper_fd(), swarms[h] - 1,
			   o9_string_data(path), &data, &len) < 0)
		return nil;
	if(data == nil)
		return o9_string_new("", 0);
	r = hexstring(data, len);
	free(data);
	return r;
}

O9String*
o9_hx_swarmstat(vlong h, O9String *path)
{
	char buf[128];

	if(h < 0 || h >= MaxSwarm || !swarmlive(h) || path == nil)
		return nil;
	if(swarm_pipe_stat(swarm_helper_fd(), swarms[h] - 1,
			   o9_string_data(path), buf, sizeof buf) < 0)
		return nil;
	return o9_string_new(buf, strlen(buf));
}

O9String*
o9_hx_swarmrange(vlong h, O9String *path, vlong off, vlong len)
{
	uchar *data;
	int got;
	O9String *r;

	if(h < 0 || h >= MaxSwarm || !swarmlive(h) || path == nil)
		return nil;
	if(off < 0)
		off = 0;
	if(len <= 0)
		return o9_string_new("", 0);
	if(len > MaxSwarmRange)
		len = MaxSwarmRange;
	data = nil;
	got = 0;
	if(swarm_pipe_range(swarm_helper_fd(), swarms[h] - 1,
			    o9_string_data(path), (uvlong)off, (int)len,
			    &data, &got) < 0)
		return nil;
	if(data == nil)
		return o9_string_new("", 0);
	r = hexstring(data, got);
	free(data);
	return r;
}

O9String*
o9_hx_swarmlist(vlong h, O9String *path)
{
	char *names;
	int len;
	O9String *r;

	if(h < 0 || h >= MaxSwarm || !swarmlive(h) || path == nil)
		return nil;
	names = nil;
	len = 0;
	if(swarm_pipe_list(swarm_helper_fd(), swarms[h] - 1,
			   o9_string_data(path), &names, &len) < 0)
		return nil;
	r = o9_string_new(names, len);
	free(names);
	return r;
}

O9String*
o9_hx_swarmerr(vlong h)
{
	USED(h);
	return o9_string_new(swarmerr, strlen(swarmerr));
}

vlong
o9_hx_swarmclose(vlong h)
{
	if(h < 0 || h >= MaxSwarm)
		return -1;
	if(swarms[h] != 0){
		if(--swarmref[h] > 0)
			return 0;
		if(swarmgen[h] == swarm_epoch())
			swarm_pipe_close(swarm_helper_fd(), swarms[h] - 1);
		swarms[h] = 0;
		swarmkey[h][0] = 0;
		swarmref[h] = 0;
	}
	return 0;
}

O9String*
o9_hx_stat(vlong h, O9String *path)
{
	HXHyper *s;
	HXStat st;
	char buf[128];

	s = gethyper(h);
	if(s == nil || path == nil)
		return nil;
	if(hdv_stat(&s->drive, o9_string_data(path), &st) < 0)
		return nil;
	snprint(buf, sizeof buf, "%llud %d %llud", st.size, st.isdir, st.mtime);
	return o9_string_new(buf, strlen(buf));
}

O9String*
o9_hx_range(vlong h, O9String *path, vlong off, vlong len)
{
	HXHyper *s;
	uchar *buf;
	int got;

	s = gethyper(h);
	if(s == nil || path == nil)
		return nil;
	if(off < 0)
		off = 0;
	if(len <= 0)
		return o9_string_new("", 0);
	if(len > MaxSwarmRange)
		len = MaxSwarmRange;
	buf = malloc(len + 1);
	if(buf == nil)
		return nil;
	got = 0;
	if(hdv_readrange(&s->drive, o9_string_data(path), (uvlong)off, (int)len,
			 buf, &got) < 0){
		free(buf);
		return nil;
	}
	{
		O9String *r = hexstring(buf, got);
		free(buf);
		return r;
	}
}


/*
 * Seeding a local feed, and reading a raw feed back by address.  The seed
 * is a helper process (announce/listen/fork); the reader is the wire
 * client and runs here, like the drive client.
 */

enum { MaxSeed = 4, MaxFeed = 4 };

static int seeds[MaxSeed];
static int seedpids[MaxSeed];
static char seedaddrs[MaxSeed][128];
static void *feeds[MaxFeed];
static char seederr[256];
static char feederr[256];

vlong
o9_hx_seedserve(O9String *dir, O9String *addr)
{
	char out[128];
	int fd, pid, i;

	if(dir == nil || addr == nil){
		snprint(seederr, sizeof seederr, "seed: missing feed directory or address");
		return -1;
	}
	for(i = 0; i < MaxSeed; i++)
		if(seeds[i] == 0)
			break;
	if(i == MaxSeed){
		snprint(seederr, sizeof seederr, "seed: too many servers");
		return -1;
	}
	pid = -1;
	fd = seed_spawn(o9_string_data(dir), nil, o9_string_data(addr),
		out, sizeof out, &pid);
	if(fd < 0){
		snprint(seederr, sizeof seederr, "%r");
		return -1;
	}
	seeds[i] = fd + 1;
	seedpids[i] = pid;
	snprint(seedaddrs[i], sizeof seedaddrs[i], "%s", out);
	return i;
}

vlong
o9_hx_seeddrive(O9String *metadir, O9String *blobdir, O9String *addr)
{
	char out[128];
	int fd, pid, i;

	if(metadir == nil || blobdir == nil || addr == nil){
		snprint(seederr, sizeof seederr, "seed: missing directories or address");
		return -1;
	}
	for(i = 0; i < MaxSeed; i++)
		if(seeds[i] == 0)
			break;
	if(i == MaxSeed){
		snprint(seederr, sizeof seederr, "seed: too many servers");
		return -1;
	}
	pid = -1;
	fd = seed_spawn(o9_string_data(metadir), o9_string_data(blobdir),
		o9_string_data(addr), out, sizeof out, &pid);
	if(fd < 0){
		snprint(seederr, sizeof seederr, "%r");
		return -1;
	}
	seeds[i] = fd + 1;
	seedpids[i] = pid;
	snprint(seedaddrs[i], sizeof seedaddrs[i], "%s", out);
	return i;
}

O9String*
o9_hx_seedaddr(vlong h)
{
	if(h < 0 || h >= MaxSeed || seeds[h] == 0)
		return nil;
	return o9_string_new(seedaddrs[h], strlen(seedaddrs[h]));
}

O9String*
o9_hx_seederr(void)
{
	return o9_string_new(seederr, strlen(seederr));
}

vlong
o9_hx_seedclose(vlong h)
{
	if(h < 0 || h >= MaxSeed)
		return -1;
	if(seeds[h] != 0){
		seed_stop(seeds[h] - 1, seedpids[h]);
		seeds[h] = 0;
		seedpids[h] = 0;
		seedaddrs[h][0] = 0;
	}
	return 0;
}

vlong
o9_hx_feed(O9String *addr, O9String *keyhex)
{
	uchar key[32];
	void *c;
	int i;

	if(addr == nil || keyhex == nil){
		snprint(feederr, sizeof feederr, "feed: missing address or key");
		return -1;
	}
	if(fromhex(o9_string_data(keyhex), key, sizeof key) != 32){
		snprint(feederr, sizeof feederr, "feed: key is not 32 bytes of hex");
		return -1;
	}
	for(i = 0; i < MaxFeed; i++)
		if(feeds[i] == nil)
			break;
	if(i == MaxFeed){
		snprint(feederr, sizeof feederr, "feed: too many open feeds");
		return -1;
	}
	c = hx_feeddial(o9_string_data(addr), key, feederr, sizeof feederr);
	if(c == nil)
		return -1;
	feeds[i] = c;
	return i;
}

vlong
o9_hx_feedlen(vlong h)
{
	if(h < 0 || h >= MaxFeed || feeds[h] == nil)
		return -1;
	return (vlong)hx_feedlen(feeds[h]);
}

O9String*
o9_hx_feedblock(vlong h, vlong index)
{
	uchar *data;
	int len;
	O9String *r;

	if(h < 0 || h >= MaxFeed || feeds[h] == nil || index < 0)
		return nil;
	data = nil;
	len = 0;
	if(hx_feedblock(feeds[h], (uvlong)index, &data, &len) < 0)
		return nil;
	if(data == nil)
		return o9_string_new("", 0);
	r = hexstring(data, len);
	free(data);
	return r;
}

O9String*
o9_hx_feederr(vlong h)
{
	USED(h);
	return o9_string_new(feederr, strlen(feederr));
}

vlong
o9_hx_feedclose(vlong h)
{
	if(h < 0 || h >= MaxFeed)
		return -1;
	if(feeds[h] != nil){
		hx_feedclose(feeds[h]);
		feeds[h] = nil;
	}
	return 0;
}

vlong
o9_hx_seednet(O9String *metadir, O9String *blobdir)
{
	char out[128];
	int fd, pid, i;

	if(metadir == nil || blobdir == nil){
		snprint(seederr, sizeof seederr, "seed: missing directories");
		return -1;
	}
	for(i = 0; i < MaxSeed; i++)
		if(seeds[i] == 0)
			break;
	if(i == MaxSeed){
		snprint(seederr, sizeof seederr, "seed: too many servers");
		return -1;
	}
	pid = -1;
	fd = seed_spawn_dht(o9_string_data(metadir), o9_string_data(blobdir),
		out, sizeof out, &pid);
	if(fd < 0){
		snprint(seederr, sizeof seederr, "%r");
		return -1;
	}
	seeds[i] = fd + 1;
	seedpids[i] = pid;
	snprint(seedaddrs[i], sizeof seedaddrs[i], "dht");
	return i;
}
