#include <u.h>
#include <libc.h>
#include "o9_secretstream.h"

static int
hex2bin(char *s, u8 *b, int n)
{
	int i, hi, lo;

	for(i = 0; i < n; i++){
		hi = s[2*i];
		lo = s[2*i+1];
		if(hi >= '0' && hi <= '9') hi -= '0';
		else if(hi >= 'a' && hi <= 'f') hi = hi - 'a' + 10;
		else if(hi >= 'A' && hi <= 'F') hi = hi - 'A' + 10;
		else return -1;
		if(lo >= '0' && lo <= '9') lo -= '0';
		else if(lo >= 'a' && lo <= 'f') lo = lo - 'a' + 10;
		else if(lo >= 'A' && lo <= 'F') lo = lo - 'A' + 10;
		else return -1;
		b[i] = (hi << 4) | lo;
	}
	return 0;
}

void
main(void)
{
	SStream p, q;
	u8 key[32], hdr[24];
	u8 w1[64], w2[64], w3[64], c[64], m[64];
	int n, tag;

	fmtinstall('H', encodefmt);
	if(hex2bin("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f", key, 32) < 0
	|| hex2bin("7e938aa1710f1f9b77036180c77b611ab506644ce95f29a7", hdr, 24) < 0
	|| hex2bin("d935f014577808498f2e7b1f1a1e1b27b069d39b3a37", w1, 22) < 0
	|| hex2bin("e9c4363114faa897285c7672e31d87b2156c2d95f249", w2, 22) < 0
	|| hex2bin("0e9aa58dcf8c18d1f8959afd0fa8abbf09", w3, 17) < 0)
		sysfatal("vectors");

	ss_init(&p, hdr, key);
	n = ss_push(&p, c, (u8*)"hello", 5, SSMessage);
	if(n != 22 || memcmp(c, w1, 22) != 0){
		print("c1 %.*H\n", n, c);
		sysfatal("push 1");
	}
	n = ss_push(&p, c, (u8*)"world", 5, SSMessage);
	if(n != 22 || memcmp(c, w2, 22) != 0){
		print("c2 %.*H\n", n, c);
		sysfatal("push 2");
	}
	n = ss_push(&p, c, nil, 0, SSFinal);
	if(n != 17 || memcmp(c, w3, 17) != 0){
		print("cf %.*H\n", n, c);
		sysfatal("push final");
	}

	ss_init(&q, hdr, key);
	n = ss_pull(&q, m, w1, 22, &tag);
	if(n != 5 || tag != SSMessage || memcmp(m, "hello", 5) != 0)
		sysfatal("pull 1");
	n = ss_pull(&q, m, w2, 22, &tag);
	if(n != 5 || tag != SSMessage || memcmp(m, "world", 5) != 0)
		sysfatal("pull 2");
	n = ss_pull(&q, m, w3, 17, &tag);
	if(n != 0 || tag != SSFinal)
		sysfatal("pull final");

	/* a flipped byte must fail without moving the state */
	ss_init(&q, hdr, key);
	w1[3] ^= 1;
	if(ss_pull(&q, m, w1, 22, &tag) >= 0)
		sysfatal("forgery accepted");
	w1[3] ^= 1;
	n = ss_pull(&q, m, w1, 22, &tag);
	if(n != 5 || memcmp(m, "hello", 5) != 0)
		sysfatal("state moved on failure");

	print("PASS\n");
	exits(nil);
}
