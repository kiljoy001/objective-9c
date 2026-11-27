/* vendored from hyper9 o9_noise.c: the Holepunch Noise XX / secretstream
 * implementation, pinned by the vectors in stdlib/e2e_nstream.o9
 * (namespace, stream ids, handshake hash all match Node).
 */
#include <u.h>
#include <libc.h>
#include "monocypher.h"
#include "tweetnacl_p9.h"
#include "o9_noise.h"

void randombytes(u8*, u64);

static void
put64le(u8 *p, u64 v)
{
	int i;

	for(i = 0; i < 8; i++)
		p[i] = v >> (8*i);
}

static void
mnonce(u8 nonce[12], u64 c)
{
	memset(nonce, 0, 12);
	nonce[4] = c;
	nonce[5] = c >> 8;
	nonce[6] = c >> 16;
	nonce[7] = c >> 24;
}

static void
hmac_blake2b(u8 out[64], u8 *key, int keylen, u8 *data, int datalen)
{
	u8 k[128], ipad[128], opad[128], inner[64];
	crypto_blake2b_ctx ctx;
	int i;

	memset(k, 0, sizeof k);
	if(keylen > 128)
		crypto_blake2b(k, 64, key, keylen);
	else if(keylen > 0)
		memmove(k, key, keylen);
	for(i = 0; i < 128; i++){
		ipad[i] = k[i] ^ 0x36;
		opad[i] = k[i] ^ 0x5c;
	}
	crypto_blake2b_init(&ctx, 64);
	crypto_blake2b_update(&ctx, ipad, 128);
	if(datalen > 0)
		crypto_blake2b_update(&ctx, data, datalen);
	crypto_blake2b_final(&ctx, inner);
	crypto_blake2b_init(&ctx, 64);
	crypto_blake2b_update(&ctx, opad, 128);
	crypto_blake2b_update(&ctx, inner, 64);
	crypto_blake2b_final(&ctx, out);
}

static void
hkdf(u8 *salt, int saltlen, u8 *ikm, int ikmlen, u8 *out, int outlen)
{
	u8 prk[64], t[64], buf[65];
	int i, j, n, tlen;

	hmac_blake2b(prk, salt, saltlen, ikm, ikmlen);
	n = (outlen + 63) / 64;
	tlen = 0;
	for(i = 1; i <= n; i++){
		memmove(buf, t, tlen);
		buf[tlen] = i;
		hmac_blake2b(t, prk, 64, buf, tlen + 1);
		tlen = 64;
		for(j = 0; j < 64 && (i-1)*64 + j < outlen; j++)
			out[(i-1)*64 + j] = t[j];
	}
}

static void
mixhash(Noise *n, u8 *data, int len)
{
	crypto_blake2b_ctx ctx;

	crypto_blake2b_init(&ctx, 64);
	crypto_blake2b_update(&ctx, n->h, 64);
	if(len > 0)
		crypto_blake2b_update(&ctx, data, len);
	crypto_blake2b_final(&ctx, n->h);
}

static void
aead_encrypt(u8 *key, u64 ctr, u8 *ad, int adlen, u8 *pt, int ptlen, u8 *out)
{
	u8 nonce[12], zeros[64], polykey[64];
	u8 *buf;
	int n, pad, maclen;

	mnonce(nonce, ctr);
	memset(zeros, 0, 64);
	crypto_chacha20_ietf(polykey, zeros, 64, key, nonce, 0);
	if(ptlen > 0)
		crypto_chacha20_ietf(out, pt, ptlen, key, nonce, 1);

	maclen = adlen + ((16 - adlen%16)%16)
		+ ptlen + ((16 - ptlen%16)%16) + 16;
	buf = mallocz(maclen, 1);
	if(buf == nil)
		sysfatal("noise: %r");
	n = 0;
	if(adlen > 0){
		memmove(buf, ad, adlen);
		n = adlen;
	}
	pad = (16 - n%16)%16;
	n += pad;
	if(ptlen > 0){
		memmove(buf+n, out, ptlen);
		n += ptlen;
	}
	pad = (16 - n%16)%16;
	n += pad;
	put64le(buf+n, adlen);
	n += 8;
	put64le(buf+n, ptlen);
	n += 8;
	crypto_poly1305(out+ptlen, buf, n, polykey);
	free(buf);
}

