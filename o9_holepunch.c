/* vendored from hyper9 holepunch.c: PEER_HANDSHAKE payloads. */
#include <u.h>
#include <libc.h>
#include "monocypher.h"
#include "tweetnacl_p9.h"
#include "o9_holepunch.h"

void randombytes(u8*, u64);

static int
putuint(u8 *p, uvlong n)
{
	int i;

	if(n <= 0xfc){ p[0] = n; return 1; }
	if(n <= 0xffff){ p[0] = 0xfd; p[1] = n; p[2] = n >> 8; return 3; }
	if(n <= 0xffffffffULL){
		p[0] = 0xfe;
		for(i = 0; i < 4; i++) p[1+i] = n >> (8*i);
		return 5;
	}
	p[0] = 0xff;
	for(i = 0; i < 8; i++) p[1+i] = n >> (8*i);
	return 9;
}

static int
getuint(u8 *p, int n, uvlong *v)
{
	uvlong x;
	int i;

	if(n < 1) return -1;
	if(p[0] <= 0xfc){ *v = p[0]; return 1; }
	if(p[0] == 0xfd){
		if(n < 3) return -1;
		*v = p[1] | p[2] << 8;
		return 3;
	}
	if(p[0] == 0xfe){
		if(n < 5) return -1;
		x = 0;
		for(i = 0; i < 4; i++) x |= (uvlong)p[1+i] << (8*i);
		*v = x;
		return 5;
	}
	if(n < 9) return -1;
	x = 0;
	for(i = 0; i < 8; i++) x |= (uvlong)p[1+i] << (8*i);
	*v = x;
	return 9;
}

static void
putaddr(u8 *p, DHTAddr *a)
{
	memmove(p, a->ip, 4);
	p[4] = a->port;
	p[5] = a->port >> 8;
}

static void
getaddr(u8 *p, DHTAddr *a)
{
	memmove(a->ip, p, 4);
	a->port = p[4] | p[5] << 8;
}

void
hp_namespace(u8 out[32])
{
	u8 seed[32], buf[33];

	crypto_blake2b(seed, 32, (u8*)"hyperswarm/dht", strlen("hyperswarm/dht"));
	memmove(buf, seed, 32);
	buf[32] = 1;	/* PEER_HOLEPUNCH */
	crypto_blake2b(out, 32, buf, 33);
}

void
hp_secret(u8 out[32], u8 hash[64])
{
	u8 ns[32];

	hp_namespace(ns);
	crypto_blake2b_keyed(out, 32, hash, 64, ns, 32);
}

void
hp_token(u8 out[32], u8 *localSecret, char *host)
{
	crypto_blake2b_keyed(out, 32, localSecret, 32, (u8*)host, strlen(host));
}

int
hp_payload_encode(u8 *out, int cap, HPPayload *p)
{
	int o, flags, i;

	flags = (p->connected ? HPConnected : 0)
		| (p->punching ? HPPunching : 0)
		| (p->naddrs > 0 ? HPAddresses : 0)
		| (p->hasremote ? HPRemoteAddress : 0)
		| (p->hastoken ? HPToken : 0)
		| (p->hasremtoken ? HPRemoteToken : 0);
	o = 0;
	if(cap < 64 + p->naddrs * 6)
		return -1;
	o += putuint(out + o, flags);
	o += putuint(out + o, p->error);
	o += putuint(out + o, p->firewall);
	o += putuint(out + o, p->round);
	if(p->naddrs > 0){
		o += putuint(out + o, p->naddrs);
		for(i = 0; i < p->naddrs; i++){
			putaddr(out + o, &p->addrs[i]);
			o += 6;
		}
	}
	if(p->hasremote){
		putaddr(out + o, &p->remote);
		o += 6;
	}
	if(p->hastoken){
		memmove(out + o, p->token, 32);
		o += 32;
	}
	if(p->hasremtoken){
		memmove(out + o, p->remtoken, 32);
		o += 32;
	}
	return o;
}

