#include <u.h>
#include <libc.h>
#include "o9_hypercore.h"

static int fail;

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
	print(fail ? "FAILURES\n" : "ALL PASS\n");
	exits(fail ? "fail" : nil);
}
