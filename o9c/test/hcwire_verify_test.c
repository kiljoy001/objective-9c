/*
 * v1 multi-signer tree signatures: the signable uses the manifest hash,
 * not the core key, and a partial (patch) proof is still bound by the
 * signer's signature over the new tree.
 */
#include <u.h>
#include <libc.h>
#include "tweetnacl_p9.h"
#include "o9_hcwire.h"

static void
put64le(u8 *p, uvlong v)
{
	int i;

	for(i = 0; i < 8; i++)
		p[i] = v >> (8*i);
}

static int
putsmall(u8 *p, uvlong v)
{
	if(v > 0xfc)
		return -1;
	p[0] = v;
	return 1;
}

void
threadmain(int argc, char **argv)
{
	HXManifest m;
	u8 seed[32], pk[32], sk[64], mh[32], th[32], th2[32];
	u8 msg[80], sm[144], blob[256], sig[64];
	u64 smlen;
	int i, o, fail;

	memset(&m, 0, sizeof m);
	memset(seed, 7, sizeof seed);
	for(i = 0; i < 32; i++){
		th[i] = i;
		th2[i] = 255 - i;
	}
	crypto_sign_seed_keypair(pk, sk, seed);
	m.version = 1;
	m.allowPatch = 0;
	m.quorum = 1;
	m.nsigners = 1;
	USED(argc);
	USED(argv);
	m.signers = mallocz(sizeof(HXSigner), 1);
	if(m.signers == nil)
		threadexitsall("fail");
	memmove(m.signers[0].pk, pk, 32);

	hx_manifest_key(mh, &m);
	memmove(msg, mh, 32);
	memmove(msg + 32, th, 32);
	put64le(msg + 64, 3);
	put64le(msg + 72, 0);
	if(crypto_sign(sm, &smlen, msg, 80, sk) != 0)
		threadexitsall("fail");
	memmove(sig, sm, 64);

	fail = 0;
	if(hx_test_verify_th(&m, th, 3, 0, sig, 64) != 0){
		print("FAIL v1 bare signature\n");
		fail = 1;
	} else
		print("ok v1 bare signature\n");

	/* The manifest hash covers allowPatch, so re-sign for the patch form. */
	m.allowPatch = 1;
	hx_manifest_key(mh, &m);
	memmove(msg, mh, 32);
	memmove(msg + 32, th, 32);
	put64le(msg + 64, 3);
	put64le(msg + 72, 0);
	if(crypto_sign(sm, &smlen, msg, 80, sk) != 0)
		threadexitsall("fail");
	memmove(sig, sm, 64);
	o = 0;
	o += putsmall(blob + o, 1);	/* proofs */
	o += putsmall(blob + o, 0);	/* signer */
	memmove(blob + o, sig, 64);
	o += 64;
	o += putsmall(blob + o, 1);	/* patch length */
	o += putsmall(blob + o, 1);	/* patch nodes */
	o += putsmall(blob + o, 0);	/* node index */
	o += putsmall(blob + o, 3);	/* node size */
	memmove(blob + o, th, 32);
	o += 32;

	if(hx_test_verify_th(&m, th, 3, 0, blob, o) != 0){
		print("FAIL v1 patch signature\n");
		fail = 1;
	} else
		print("ok v1 patch signature\n");

	blob[2] ^= 1;			/* first signature byte */
	if(hx_test_verify_th(&m, th, 3, 0, blob, o) == 0){
		print("FAIL tampered patch signature accepted\n");
		fail = 1;
	} else
		print("ok tampered patch rejected\n");
	blob[2] ^= 1;

	if(hx_test_verify_th(&m, th2, 3, 0, blob, o) == 0){
		print("FAIL signature accepted for another tree\n");
		fail = 1;
	} else
		print("ok wrong tree rejected\n");

	/* A single signer that disallows patch uses a bare 64-byte signature. */
	m.allowPatch = 0;
	hx_manifest_key(mh, &m);
	memmove(msg, mh, 32);
	memmove(msg + 32, th, 32);
	put64le(msg + 64, 3);
	put64le(msg + 72, 0);
	if(crypto_sign(sm, &smlen, msg, 80, sk) != 0)
		threadexitsall("fail");
	memmove(sig, sm, 64);
	if(hx_test_verify_th(&m, th, 3, 0, sig, 64) != 0){
		print("FAIL v1 single bare signature\n");
		fail = 1;
	} else
		print("ok v1 single bare signature\n");

	free(m.signers);
	print(fail ? "FAILURES\n" : "ALL PASS\n");
	threadexitsall(fail ? "fail" : nil);
}