static int
aead_decrypt(u8 *key, u64 ctr, u8 *ad, int adlen, u8 *ct, int ctlen, u8 *out)
{
	u8 nonce[12], zeros[64], polykey[64], mac[16];
	u8 *buf;
	int n, pad, ptlen, maclen;

	if(ctlen < 16)
		return -1;
	ptlen = ctlen - 16;
	mnonce(nonce, ctr);
	memset(zeros, 0, 64);
	crypto_chacha20_ietf(polykey, zeros, 64, key, nonce, 0);

	maclen = adlen + ((16 - adlen%16)%16)
		+ ptlen + ((16 - ptlen%16)%16) + 16;
	buf = mallocz(maclen, 1);
	if(buf == nil)
		sysfatal("noise: %r");
	n = 0;
	if(adlen > 0){
		memmove(buf, ad, adlen);
		n = adlen;
	}
	pad = (16 - n%16)%16;
	n += pad;
	if(ptlen > 0){
		memmove(buf+n, ct, ptlen);
		n += ptlen;
	}
	pad = (16 - n%16)%16;
	n += pad;
	put64le(buf+n, adlen);
	n += 8;
	put64le(buf+n, ptlen);
	n += 8;
	crypto_poly1305(mac, buf, n, polykey);
	free(buf);
	if(crypto_verify16(mac, ct+ptlen) != 0)
		return -1;
	if(ptlen > 0)
		crypto_chacha20_ietf(out, ct, ptlen, key, nonce, 1);
	return 0;
}

static int
encryptandhash(Noise *n, u8 *pt, int ptlen, u8 *out)
{
	if(!n->hask){
		if(ptlen > 0)
			memmove(out, pt, ptlen);
		mixhash(n, pt, ptlen);
		return ptlen;
	}
	aead_encrypt(n->k, n->nonce, n->h, 64, pt, ptlen, out);
	mixhash(n, out, ptlen + 16);
	n->nonce++;
	return ptlen + 16;
}

static int
decryptandhash(Noise *n, u8 *ct, int ctlen, u8 *out, int cap)
{
	u8 *tmp;
	int ptlen;

	if(!n->hask){
		if(out != nil){
			if(ctlen > cap)
				return -1;
			if(ctlen > 0)
				memmove(out, ct, ctlen);
		}
		mixhash(n, ct, ctlen);
		return ctlen;
	}
	if(ctlen < 16)
		return -1;
	ptlen = ctlen - 16;
	/*
	 * Callers such as the handshake reader pass a nil payload to drop
	 * the peer's payload.  Decrypt into scratch in that case, and never
	 * write more than the caller's cap: the ciphertext length is chosen
	 * by the peer.
	 */
	tmp = out;
	if(out == nil){
		tmp = mallocz(ptlen > 0 ? ptlen : 1, 1);
		if(tmp == nil)
			sysfatal("noise: %r");
	} else if(ptlen > cap)
		return -1;
	if(aead_decrypt(n->k, n->nonce, n->h, 64, ct, ctlen, tmp) < 0){
		if(out == nil)
			free(tmp);
		return -1;
	}
	mixhash(n, ct, ctlen);
	n->nonce++;
	if(out == nil)
		free(tmp);
	return ptlen;
}

static void
mixkey(Noise *n, u8 dh[32])
{
	u8 out[128];

	hkdf(n->ck, 64, dh, 32, out, 128);
	memmove(n->ck, out, 64);
	memmove(n->k, out+64, 32);
	n->hask = 1;
	n->nonce = 0;
}

static void
split(Noise *n)
{
	u8 out[128];

	hkdf(n->ck, 64, nil, 0, out, 128);
	if(n->initiator){
		memmove(n->tx, out, 32);
		memmove(n->rx, out+64, 32);
	} else {
		memmove(n->rx, out, 32);
		memmove(n->tx, out+64, 32);
	}
	n->complete = 1;
}

static void
genephemeral(Noise *n)
{
	u8 seed[32];

	if(n->eseedset){
		memmove(seed, n->eseed, 32);
		memset(n->eseed, 0, 32);
		n->eseedset = 0;
	} else
		randombytes(seed, 32);
	crypto_sign_seed_keypair(n->e_pub, n->e_sec, seed);
	memset(seed, 0, 32);
}

