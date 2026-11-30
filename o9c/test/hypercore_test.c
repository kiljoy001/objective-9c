#include <u.h>
#include <libc.h>
#include "o9_hypercore.h"

static int fail;

static int
copyfile(char *from, char *to)
{
	int in, out, n;
	char buf[8192];

	in = open(from, OREAD);
	if(in < 0)
		return -1;
	out = create(to, OWRITE, 0666);
	if(out < 0){
		close(in);
		return -1;
	}
	while((n = read(in, buf, sizeof buf)) > 0)
		if(write(out, buf, n) != n){
			close(in); close(out);
			return -1;
		}
	close(in);
	close(out);
	return n < 0 ? -1 : 0;
}

static void
chk(char *what, char *got, char *want)
{
	if(got == nil || strcmp(got, want) != 0){
		print("FAIL %s\n got  %s\n want %s\n", what, got ? got : "(nil)", want);
		fail = 1;
	} else
		print("ok %s\n", what);
}

void
main(void)
{
	HCFeed *f;
	uvlong idx;
	uchar *data;
	uvlong n;
	char *p;
	int err;
	int v, v2;
	char *q;

	uchar seed[32]; int i; for(i=0;i<32;i++) seed[i]=i;
	if(hc_create_seed(&f, "/tmp/o9-hypercore-c", seed) < 0){
		print("create: %r\n");
		exits("fail");
	}
	chk("key", hc_keyhex(f), "03a107bff3ce10be1d70dd18e74bc09967e4d6309ba50d5f1ddc8664125531b8");
	chk("discovery", hc_discoveryhex(f), "daaf3d66c0c7b35b2a9ca711d5cac1154025f2a37f9dd714ee59a894edaa90a9");

	if(hc_append(f, (uchar*)"", 0, &idx) < 0){ print("append0: %r\n"); exits("fail"); }
	if(hc_append(f, (uchar*)"hello", 5, &idx) < 0){ print("append1: %r\n"); exits("fail"); }
	if(hc_append(f, (uchar*)"world", 5, &idx) < 0){ print("append2: %r\n"); exits("fail"); }
	if(hc_append(f, (uchar*)"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", 100, &idx) < 0){ print("append3: %r\n"); exits("fail"); }
	if(hc_append(f, (uchar*)"final block", 11, &idx) < 0){ print("append4: %r\n"); exits("fail"); }
	chk("treehash", hc_treehashhex(f), "ad49d958b8a2351e89cd7e8c75c1b0107e6b9b8fad5d3c75714b49e9e5a4a868");
	chk("signature", hc_signaturehex(f), "e7133a677163e86ee168f8236b26c086e176fb084d0d803678391d3142a276d99f43e3cca04f1f48e739d7fd06b632f81e2d08647a9468b654277105b637620a");

	if(hc_verify(f) < 0){ print("FAIL verify: %r\n"); fail = 1; } else print("ok verify\n");
	if(hc_get(f, 1, &data, &n) < 0 || n != 5 || memcmp(data, "hello", 5) != 0){
		print("FAIL get\n");
		fail = 1;
	} else print("ok get\n");
	free(data);

	p = hc_proof(f, 1, &err);
	if(p == nil){
		print("FAIL proof %r\n");
		fail = 1;
	} else {
		print("proof for block 1:\n%s\n", p);
		v = hc_verifyproof("03a107bff3ce10be1d70dd18e74bc09967e4d6309ba50d5f1ddc8664125531b8", p);
		if(v != 1){ print("FAIL proof verify %d\n", v); fail = 1; } else print("ok proof verify\n");
		q = strstr(p, "data=");
		if(q)
			q[5] = q[5] == '0' ? '1' : '0';
		v2 = hc_verifyproof("03a107bff3ce10be1d70dd18e74bc09967e4d6309ba50d5f1ddc8664125531b8", p);
		if(v2 == 1){ print("FAIL tampered proof accepted\n"); fail = 1; } else print("ok tamper rejected\n");
		free(p);
	}
	hc_close(f);
	if(hc_open(&f, "/tmp/o9-hypercore-c") < 0){
		print("FAIL reopen: %r\n");
		fail = 1;
	} else {
		print("ok reopen\n");
		if(hc_verify(f) < 0){ print("FAIL reopen verify\n"); fail = 1; } else print("ok reopen verify\n");
		if(hc_get(f, 1, &data, &n) < 0 || n != 5 || memcmp(data, "hello", 5) != 0){
			print("FAIL reopen get\n"); fail = 1;
		} else print("ok reopen get\n");
		free(data);
		hc_close(f);
	}
	/*
	 * Encrypted feed: seed key 0..31, encryption key 32..63, eight blocks.
	 * The stored block 7 (fork 0, index 7) was cross-checked against
	 * libsodium's crypto_generichash/crypto_stream_xor using the Node
	 * default-encryption derivation, not against our own decrypt.
	 */
	{
		HCFeed *e;
		uchar ek[32], *raw, *plain;
		uvlong rn, pn;
		char msg[32], hex[64];

		for(i = 0; i < 32; i++)
			ek[i] = 32 + i;
		if(hc_create_seed_enc(&e, "/tmp/o9-hypercore-enc-c", seed, ek) < 0){
			print("FAIL enc create: %r\n");
			fail = 1;
		} else {
			for(i = 0; i < 8; i++){
				snprint(msg, sizeof msg, "block%d", i);
				if(hc_append(e, (uchar*)msg, strlen(msg), &idx) < 0){
					print("FAIL enc append %d: %r\n", i);
					fail = 1;
					break;
				}
			}
			if(hc_getraw(e, 7, &raw, &rn) < 0 || rn != 14){
				print("FAIL enc raw len\n");
				fail = 1;
			} else {
				for(i = 0; i < 14; i++)
					snprint(hex + 2*i, 3, "%02x", raw[i]);
				chk("enc raw", hex, "73f960271f59df24733312ae9f9b");
				free(raw);
			}
			if(hc_get(e, 7, &plain, &pn) < 0 || pn != 6
			|| memcmp(plain, "block7", 6) != 0){
				print("FAIL enc get\n");
				fail = 1;
			} else {
				print("ok enc get\n");
				free(plain);
			}
			if(hc_verify(e) < 0){
				print("FAIL enc verify\n");
				fail = 1;
			} else print("ok enc verify\n");
			hc_close(e);
			if(hc_open(&e, "/tmp/o9-hypercore-enc-c") < 0){
				print("FAIL enc reopen: %r\n");
				fail = 1;
			} else {
				if(!e->enc
				|| hc_get(e, 7, &plain, &pn) < 0 || pn != 6
				|| memcmp(plain, "block7", 6) != 0){
					print("FAIL enc reopen get\n");
					fail = 1;
				} else {
					print("ok enc reopen\n");
					free(plain);
				}
				hc_close(e);
			}
		}

		/* A blind copy has the marker but not enckey: raw blocks and
		 * verification still work, local plaintext reads do not. */
		{
			int dfd;

			dfd = create("/tmp/o9-hypercore-blind-c", OREAD,
				DMDIR|0777);
			if(dfd < 0){
				print("FAIL blind mkdir: %r\n");
				fail = 1;
				goto blinddone;
			}
			close(dfd);
		}
		{
			char *names[] = {"key", "data", "blocks", "tree",
				"head.tab", "enc"};
			char a[256], b[256];
			int k, okc;

			okc = 1;
			for(k = 0; k < nelem(names); k++){
				snprint(a, sizeof a, "/tmp/o9-hypercore-enc-c/%s",
					names[k]);
				snprint(b, sizeof b, "/tmp/o9-hypercore-blind-c/%s",
					names[k]);
				if(copyfile(a, b) < 0)
					okc = 0;
			}
			if(!okc || hc_open(&e, "/tmp/o9-hypercore-blind-c") < 0){
				print("FAIL blind open: %r\n");
				fail = 1;
			} else {
				if(!e->enc || e->haskey
				|| hc_get(e, 7, &plain, &pn) == 0
				|| hc_getraw(e, 7, &raw, &rn) < 0 || rn != 14){
					print("FAIL blind read gate\n");
					fail = 1;
				} else {
					print("ok blind gate\n");
					free(raw);
				}
				if(hc_verify(e) < 0){
					print("FAIL blind verify\n");
					fail = 1;
				} else print("ok blind verify\n");
				hc_close(e);
			}
		}
blinddone:
		;
	}
	/* Truncate a writable feed: prefix, fork bump, re-sign, append. */
	{
		HCFeed *t;
		uchar *b;
		uvlong bn;
		char m[32];

		b = nil;
		if(hc_create_seed(&t, "/tmp/o9-hypercore-trunc-c", seed) < 0){
			print("FAIL trunc create: %r\n");
			fail = 1;
		} else {
			for(i = 0; i < 4; i++){
				snprint(m, sizeof m, "b%d", i);
				hc_append(t, (uchar*)m, strlen(m), &idx);
			}
			if(hc_truncate(t, 2) < 0 || t->length != 2 || t->fork != 1){
				print("FAIL truncate\n");
				fail = 1;
			} else if(hc_get(t, 0, &b, &bn) < 0 || bn != 2
			|| memcmp(b, "b0", 2) != 0 || hc_get(t, 2, &b, &bn) == 0){
				print("FAIL truncate blocks\n");
				fail = 1;
			} else
				print("ok truncate\n");
			free(b);
			if(hc_append(t, (uchar*)"new", 3, &idx) < 0
			|| t->length != 3 || t->fork != 1
			|| hc_get(t, 2, &b, &bn) < 0 || bn != 3
			|| memcmp(b, "new", 3) != 0){
				print("FAIL truncate append\n");
				fail = 1;
			} else
				print("ok truncate append\n");
			free(b);
			if(hc_verify(t) < 0){
				print("FAIL truncate verify\n");
				fail = 1;
			} else print("ok truncate verify\n");
			hc_close(t);
			if(hc_open(&t, "/tmp/o9-hypercore-trunc-c") < 0
			|| t->fork != 1 || t->length != 3 || hc_verify(t) < 0
			|| hc_get(t, 2, &b, &bn) < 0 || bn != 3
			|| memcmp(b, "new", 3) != 0){
				print("FAIL truncate reopen\n");
				fail = 1;
			} else {
				print("ok truncate reopen\n");
				free(b);
			}
			if(t != nil)
				hc_close(t);
		}
	}

	/* The same truncate/append path on an encrypted feed. */
	{
		HCFeed *t;
		uchar ek[32], *b;
		uvlong bn;
		char m[32];

		b = nil;
		for(i = 0; i < 32; i++)
			ek[i] = 32 + i;
		if(hc_create_seed_enc(&t, "/tmp/o9-hypercore-trunc-enc-c", seed, ek) < 0){
			print("FAIL trunc enc create: %r\n");
			fail = 1;
		} else {
			for(i = 0; i < 3; i++){
				snprint(m, sizeof m, "e%d", i);
				hc_append(t, (uchar*)m, strlen(m), &idx);
			}
			if(hc_truncate(t, 1) < 0 || t->length != 1 || t->fork != 1
			|| hc_append(t, (uchar*)"encnew", 6, &idx) < 0
			|| hc_verify(t) < 0
			|| hc_get(t, 1, &b, &bn) < 0 || bn != 6
			|| memcmp(b, "encnew", 6) != 0){
				print("FAIL trunc enc\n");
				fail = 1;
			} else {
				print("ok trunc enc\n");
				free(b);
			}
			hc_close(t);
		}
	}

	/* A two-signer manifest feed, local append/truncate/reopen. */
	{
		HCFeed *t;
		uchar *sd[2];
		uchar s0[32], s1[32], *b;
		uvlong bn;
		char m[32];

		for(i = 0; i < 32; i++){
			s0[i] = i + 1;
			s1[i] = 40 + i;
		}
		sd[0] = s0;
		sd[1] = s1;
		b = nil;
		if(hc_create_manifest(&t, "/tmp/o9-hypercore-man-c", sd, 2, 2, 0, nil) < 0){
			print("FAIL manifest create: %r\n");
			fail = 1;
		} else {
			if(!t->hasman || t->man.nsigners != 2 || t->man.quorum != 2
			|| t->siglen <= 64 || !t->writable){
				print("FAIL manifest shape\n");
				fail = 1;
			} else
				print("ok manifest create\n");
			for(i = 0; i < 3; i++){
				snprint(m, sizeof m, "m%d", i);
				hc_append(t, (uchar*)m, strlen(m), &idx);
			}
			if(hc_verify(t) < 0){
				print("FAIL manifest verify\n");
				fail = 1;
			} else print("ok manifest verify\n");
			{
				uchar pb[8192];
				int pn;

				if(hc_sign_patch(t, 1, pb, sizeof pb, &pn) < 0
				|| pn <= 64 || hc_verify_patch(t, pb, pn, 1) < 0){
					print("FAIL manifest patch signature\n");
					fail = 1;
				} else
					print("ok manifest patch signature\n");
			}
			hc_close(t);
			if(hc_open(&t, "/tmp/o9-hypercore-man-c") < 0){
				print("FAIL manifest reopen: %r\n");
				fail = 1;
			} else {
				if(!t->hasman || t->length != 3 || !t->writable
				|| hc_verify(t) < 0
				|| hc_get(t, 2, &b, &bn) < 0 || bn != 2
				|| memcmp(b, "m2", 2) != 0){
					print("FAIL manifest reopen\n");
					fail = 1;
				} else
					print("ok manifest reopen\n");
				free(b);
				b = nil;
				if(hc_truncate(t, 2) < 0 || hc_append(t, (uchar*)"new", 3, &idx) < 0
				|| hc_verify(t) < 0
				|| hc_get(t, 2, &b, &bn) < 0 || bn != 3
				|| memcmp(b, "new", 3) != 0){
					print("FAIL manifest truncate\n");
					fail = 1;
				} else
					print("ok manifest truncate\n");
				free(b);
				hc_close(t);
			}
		}
	}

	print(fail ? "FAILURES\n" : "ALL PASS\n");
	exits(fail ? "fail" : nil);
}
