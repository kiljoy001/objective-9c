/* vendored from hyper9 o9_secretstream.c: the Holepunch Noise XX / secretstream
 * implementation, pinned by the vectors in stdlib/e2e_nstream.o9
 * (namespace, stream ids, handshake hash all match Node).
 */
#include <u.h>
#include <libc.h>
#include "monocypher.h"
#include "o9_secretstream.h"

static void
put64le(u8 *p, u64 v)
{
	int i;

	for(i = 0; i < 8; i++)
		p[i] = v >> (8*i);
}

static void
chachablock(u8 out[64], SStream *s, u32 ctr)
{
	u8 zero[64];

	memset(zero, 0, 64);
	crypto_chacha20_ietf(out, zero, 64, s->k, s->nonce, ctr);
}

/*
 * XChaCha20 secretstream, matching libsodium exactly.  The nonce is
 * 4 bytes of counter followed by 8 bytes of "inonce", and the counter
 * starts at 1.  Note the libsodium padding quirk after the ciphertext:
 * it pads with (mlen & 15) bytes, not (16 - mlen%16)&15.
 */
void
ss_init(SStream *s, u8 header[SSHeaderLen], u8 key[SSKeyLen])
{
	crypto_chacha20_h(s->k, key, header);
	memset(s->nonce, 0, sizeof s->nonce);
	s->nonce[0] = 1;
	memmove(s->nonce + 4, header + 16, 8);
}

static void
incr(u8 ctr[4])
{
	int i;

	for(i = 0; i < 4; i++)
		if(++ctr[i] != 0)
			break;
}

void
ss_rekey(SStream *s)
{
	u8 buf[40], zero[40];
	int i;

	memmove(buf, s->k, 32);
	memmove(buf + 32, s->nonce + 4, 8);
	memset(zero, 0, sizeof zero);
	crypto_chacha20_ietf(buf, buf, sizeof buf, s->k, s->nonce, 0);
	memmove(s->k, buf, 32);
	memmove(s->nonce + 4, buf + 32, 8);
	memset(s->nonce, 0, 4);
	s->nonce[0] = 1;
	for(i = 0; i < (int)sizeof buf; i++)
		buf[i] = 0;
}

int
ss_push(SStream *s, u8 *out, u8 *msg, int mlen, int tag)
{
	crypto_poly1305_ctx p;
	u8 block[64], ks[64], slen[8], zero[16];
	int i, pad;

	memset(zero, 0, sizeof zero);
	chachablock(block, s, 0);
	crypto_poly1305_init(&p, block);

	memset(block, 0, 64);
	block[0] = tag;
	chachablock(ks, s, 1);
	for(i = 0; i < 64; i++)
		block[i] ^= ks[i];
	crypto_poly1305_update(&p, block, 64);
	out[0] = block[0];

	if(mlen > 0){
		crypto_chacha20_ietf(out + 1, msg, mlen, s->k, s->nonce, 2);
		crypto_poly1305_update(&p, out + 1, mlen);
	}
	/* libsodium: (0x10 - 64 + mlen) & 0xf == mlen & 0xf */
	pad = mlen & 15;
	if(pad > 0)
		crypto_poly1305_update(&p, zero, pad);
	put64le(slen, 0);
	crypto_poly1305_update(&p, slen, 8);
	put64le(slen, 64 + mlen);
	crypto_poly1305_update(&p, slen, 8);
	crypto_poly1305_final(&p, out + 1 + mlen);

	for(i = 0; i < 8; i++)
		s->nonce[4 + i] ^= out[1 + mlen + i];
	incr(s->nonce);
	if((tag & SSRekey) != 0 || (s->nonce[0] | s->nonce[1] | s->nonce[2] | s->nonce[3]) == 0)
		ss_rekey(s);
	return mlen + SSABytes;
}

int
ss_pull(SStream *s, u8 *msg, u8 *in, int inlen, int *tagp)
{
	crypto_poly1305_ctx p;
	u8 block[64], ks[64], slen[8], zero[16], mac[16];
	int i, mlen, pad, tag;

	if(inlen < SSABytes)
		return -1;
	mlen = inlen - SSABytes;
	memset(zero, 0, sizeof zero);
	chachablock(block, s, 0);
	crypto_poly1305_init(&p, block);

	memset(block, 0, 64);
	block[0] = in[0];
	chachablock(ks, s, 1);
	for(i = 0; i < 64; i++)
		block[i] ^= ks[i];
	tag = block[0];
	block[0] = in[0];
	crypto_poly1305_update(&p, block, 64);

	if(mlen > 0)
		crypto_poly1305_update(&p, in + 1, mlen);
	pad = mlen & 15;
	if(pad > 0)
		crypto_poly1305_update(&p, zero, pad);
	put64le(slen, 0);
	crypto_poly1305_update(&p, slen, 8);
	put64le(slen, 64 + mlen);
	crypto_poly1305_update(&p, slen, 8);
	crypto_poly1305_final(&p, mac);

	if(crypto_verify16(mac, in + 1 + mlen) != 0)
		return -1;
	if(mlen > 0)
		crypto_chacha20_ietf(msg, in + 1, mlen, s->k, s->nonce, 2);
	for(i = 0; i < 8; i++)
		s->nonce[4 + i] ^= mac[i];
	incr(s->nonce);
	if((tag & SSRekey) != 0 || (s->nonce[0] | s->nonce[1] | s->nonce[2] | s->nonce[3]) == 0)
		ss_rekey(s);
	if(tagp != nil)
		*tagp = tag;
	return mlen;
}