int
hp_payload_decode(u8 *in, int len, HPPayload *p)
{
	uvlong flags, v, count;
	int o, m, i;

	memset(p, 0, sizeof *p);
	o = 0;
	if((m = getuint(in + o, len - o, &flags)) < 0) return -1;
	o += m;
	if((m = getuint(in + o, len - o, &v)) < 0) return -1;
	o += m;
	p->error = v;
	if((m = getuint(in + o, len - o, &v)) < 0) return -1;
	o += m;
	p->firewall = v;
	if((m = getuint(in + o, len - o, &v)) < 0) return -1;
	o += m;
	p->round = v;
	p->connected = (flags & HPConnected) != 0;
	p->punching = (flags & HPPunching) != 0;
	if(flags & HPAddresses){
		if((m = getuint(in + o, len - o, &count)) < 0 || count > 16)
			return -1;
		o += m;
		if((uvlong)(len - o) < count * 6)
			return -1;
		p->addrs = mallocz(count * sizeof(DHTAddr), 1);
		if(count > 0 && p->addrs == nil)
			sysfatal("holepunch: %r");
		p->naddrs = count;
		for(i = 0; i < (int)count; i++){
			getaddr(in + o, &p->addrs[i]);
			o += 6;
		}
	}
	if(flags & HPRemoteAddress){
		if(len - o < 6) return -1;
		getaddr(in + o, &p->remote);
		p->hasremote = 1;
		o += 6;
	}
	if(flags & HPToken){
		if(len - o < 32) return -1;
		memmove(p->token, in + o, 32);
		p->hastoken = 1;
		o += 32;
	}
	if(flags & HPRemoteToken){
		if(len - o < 32) return -1;
		memmove(p->remtoken, in + o, 32);
		p->hasremtoken = 1;
		o += 32;
	}
	return 0;
}

static int
secretbox_easy(u8 *c, u8 *m, int mlen, u8 *nonce, u8 *key)
{
	u8 *m2, *c2;
	int r;

	m2 = mallocz(32 + mlen, 1);
	c2 = mallocz(32 + mlen, 1);
	if(m2 == nil || c2 == nil)
		sysfatal("holepunch: %r");
	memmove(m2 + 32, m, mlen);
	r = crypto_secretbox(c2, m2, 32 + mlen, nonce, key);
	memmove(c, c2 + 16, mlen + 16);
	free(m2);
	free(c2);
	return r;
}

static int
secretbox_open_easy(u8 *m, u8 *c, int clen, u8 *nonce, u8 *key)
{
	u8 *m2, *c2;
	int r;

	m2 = mallocz(32 + clen, 1);
	c2 = mallocz(32 + clen, 1);
	if(m2 == nil || c2 == nil)
		sysfatal("holepunch: %r");
	memmove(c2 + 16, c, clen + 16);
	r = crypto_secretbox_open(m2, c2, 32 + clen, nonce, key);
	memmove(m, m2 + 32, clen);
	free(m2);
	free(c2);
	return r;
}

int
hp_encrypt_nonce(u8 *out, int cap, u8 *plain, int len, u8 *secret, u8 *nonce)
{
	if(cap < len + 40)
		return -1;
	memmove(out, nonce, 24);
	if(secretbox_easy(out + 24, plain, len, nonce, secret) != 0)
		return -1;
	return len + 40;
}

int
hp_encrypt(u8 *out, int cap, u8 *plain, int len, u8 *secret)
{
	u8 nonce[24];

	randombytes(nonce, sizeof nonce);
	return hp_encrypt_nonce(out, cap, plain, len, secret, nonce);
}

int
hp_decrypt(u8 *out, int cap, u8 *data, int len, u8 *secret)
{
	if(len < 40 || cap < len - 40)
		return -1;
	if(secretbox_open_easy(out, data + 24, len - 40, data, secret) != 0)
		return -1;
	return len - 40;
}

int
hp_message_encode(u8 *out, int cap, int mode, uvlong id, u8 *payload,
	int plen, DHTAddr *peer)
{
	int o, flags;

	flags = peer != nil ? 1 : 0;
	o = 0;
	if(cap < 8 + plen + (peer != nil ? 6 : 0))
		return -1;
	o += putuint(out + o, flags);
	o += putuint(out + o, mode);
	o += putuint(out + o, id);
	o += putuint(out + o, plen);
	memmove(out + o, payload, plen);
	o += plen;
	if(peer != nil){
		putaddr(out + o, peer);
		o += 6;
	}
	return o;
}

int
hp_message_decode(u8 *in, int len, int *mode, uvlong *id, u8 **payload,
	int *plen, DHTAddr *peer, int *haspeer)
{
	uvlong flags, m, l;
	int o, n;

	o = 0;
	if((n = getuint(in + o, len - o, &flags)) < 0) return -1;
	o += n;
	if((n = getuint(in + o, len - o, &m)) < 0) return -1;
	o += n;
	*mode = m;
	if((n = getuint(in + o, len - o, id)) < 0) return -1;
	o += n;
	if((n = getuint(in + o, len - o, &l)) < 0) return -1;
	o += n;
	if(l > (uvlong)(len - o)) return -1;
	*payload = in + o;
	*plen = l;
	o += l;
	*haspeer = 0;
	if(flags & 1){
		if(len - o < 6) return -1;
		getaddr(in + o, peer);
		*haspeer = 1;
	}
	return 0;
}
