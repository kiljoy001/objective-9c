#include <u.h>
#include <libc.h>
#include "tweetnacl_p9.h"
#include "o9_noise.h"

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
	u8 A[32], B[32], E1[32], E2[32];
	u8 m1[256], m2[256], m3[256];
	u8 w1[256], w2[256], w3[256];
	u8 wh[64], wtx[32], wrx[32];
	Noise i, r;
	int n1, n2, n3, plen;

	fmtinstall('H', encodefmt);
	if(hex2bin("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f", A, 32) < 0
	|| hex2bin("202122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f", B, 32) < 0
	|| hex2bin("404142434445464748494a4b4c4d4e4f505152535455565758595a5b5c5d5e5f", E1, 32) < 0
	|| hex2bin("606162636465666768696a6b6c6d6e6f707172737475767778797a7b7c7d7e7f", E2, 32) < 0)
		sysfatal("seed");

	noise_init(&i, 1, A, nil);
	noise_init(&r, 0, B, nil);
	noise_set_ephemeral(&i, E1);
	noise_set_ephemeral(&r, E2);

	if(noise_write(&i, nil, 0, m1, &n1) < 0
	|| noise_read(&r, m1, n1, nil, &plen) < 0)
		sysfatal("m1: %r");
	print("h1 %.*H\n", 64, i.h);

	if(noise_write(&r, nil, 0, m2, &n2) < 0
	|| noise_read(&i, m2, n2, nil, &plen) < 0)
		sysfatal("m2: %r");
	print("h2 %.*H\n", 64, i.h);
	print("ck2 %.*H\n", 64, i.ck);
	print("k2  %.*H\n", 32, i.k);
	print("n2  %d\n", (int)i.nonce);

	if(noise_write(&i, nil, 0, m3, &n3) < 0
	|| noise_read(&r, m3, n3, nil, &plen) < 0)
		sysfatal("m3: %r");

	print("m1 %.*H\n", n1, m1);
	print("m2 %.*H\n", n2, m2);
	print("m3 %.*H\n", n3, m3);
	print("h  %.*H\n", 64, i.h);
	print("tx %.*H\n", 32, i.tx);
	print("rx %.*H\n", 32, i.rx);

	if(hex2bin("2543b92ff1095511476adc8369db6ddc933665a11978dda1404ee1066ca9559d", w1, n1) < 0
	|| hex2bin("174553b456dddfc6908ecab1c101fe6ab21e2baa0617795b7d43a63482993fd556d557ff456f97f09a539cfd90692bb1aff5307325a3e2e70757c66f760469197c0e39d01735e43f4743edb557559f97a986cc2e506ccd200063f7646ae32997", w2, n2) < 0
	|| hex2bin("7772fe624cc4fbd0312eb2c2dc156f128f9f367d2b88d998c785ca1b830f549c382d299834dccfb219855367795e864a04af001b857176146c39463bb75a3d20", w3, n3) < 0
	|| hex2bin("6054e7565d3a493315f1b043216e06529f521c583ba231ee4e3e825b6a627a7dc40915d5fe03e3cf6774eba79181eeb16b4a1400556b47ad7ba014b6648e10f4", wh, 64) < 0
	|| hex2bin("d206dda4c126572806b7fb77e43d2a10b72254cf3c13a1b149b9f2d7aa260799", wtx, 32) < 0
	|| hex2bin("8c3c5c71b92291eba2734898e25f0ebec1bf11b11b24ec20b2a31af73d083182", wrx, 32) < 0)
		sysfatal("vector");

	if(memcmp(m1, w1, n1) != 0 || memcmp(m2, w2, n2) != 0
	|| memcmp(m3, w3, n3) != 0 || memcmp(i.h, wh, 64) != 0
	|| memcmp(r.h, wh, 64) != 0 || memcmp(i.tx, wtx, 32) != 0
	|| memcmp(i.rx, wrx, 32) != 0 || memcmp(r.tx, wrx, 32) != 0
	|| memcmp(r.rx, wtx, 32) != 0){
		print("FAIL\n");
		exits("fail");
	}
	print("PASS\n");
	exits(nil);
}
