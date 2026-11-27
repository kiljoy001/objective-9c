#ifndef TWEETNACL_P9_H
#define TWEETNACL_P9_H

typedef unsigned char u8;
typedef unsigned int u32;
typedef uvlong u64;
typedef vlong i64;

extern void randombytes(u8 *, u64);
int crypto_hash(u8 *out, const u8 *m, u64 n);
int crypto_sign_keypair(u8 *pk, u8 *sk);
int crypto_sign_seed_keypair(u8 *pk, u8 *sk, const u8 *seed);
int crypto_sign(u8 *sm, u64 *smlen, const u8 *m, u64 n, const u8 *sk);
int crypto_sign_open(u8 *m, u64 *mlen, const u8 *sm, u64 n, const u8 *pk);
int crypto_scalarmult_ed25519_noclamp(u8 *q, const u8 *n, const u8 *p);
int crypto_scalarmult_ed25519(u8 *q, const u8 *sk, const u8 *p);
int crypto_secretbox(u8 *c, const u8 *m, u64 d, const u8 *n, const u8 *k);
int crypto_secretbox_open(u8 *m, const u8 *c, u64 d, const u8 *n, const u8 *k);
int crypto_stream_xor(u8 *c, const u8 *m, u64 d, const u8 *n, const u8 *k);

#endif