static int
dh(u8 out[32], u8 *sk, u8 *pk)
{
	return crypto_scalarmult_ed25519(out, sk, pk);
}

void
noise_init(Noise *n, int initiator, u8 *static_seed, u8 *remote_static)
{
	static char proto[] = "Noise_XX_Ed25519_ChaChaPoly_BLAKE2b";

	memset(n, 0, sizeof *n);
	n->initiator = initiator;
	crypto_sign_seed_keypair(n->s_pub, n->s_sec, static_seed);
	memmove(n->h, proto, strlen(proto));
	memmove(n->ck, n->h, 64);
	mixhash(n, nil, 0);
	if(remote_static != nil)
		memmove(n->rs, remote_static, 32);
}

void
noise_set_ephemeral(Noise *n, u8 *seed)
{
	memmove(n->eseed, seed, 32);
	n->eseedset = 1;
}

int
noise_write(Noise *n, u8 *payload, int plen, u8 *out, int *outlen)
{
	u8 tmp[32];
	int o, m;

	if(n->complete){
		werrstr("noise: complete");
		return -1;
	}
	o = 0;
	if(n->initiator && n->step == 0){
		genephemeral(n);
		memmove(out+o, n->e_pub, 32);
		o += 32;
		mixhash(n, n->e_pub, 32);
		m = encryptandhash(n, payload, plen, out+o);
		if(m < 0)
			return -1;
		o += m;
	} else if(!n->initiator && n->step == 1){
		genephemeral(n);
		memmove(out+o, n->e_pub, 32);
		o += 32;
		mixhash(n, n->e_pub, 32);
		if(dh(tmp, n->e_sec, n->re) < 0)
			return -1;
		mixkey(n, tmp);
		m = encryptandhash(n, n->s_pub, 32, out+o);
		if(m < 0)
			return -1;
		o += m;
		if(dh(tmp, n->s_sec, n->re) < 0)
			return -1;
		mixkey(n, tmp);
		m = encryptandhash(n, payload, plen, out+o);
		if(m < 0)
			return -1;
		o += m;
	} else if(n->initiator && n->step == 2){
		m = encryptandhash(n, n->s_pub, 32, out+o);
		if(m < 0)
			return -1;
		o += m;
		if(dh(tmp, n->s_sec, n->re) < 0)
			return -1;
		mixkey(n, tmp);
		m = encryptandhash(n, payload, plen, out+o);
		if(m < 0)
			return -1;
		o += m;
	} else {
		werrstr("noise: bad write step");
		return -1;
	}
	n->step++;
	if(n->step == 3)
		split(n);
	*outlen = o;
	return 0;
}

int
noise_read(Noise *n, u8 *msg, int mlen, u8 *payload, int cap, int *plen)
{
	u8 tmp[32];
	int o, m;

	if(n->complete){
		werrstr("noise: complete");
		return -1;
	}
	o = 0;
	if(!n->initiator && n->step == 0){
		if(mlen < 32)
			return -1;
		memmove(n->re, msg, 32);
		o = 32;
		mixhash(n, n->re, 32);
		m = decryptandhash(n, msg+o, mlen-o, payload, cap);
		if(m < 0)
			return -1;
		*plen = m;
	} else if(n->initiator && n->step == 1){
		if(mlen < 32)
			return -1;
		memmove(n->re, msg, 32);
		o = 32;
		mixhash(n, n->re, 32);
		if(dh(tmp, n->e_sec, n->re) < 0)
			return -1;
		mixkey(n, tmp);
		if(mlen-o < 48)
			return -1;
		m = decryptandhash(n, msg+o, 48, n->rs, 32);
		if(m != 32)
			return -1;
		o += 48;
		if(dh(tmp, n->e_sec, n->rs) < 0)
			return -1;
		mixkey(n, tmp);
		m = decryptandhash(n, msg+o, mlen-o, payload, cap);
		if(m < 0)
			return -1;
		*plen = m;
	} else if(!n->initiator && n->step == 2){
		if(mlen < 48)
			return -1;
		m = decryptandhash(n, msg, 48, n->rs, 32);
		if(m != 32)
			return -1;
		o = 48;
		if(dh(tmp, n->e_sec, n->rs) < 0)
			return -1;
		mixkey(n, tmp);
		m = decryptandhash(n, msg+o, mlen-o, payload, cap);
		if(m < 0)
			return -1;
		*plen = m;
	} else {
		werrstr("noise: bad read step");
		return -1;
	}
	n->step++;
	if(n->step == 3)
		split(n);
	return 0;
}

