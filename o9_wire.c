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
#include "o9_seedlib.h"
#include "o9_hcwire.h"
#include "o9_hxenv.h"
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

static int capability(O9String*, uchar*, uchar*, int*);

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
static vlong
hxdialcap(O9String *addr, O9String *cap, uvlong version)
{
	uchar key[32], enc[32];
	HXHyper *s;
	int i, hasenc;

	if(addr == nil || cap == nil){
		snprint(hyperrlast, sizeof hyperrlast, "hyper: missing address or key");
		return -1;
	}
	if(capability(cap, key, enc, &hasenc) < 0){
		snprint(hyperrlast, sizeof hyperrlast,
			"hyper: capability is not 64 (or 128) hex chars");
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
	if(hcx_attach_enc_version(s, key, hasenc ? enc : nil, version) < 0){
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

vlong
o9_hx_dial(O9String *addr, O9String *cap)
{
	return hxdialcap(addr, cap, 0);
}

vlong
o9_hx_dialversion(O9String *addr, O9String *cap, vlong version)
{
	if(version <= 0){
		snprint(hyperrlast, sizeof hyperrlast,
			"hyper: version must be positive");
		return -1;
	}
	return hxdialcap(addr, cap, (uvlong)version);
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
 * Drives reached through the swarm (DHT + holepunch + UDX).  The connect,
 * the wire and the sync run in this process, so the library is callable
 * from an O9 program without a helper binary.
 *
 * One lock serialises every call against the idle ticker: a single Udx
 * must never be driven by two procs at once.  The ticker exists because
 * the peer's keepalives are data frames and need acks while the program is
 * not touching the drive.
 */

enum { MaxSwarmRange = 1 << 20, SwarmTickMs = 500, SwarmInit = 8 };

/*
 * The table lock guards the slot table; each drive also has its own lock,
 * held while a call is driving that drive's Udx.  A read on one drive no
 * longer blocks a read on another, and the idle ticker never stalls a call
 * on a drive it is not ticking.
 *
 * A slot is marked in use for the duration of a call, so close() cannot
 * free a Conn another caller is inside; the last leaver performs the real
 * close outside the lock.  Connects serialise on swarmopen, which keeps the
 * by-key dedupe stable without holding the table for a DHT walk.
 */
static QLock swarmlk;		/* the slot table */
static QLock swarmopen;		/* one connect at a time */
static void **swarms;		/* Conn *, nil is free */
static QLock **swarmio;		/* per-slot I/O lock (never moved) */
static int *swarmuse;		/* in flight, table lock */
static int *swarmclosing;	/* close asked, users remain */
static char (*swarmkey)[129];
static int *swarmref;
static int nswarm, cswarm;
static char swarmerr[256];
static int swarmticker;

/* Caller holds swarmlk: the slot's I/O lock, allocated on first use. */
static QLock*
swarmiolock(int i)
{
	if(swarmio[i] == nil)
		swarmio[i] = mallocz(sizeof(QLock), 1);
	return swarmio[i];
}

/* Caller holds swarmlk: grow so nswarm+1 fits. */
static int
swarmroom(void)
{
	void **s;
	QLock **io;
	char (*k)[129];
	int *r, *u, *cl;
	int i, n;

	if(nswarm < cswarm)
		return 0;
	n = cswarm != 0 ? cswarm * 2 : SwarmInit;
	s = mallocz(n * sizeof *s, 1);
	io = mallocz(n * sizeof *io, 1);
	k = mallocz(n * sizeof *k, 1);
	r = mallocz(n * sizeof *r, 1);
	u = mallocz(n * sizeof *u, 1);
	cl = mallocz(n * sizeof *cl, 1);
	if(s == nil || io == nil || k == nil || r == nil || u == nil || cl == nil){
		free(s);
		free(io);
		free(k);
		free(r);
		free(u);
		free(cl);
		return -1;
	}
	for(i = 0; i < nswarm; i++){
		s[i] = swarms[i];
		io[i] = swarmio[i];
		memmove(k[i], swarmkey[i], sizeof k[i]);
		r[i] = swarmref[i];
		u[i] = swarmuse[i];
		cl[i] = swarmclosing[i];
	}
	free(swarms);
	free(swarmio);
	free(swarmkey);
	free(swarmref);
	free(swarmuse);
	free(swarmclosing);
	swarms = s;
	swarmio = io;
	swarmkey = k;
	swarmref = r;
	swarmuse = u;
	swarmclosing = cl;
	cswarm = n;
	return 0;
}

/* Mark a slot in use; pair with swarmleave(). */
static int
swarmenter(vlong h, void **cp)
{
	if(h < 0)
		return -1;
	qlock(&swarmlk);
	if(h >= nswarm || swarms[h] == nil){
		qunlock(&swarmlk);
		return -1;
	}
	swarmuse[h]++;
	*cp = swarms[h];
	qunlock(&swarmlk);
	return (int)h;
}

static void
swarmleave(int h)
{
	void *c;

	c = nil;
	qlock(&swarmlk);
	if(h >= 0 && h < nswarm && --swarmuse[h] == 0 && swarmclosing[h]){
		c = swarms[h];
		swarms[h] = nil;
		swarmclosing[h] = 0;
		swarmref[h] = 0;
		swarmkey[h][0] = 0;
	}
	qunlock(&swarmlk);
	if(c != nil)
		swarm_close(c);
}

static void
swarmtickone(int h, void *c)
{
	QLock *l;

	qlock(&swarmlk);
	l = swarmiolock(h);
	qunlock(&swarmlk);
	if(l == nil)
		return;
	qlock(l);
	swarm_tick(c);
	qunlock(l);
}

/* Called between a connect's blocking waits, on the connecting proc. */
static void
swarmyielddrives(void *v)
{
	int i, n;
	void *c;

	USED(v);
	qlock(&swarmlk);
	n = nswarm;
	qunlock(&swarmlk);
	for(i = 0; i < n; i++){
		if(swarmenter(i, &c) < 0)
			continue;
		swarmtickone(i, c);
		swarmleave(i);
	}
}

static void
swarmtickerproc(void *v)
{
	int i, n, live;
	void *c;

	USED(v);
	for(;;){
		live = 0;
		qlock(&swarmlk);
		n = nswarm;
		qunlock(&swarmlk);
		for(i = 0; i < n; i++){
			if(swarmenter(i, &c) < 0)
				continue;
			live = 1;
			swarmtickone(i, c);
			swarmleave(i);
		}
		qlock(&swarmlk);
		swarmticker = live;
		qunlock(&swarmlk);
		if(!live)
			break;
		sleep(SwarmTickMs);
	}
}

/* Caller holds swarmlk. */
static void
swarmstartticker(void)
{
	if(swarmticker)
		return;
	swarmticker = 1;
	if(hx_spawn(swarmtickerproc, nil, 16384, nil) < 0)
		swarmticker = 0;
}

/*
 * Open a drive.  dedupe=1 shares an existing connection for the key;
 * dedupe=0 always makes a new one, starting from peer `first` in the DHT
 * result, which is what a peer pool needs.
 */
/*
 * A capability is the 32-byte drive key, optionally followed by the
 * 32-byte default-encryption key.  The same spelling is accepted everywhere
 * a drive key is: 64 hex chars for a public drive, 128 for an encrypted one.
 */
static int
capability(O9String *cap, uchar key[32], uchar enc[32], int *hasenc)
{
	char *h;
	int n;

	*hasenc = 0;
	if(cap == nil)
		return -1;
	h = o9_string_data(cap);
	n = o9_string_len(cap);
	if(n == 64){
		if(fromhex(h, key, 32) != 32)
			return -1;
		return 0;
	}
	if(n == 128){
		if(fromhex(h, key, 32) != 32 || fromhex(h + 64, enc, 32) != 32)
			return -1;
		*hasenc = 1;
		return 0;
	}
	return -1;
}

static vlong
swarmopenat(O9String *cap, vlong first, int dedupe, uvlong version)
{
	uchar key[32], enc[32];
	char canon[129], err[256];
	void *conn;
	int i, hasenc, n;

	if(capability(cap, key, enc, &hasenc) < 0){
		snprint(swarmerr, sizeof swarmerr,
			"swarm: capability is not 64 (or 128) hex chars");
		return -1;
	}
	/* One spelling per capability, so case and duplicates share a drive. */
	for(i = 0; i < 32; i++)
		snprint(canon + 2*i, 3, "%02x", key[i]);
	n = 64;
	if(hasenc){
		for(i = 0; i < 32; i++)
			snprint(canon + 64 + 2*i, 3, "%02x", enc[i]);
		n = 128;
	}
	canon[n] = 0;

	qlock(&swarmopen);
	qlock(&swarmlk);
	if(dedupe)
		/* A slot being closed is not a share: it is about to go. */
		for(i = 0; i < nswarm; i++)
			if(swarms[i] != nil && !swarmclosing[i]
			&& strcmp(swarmkey[i], canon) == 0){
				swarmref[i]++;
				qunlock(&swarmlk);
				qunlock(&swarmopen);
				return i;
			}
	for(i = 0; i < nswarm; i++)
		if(swarms[i] == nil)
			break;
	if(i == nswarm){
		if(swarmroom() < 0){
			qunlock(&swarmlk);
			qunlock(&swarmopen);
			snprint(swarmerr, sizeof swarmerr, "swarm: out of memory");
			return -1;
		}
		nswarm = i + 1;
	}
	qunlock(&swarmlk);

	err[0] = 0;
	swarm_setyield(swarmyielddrives, nil);
	if(version != 0)
		conn = swarm_connect_at_version(key, hasenc ? enc : nil,
			(int)first, version, err, sizeof err);
	else if(hasenc)
		conn = swarm_connect_at_enc(key, enc, (int)first, err, sizeof err);
	else if(first != 0)
		conn = swarm_connect_at(key, (int)first, err, sizeof err);
	else
		conn = swarm_connect(key, err, sizeof err);
	swarm_setyield(nil, nil);
	if(conn == nil){
		snprint(swarmerr, sizeof swarmerr, "%s",
			err[0] != 0 ? err : "no reachable peer");
		qunlock(&swarmopen);
		return -1;
	}

	qlock(&swarmlk);
	swarms[i] = conn;
	snprint(swarmkey[i], sizeof swarmkey[i], "%s", canon);
	swarmref[i] = 1;
	swarmuse[i] = 0;
	swarmclosing[i] = 0;
	swarmstartticker();
	qunlock(&swarmlk);
	qunlock(&swarmopen);
	return i;
}

vlong
o9_hx_swarm(O9String *keyhex)
{
	return swarmopenat(keyhex, 0, 1, 0);
}

/* A second (third, ...) connection for the same key, for a peer pool. */
vlong
o9_hx_swarmat(O9String *keyhex, vlong first)
{
	return swarmopenat(keyhex, first, 0, 0);
}

/* A signed snapshot at metadata feed length `version`. */
vlong
o9_hx_swarmversion(O9String *keyhex, vlong version)
{
	if(version <= 0){
		snprint(swarmerr, sizeof swarmerr,
			"swarm: version must be positive");
		return -1;
	}
	return swarmopenat(keyhex, 0, 0, (uvlong)version);
}

vlong
o9_hx_swarmpump(vlong h)
{
	void *c;
	QLock *l;
	int slot, r;

	if((slot = swarmenter(h, &c)) < 0)
		return -1;
	qlock(&swarmlk);
	l = swarmiolock(slot);
	qunlock(&swarmlk);
	if(l == nil){
		swarmleave(slot);
		return -1;
	}
	qlock(l);
	r = swarm_pump(c);
	qunlock(l);
	swarmleave(slot);
	return r;
}

O9String*
o9_hx_swarmread(vlong h, O9String *path)
{
	void *c;
	QLock *l;
	uchar *data;
	int len, slot;
	O9String *r;

	if(path == nil || (slot = swarmenter(h, &c)) < 0)
		return nil;
	qlock(&swarmlk);
	l = swarmiolock(slot);
	qunlock(&swarmlk);
	if(l == nil){
		swarmleave(slot);
		return nil;
	}
	data = nil;
	len = 0;
	qlock(l);
	if(swarm_read(c, o9_string_data(path), &data, &len) < 0){
		qunlock(l);
		swarmleave(slot);
		return nil;
	}
	qunlock(l);
	swarmleave(slot);
	if(data == nil)
		return o9_string_new("", 0);
	r = hexstring(data, len);
	free(data);
	return r;
}

O9String*
o9_hx_swarmlist(vlong h, O9String *path)
{
	NameBuf b;
	QLock *l;
	O9String *r;
	void *c;
	int slot;

	if(path == nil || (slot = swarmenter(h, &c)) < 0)
		return nil;
	memset(&b, 0, sizeof b);
	b.cap = 256;
	b.p = malloc(b.cap);
	if(b.p == nil){
		swarmleave(slot);
		return nil;
	}
	qlock(&swarmlk);
	l = swarmiolock(slot);
	qunlock(&swarmlk);
	if(l == nil){
		free(b.p);
		swarmleave(slot);
		return nil;
	}
	qlock(l);
	if(swarm_list(c, o9_string_data(path), collect, &b) < 0){
		qunlock(l);
		swarmleave(slot);
		free(b.p);
		return nil;
	}
	qunlock(l);
	swarmleave(slot);
	r = o9_string_new(b.p, b.n);
	free(b.p);
	return r;
}

O9String*
o9_hx_swarmstat(vlong h, O9String *path)
{
	HXStat st;
	QLock *l;
	char buf[128];
	void *c;
	int slot;

	if(path == nil || (slot = swarmenter(h, &c)) < 0)
		return nil;
	qlock(&swarmlk);
	l = swarmiolock(slot);
	qunlock(&swarmlk);
	if(l == nil){
		swarmleave(slot);
		return nil;
	}
	qlock(l);
	if(swarm_stat(c, o9_string_data(path), &st) < 0){
		qunlock(l);
		swarmleave(slot);
		return nil;
	}
	qunlock(l);
	swarmleave(slot);
	snprint(buf, sizeof buf, "%llud %d %llud", st.size, st.isdir, st.mtime);
	return o9_string_new(buf, strlen(buf));
}

O9String*
o9_hx_swarmrange(vlong h, O9String *path, vlong off, vlong len)
{
	uchar *buf;
	int got, n, slot;
	QLock *l;
	O9String *r;
	void *c;

	if(path == nil || (slot = swarmenter(h, &c)) < 0)
		return nil;
	if(off < 0)
		off = 0;
	if(len <= 0){
		swarmleave(slot);
		return o9_string_new("", 0);
	}
	if(len > MaxSwarmRange)
		len = MaxSwarmRange;
	buf = malloc(len);
	if(buf == nil){
		swarmleave(slot);
		return nil;
	}
	got = 0;
	qlock(&swarmlk);
	l = swarmiolock(slot);
	qunlock(&swarmlk);
	if(l == nil){
		free(buf);
		swarmleave(slot);
		return nil;
	}
	qlock(l);
	n = swarm_range(c, o9_string_data(path), (uvlong)off, (int)len, buf,
		&got);
	qunlock(l);
	swarmleave(slot);
	if(n < 0){
		free(buf);
		return nil;
	}
	r = hexstring(buf, got);
	free(buf);
	return r;
}

enum {
	MaxPar = 4,		/* connections used by one parallel read */
	ParChunk = 65536,	/* the drive's block size */
	MaxParJobs = 32,
	ParStack = 32768,
};

typedef struct ParJob ParJob;
struct ParJob {
	uvlong	off;
	int	len;
	uchar	*data;
	int	got;
	int	failed;
	int	done;
};

typedef struct ParPool ParPool;
struct ParPool {
	ParJob	*job;
	int	nj;
	char	*path;
	uvlong	off;
	int	len;
	int	chunk;
	int	next;
	int	live;
	int	failed;
	Lock	lk;
};

typedef struct ParWorker ParWorker;
struct ParWorker {
	ParPool	*p;
	void	*conn;
	int	slot;
};

/*
 * One worker per connection, each stealing the next piece.  A slow peer
 * blocks only its own piece; the others keep taking work.  The pieces are
 * assembled by index, so the output order is the range order.
 */
static void
parworker(void *v)
{
	ParWorker *w;
	ParPool *p;
	ParJob *j;
	QLock *l;
	int i, take;

	w = v;
	p = w->p;
	for(;;){
		lock(&p->lk);
		if(p->failed || p->next >= p->nj){
			unlock(&p->lk);
			break;
		}
		i = p->next++;
		unlock(&p->lk);
		j = &p->job[i];
		j->off = p->off + (uvlong)i * p->chunk;
		take = p->len - (int)((uvlong)i * p->chunk);
		if(take > p->chunk)
			take = p->chunk;
		j->len = take;
		qlock(&swarmlk);
		l = swarmiolock(w->slot);
		qunlock(&swarmlk);
		j->data = mallocz(j->len > 0 ? j->len : 1, 1);
		if(l == nil || j->data == nil){
			j->failed = 1;
			j->done = 1;
			lock(&p->lk);
			p->failed = 1;
			unlock(&p->lk);
			continue;
		}
		qlock(l);
		if(swarm_range(w->conn, p->path, j->off, j->len,
			j->data, &j->got) < 0)
			j->failed = 1;
		qunlock(l);
		if(j->failed){
			lock(&p->lk);
			p->failed = 1;
			unlock(&p->lk);
		}
		j->done = 1;
	}
	lock(&p->lk);
	p->live--;
	unlock(&p->lk);
}

O9String*
o9_hx_swarmpar(vlong h, O9String *path, vlong off, vlong len, vlong chunk)
{
	ParPool *pp;
	ParJob *job;
	ParWorker *wk;
	int slot[MaxPar];
	void *conn[MaxPar];
	char canon[65];
	char *out, *p;
	static char digit[] = "0123456789abcdef";
	int i, k, n, nj, total, failed;
	O9String *r;
	void *c;

	if(path == nil || (slot[0] = swarmenter(h, &c)) < 0)
		return nil;
	if(off < 0)
		off = 0;
	if(len <= 0){
		swarmleave(slot[0]);
		return o9_string_new("", 0);
	}
	if(len > MaxSwarmRange)
		len = MaxSwarmRange;
	if(len > (vlong)MaxParJobs * ParChunk)
		len = (vlong)MaxParJobs * ParChunk;
	qlock(&swarmlk);
	conn[0] = c;
	n = 1;
	snprint(canon, sizeof canon, "%s", swarmkey[slot[0]]);
	for(i = 0; i < nswarm && n < MaxPar; i++){
		if(i == slot[0] || swarms[i] == nil || swarmclosing[i])
			continue;
		if(strcmp(swarmkey[i], canon) != 0)
			continue;
		swarmuse[i]++;
		slot[n] = i;
		conn[n] = swarms[i];
		n++;
	}
	qunlock(&swarmlk);

	/*
	 * chunk <= 0 keeps the old shape: one contiguous slice per
	 * connection.  chunk > 0 cuts the range into pieces; the workers
	 * steal them, so a fast peer does more of the work.
	 */
	if(chunk <= 0)
		chunk = ((vlong)len + n - 1) / n;
	if(chunk <= 0)
		chunk = 1;
	if((uvlong)chunk * MaxParJobs < len)
		chunk = (len + MaxParJobs - 1) / MaxParJobs;
	nj = (int)((len + chunk - 1) / chunk);
	if(nj < 1)
		nj = 1;
	if(nj > MaxParJobs)
		nj = MaxParJobs;
	pp = mallocz(sizeof *pp, 1);
	job = mallocz(nj * sizeof *job, 1);
	wk = mallocz(n * sizeof *wk, 1);
	if(pp == nil || job == nil || wk == nil){
		free(pp);
		free(job);
		free(wk);
		for(i = 0; i < n; i++)
			swarmleave(slot[i]);
		return nil;
	}
	pp->job = job;
	pp->nj = nj;
	pp->path = o9_string_data(path);
	pp->off = off;
	pp->len = (int)len;
	pp->chunk = (int)chunk;
	for(i = 0; i < n; i++){
		wk[i].p = pp;
		wk[i].conn = conn[i];
		wk[i].slot = slot[i];
		lock(&pp->lk);
		pp->live++;
		unlock(&pp->lk);
		if(hx_spawn(parworker, &wk[i], ParStack, nil) < 0){
			lock(&pp->lk);
			pp->live--;
			pp->failed = 1;
			unlock(&pp->lk);
		}
	}
	for(;;){
		lock(&pp->lk);
		i = pp->live;
		unlock(&pp->lk);
		if(i == 0)
			break;
		sleep(1);
	}
	total = 0;
	failed = pp->failed;
	for(i = 0; i < nj; i++){
		if(job[i].failed)
			failed = 1;
		total += job[i].got;
	}
	r = nil;
	if(!failed){
		out = malloc(2*total + 1);
		if(out != nil){
			p = out;
			for(i = 0; i < nj; i++)
				for(k = 0; k < job[i].got; k++){
					*p++ = digit[(job[i].data[k] >> 4) & 0xf];
					*p++ = digit[job[i].data[k] & 0xf];
				}
			*p = 0;
			r = o9_string_take(out);
		}
	}
	for(i = 0; i < nj; i++)
		free(job[i].data);
	free(wk);
	free(job);
	free(pp);
	for(i = 0; i < n; i++)
		swarmleave(slot[i]);
	return r;
}

O9String*
o9_hx_swarmerr(vlong h)
{
	char buf[256];
	QLock *l;
	void *c;
	int slot;

	if((slot = swarmenter(h, &c)) < 0){
		qlock(&swarmlk);
		snprint(buf, sizeof buf, "%s", swarmerr);
		qunlock(&swarmlk);
		return o9_string_new(buf, strlen(buf));
	}
	qlock(&swarmlk);
	l = swarmiolock(slot);
	qunlock(&swarmlk);
	if(l == nil){
		swarmleave(slot);
		return o9_string_new(swarmerr, strlen(swarmerr));
	}
	qlock(l);
	snprint(buf, sizeof buf, "%s", swarm_err(c));
	qunlock(l);
	swarmleave(slot);
	return o9_string_new(buf, strlen(buf));
}

vlong
o9_hx_swarmclose(vlong h)
{
	void *c;

	if(h < 0)
		return -1;
	c = nil;
	qlock(&swarmlk);
	if(h < nswarm && swarms[h] != nil){
		if(--swarmref[h] > 0){
			qunlock(&swarmlk);
			return 0;
		}
		swarmclosing[h] = 1;
		if(swarmuse[h] == 0){
			c = swarms[h];
			swarms[h] = nil;
			swarmclosing[h] = 0;
			swarmref[h] = 0;
			swarmkey[h][0] = 0;
		}
	}
	qunlock(&swarmlk);
	if(c != nil)
		swarm_close(c);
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

enum { MaxFeed = 4, SeedInit = 4 };

static SeedJob **seeds;
static int nseed, cseed;
static void *feeds[MaxFeed];
static char seederr[256];
static char feederr[256];

/* Caller owns the table: grow so nseed+1 fits. */
static int
seedroom(void)
{
	SeedJob **s;

	if(nseed < cseed)
		return 0;
	s = realloc(seeds, (cseed != 0 ? cseed * 2 : SeedInit) * sizeof *s);
	if(s == nil)
		return -1;
	seeds = s;
	cseed = cseed != 0 ? cseed * 2 : SeedInit;
	return 0;
}

/* One slot for the server; nil on failure with the reason in seederr. */
static int
seednews(SeedJob *j)
{
	int i;

	if(j == nil)
		return -1;
	for(i = 0; i < nseed; i++)
		if(seeds[i] == nil){
			seeds[i] = j;
			return i;
		}
	if(seedroom() < 0){
		seed_stop(j);
		snprint(seederr, sizeof seederr, "seed: out of memory");
		return -1;
	}
	seeds[nseed] = j;
	return nseed++;
}

vlong
o9_hx_seedserve(O9String *dir, O9String *addr)
{
	SeedJob *j;
	char err[256];

	if(dir == nil || addr == nil){
		snprint(seederr, sizeof seederr, "seed: missing feed directory or address");
		return -1;
	}
	err[0] = 0;
	j = seed_start(o9_string_data(dir), nil, o9_string_data(addr),
		err, sizeof err);
	if(j == nil){
		snprint(seederr, sizeof seederr, "%s", err);
		return -1;
	}
	return seednews(j);
}

vlong
o9_hx_seeddrive(O9String *metadir, O9String *blobdir, O9String *addr)
{
	SeedJob *j;
	char err[256];

	if(metadir == nil || blobdir == nil || addr == nil){
		snprint(seederr, sizeof seederr, "seed: missing directories or address");
		return -1;
	}
	err[0] = 0;
	j = seed_start(o9_string_data(metadir), o9_string_data(blobdir),
		o9_string_data(addr), err, sizeof err);
	if(j == nil){
		snprint(seederr, sizeof seederr, "%s", err);
		return -1;
	}
	return seednews(j);
}

vlong
o9_hx_seednet(O9String *metadir, O9String *blobdir)
{
	SeedJob *j;
	char err[256];

	if(metadir == nil || blobdir == nil){
		snprint(seederr, sizeof seederr, "seed: missing directories");
		return -1;
	}
	err[0] = 0;
	j = seed_start(o9_string_data(metadir), o9_string_data(blobdir),
		"dht", err, sizeof err);
	if(j == nil){
		snprint(seederr, sizeof seederr, "%s", err);
		return -1;
	}
	return seednews(j);
}

vlong
o9_hx_seedclose(vlong h)
{
	if(h < 0 || h >= nseed)
		return -1;
	if(seeds[h] != nil){
		seed_stop(seeds[h]);
		seeds[h] = nil;
	}
	return 0;
}

O9String*
o9_hx_seedaddr(vlong h)
{
	char *a;

	if(h < 0 || h >= nseed || seeds[h] == nil)
		return nil;
	a = seed_addr(seeds[h]);
	if(a == nil)
		return nil;
	return o9_string_new(a, strlen(a));
}

O9String*
o9_hx_seederr(void)
{
	return o9_string_new(seederr, strlen(seederr));
}

vlong
o9_hx_feed(O9String *addr, O9String *cap)
{
	uchar key[32], enc[32];
	void *c;
	int i, hasenc;

	if(addr == nil || cap == nil){
		snprint(feederr, sizeof feederr, "feed: missing address or key");
		return -1;
	}
	if(capability(cap, key, enc, &hasenc) < 0){
		snprint(feederr, sizeof feederr,
			"feed: capability is not 64 (or 128) hex chars");
		return -1;
	}
	for(i = 0; i < MaxFeed; i++)
		if(feeds[i] == nil)
			break;
	if(i == MaxFeed){
		snprint(feederr, sizeof feederr, "feed: too many open feeds");
		return -1;
	}
	c = hx_feeddial_enc(o9_string_data(addr), key, hasenc ? enc : nil,
		feederr, sizeof feederr);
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
