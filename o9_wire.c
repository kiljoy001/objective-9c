#include <u.h>
#include <libc.h>
#define MONO_PLAN9
#include "monocypher.h"
#include "tweetnacl_p9.h"
#include "o9_noise.h"
#include "o9_secretstream.h"
#include "o9_nstream.h"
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
getstream(int64 h)
{
	if(h < 0 || h >= MaxStream)
		return nil;
	return streams[h];
}

static int64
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
int64
o9_nz_init(O9String *seedhex, int64 initiator, O9String *remotepub)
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
int64
o9_nz_ephemeral(int64 h, O9String *seedhex)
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
o9_nz_write_handshake(int64 h)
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
int64
o9_nz_read_handshake(int64 h, O9String *frame)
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
o9_nz_write_id(int64 h)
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
int64
o9_nz_read_id(int64 h, O9String *frame)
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
o9_nz_hash(int64 h)
{
	NStream *s;

	s = getstream(h);
	if(s == nil)
		return nil;
	return hexstring(s->hash, 64);
}

/* nztxid(handle) / nzrxid(handle) -> 32-byte stream ids, hex. */
O9String*
o9_nz_txid(int64 h)
{
	NStream *s;

	s = getstream(h);
	if(s == nil)
		return nil;
	return hexstring(s->txid, 32);
}

O9String*
o9_nz_rxid(int64 h)
{
	NStream *s;

	s = getstream(h);
	if(s == nil)
		return nil;
	return hexstring(s->rxid, 32);
}

/* nzsend(handle, datahex) -> hex frame, or nil. */
O9String*
o9_nz_send(int64 h, O9String *datahex)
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
o9_nz_recv(int64 h, O9String *framehex)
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
o9_nz_ns(int64 which)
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
o9_nz_sid(O9String *hashhex, int64 initiator)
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
int64
o9_nz_free(int64 h)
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