void
noise_init_ik(Noise *n, int initiator, u8 *static_seed, u8 *remote_static,
	u8 *prologue, int plen)
{
	static char proto[] = "Noise_IK_Ed25519_ChaChaPoly_BLAKE2b";

	memset(n, 0, sizeof *n);
	n->initiator = initiator;
	crypto_sign_seed_keypair(n->s_pub, n->s_sec, static_seed);
	memmove(n->h, proto, strlen(proto));	/* zero padded to 64 */
	memmove(n->ck, n->h, 64);
	mixhash(n, prologue, plen);
	/* IK preshares the responder's static public key on both sides */
	if(initiator){
		if(remote_static == nil)
			return;
		memmove(n->rs, remote_static, 32);
		mixhash(n, n->rs, 32);
	} else
		mixhash(n, n->s_pub, 32);
}

int
noise_ik_write(Noise *n, u8 *payload, int plen, u8 *out, int *outlen)
{
	u8 tmp[32];
	int o, m;

	if(n->complete){
		werrstr("noise: complete");
		return -1;
	}
	o = 0;
	if(n->initiator && n->step == 0){
		genephemeral(n);
		memmove(out + o, n->e_pub, 32);
		o += 32;
		mixhash(n, n->e_pub, 32);
		if(dh(tmp, n->e_sec, n->rs) < 0)
			return -1;
		mixkey(n, tmp);
		m = encryptandhash(n, n->s_pub, 32, out + o);
		if(m < 0)
			return -1;
		o += m;
		if(dh(tmp, n->s_sec, n->rs) < 0)
			return -1;
		mixkey(n, tmp);
		m = encryptandhash(n, payload, plen, out + o);
		if(m < 0)
			return -1;
		o += m;
		n->step = 1;
	} else if(!n->initiator && n->step == 1){
		genephemeral(n);
		memmove(out + o, n->e_pub, 32);
		o += 32;
		mixhash(n, n->e_pub, 32);
		if(dh(tmp, n->e_sec, n->re) < 0)
			return -1;
		mixkey(n, tmp);
		if(dh(tmp, n->e_sec, n->rs) < 0)
			return -1;
		mixkey(n, tmp);
		m = encryptandhash(n, payload, plen, out + o);
		if(m < 0)
			return -1;
		o += m;
		n->step = 2;
		split(n);
	} else {
		werrstr("noise: bad ik write step");
		return -1;
	}
	*outlen = o;
	return 0;
}

int
noise_ik_read(Noise *n, u8 *msg, int mlen, u8 *payload, int cap, int *plen)
{
	u8 tmp[32];
	int o, m;

	if(n->complete){
		werrstr("noise: complete");
		return -1;
	}
	o = 0;
	if(!n->initiator && n->step == 0){
		if(mlen < 32)
			return -1;
		memmove(n->re, msg, 32);
		o = 32;
		mixhash(n, n->re, 32);
		if(dh(tmp, n->s_sec, n->re) < 0)
			return -1;
		mixkey(n, tmp);
		if(mlen - o < 48)
			return -1;
		m = decryptandhash(n, msg + o, 48, n->rs, 32);
		if(m != 32)
			return -1;
		o += 48;
		if(dh(tmp, n->s_sec, n->rs) < 0)
			return -1;
		mixkey(n, tmp);
		m = decryptandhash(n, msg + o, mlen - o, payload, cap);
		if(m < 0)
			return -1;
		*plen = m;
		n->step = 1;
	} else if(n->initiator && n->step == 1){
		if(mlen < 32)
			return -1;
		memmove(n->re, msg, 32);
		o = 32;
		mixhash(n, n->re, 32);
		if(dh(tmp, n->e_sec, n->re) < 0)
			return -1;
		mixkey(n, tmp);
		if(dh(tmp, n->s_sec, n->re) < 0)
			return -1;
		mixkey(n, tmp);
		m = decryptandhash(n, msg + o, mlen - o, payload, cap);
		if(m < 0)
			return -1;
		*plen = m;
		n->step = 2;
		split(n);
	} else {
		werrstr("noise: bad ik read step");
		return -1;
	}
	return 0;
}
