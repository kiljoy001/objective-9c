/* vendored from hyper9 o9_nstream.c: the Holepunch Noise XX / secretstream
 * implementation, pinned by the vectors in stdlib/e2e_nstream.o9
 * (namespace, stream ids, handshake hash all match Node).
 */
#include <u.h>
#include <libc.h>
#include "monocypher.h"
#include "o9_nstream.h"

void randombytes(u8*, u64);

static void
put24(u8 *p, int n)
{
	p[0] = n;
	p[1] = n >> 8;
	p[2] = n >> 16;
}

static int
get24(u8 *p)
{
	return p[0] | p[1] << 8 | p[2] << 16;
}

void
ns_namespace(u8 ns_initiator[32], u8 ns_responder[32], u8 ns_send[32])
{
	static char name[] = "hyperswarm/secret-stream";
	u8 seed[32], buf[33];

	crypto_blake2b(seed, 32, (u8*)name, strlen(name));
	memmove(buf, seed, 32);
	buf[32] = 0;
	crypto_blake2b(ns_initiator, 32, buf, 33);
	buf[32] = 1;
	crypto_blake2b(ns_responder, 32, buf, 33);
	buf[32] = 2;
	crypto_blake2b(ns_send, 32, buf, 33);
}

void
ns_streamid(u8 out[32], u8 hash[64], int initiator)
{
	u8 ns[3][32];

	ns_namespace(ns[0], ns[1], ns[2]);
	crypto_blake2b_keyed(out, 32, hash, 64, ns[initiator ? 0 : 1], 32);
}

void
ns_init(NStream *s, int initiator, u8 *static_seed, u8 *remote_static)
{
	memset(s, 0, sizeof *s);
	s->initiator = initiator;
	noise_init(&s->noise, initiator, static_seed, remote_static);
}

int
ns_write_handshake(NStream *s, u8 *out, int *outlen)
{
	int n;

	if(noise_write(&s->noise, nil, 0, out + 3, &n) < 0)
		return -1;
	put24(out, n);
	*outlen = n + 3;
	if(s->noise.complete)
		memmove(s->hash, s->noise.h, 64);
	return 0;
}

int
ns_read_handshake(NStream *s, u8 *msg, int len)
{
	int n, plen;

	if(len < 3)
		return -1;
	n = get24(msg);
	if(n != len - 3)
		return -1;
	if(noise_read(&s->noise, msg + 3, n, nil, 0, &plen) < 0)
		return -1;
	if(s->noise.complete)
		memmove(s->hash, s->noise.h, 64);
	return 0;
}

int
ns_write_id(NStream *s, u8 *out, int *outlen)
{
	if(!s->noise.complete || s->idsent)
		return -1;
	randombytes(s->idhdr, SSHeaderLen);
	ss_init(&s->tx, s->idhdr, s->noise.tx);
	ns_streamid(s->txid, s->hash, s->initiator);
	ns_streamid(s->rxid, s->hash, !s->initiator);
	put24(out, 32 + SSHeaderLen);
	memmove(out + 3, s->txid, 32);
	memmove(out + 35, s->idhdr, SSHeaderLen);
	s->idsent = 1;
	*outlen = 3 + 32 + SSHeaderLen;
	return 0;
}

int
ns_read_id(NStream *s, u8 *msg, int len)
{
	u8 want[32];

	if(!s->noise.complete || len != 3 + 32 + SSHeaderLen || get24(msg) != 32 + SSHeaderLen)
		return -1;
	ns_streamid(want, s->hash, !s->initiator);
	if(memcmp(msg + 3, want, 32) != 0)
		return -1;
	ss_init(&s->rx, msg + 35, s->noise.rx);
	s->idrecv = 1;
	return 0;
}

int
ns_write(NStream *s, u8 *out, u8 *data, int len)
{
	if(!s->idsent)
		return -1;
	put24(out, len + SSABytes);
	ss_push(&s->tx, out + 3, data, len, SSMessage);
	return len + 3 + SSABytes;
}

int
ns_read(NStream *s, u8 *out, u8 *msg, int len, int *tag)
{
	int n;

	if(!s->idrecv || len < 3)
		return -1;
	n = get24(msg);
	if(n != len - 3 || n < SSABytes)
		return -1;
	return ss_pull(&s->rx, out, msg + 3, n, tag);
}
