#include <u.h>
#include <libc.h>
#include "o9_nstream.h"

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
	u8 n0[32], n1[32], n2[32], w0[32], w1[32], w2[32];
	u8 hash[64], id[32], wid[32], wid2[32];
	u8 f1[512], f2[512], f3[512], fid[512], fid2[512];
	u8 msg[256];
	NStream i, r;
	int n1_, n2_, n3_, nid, nid2, m, tag;

	fmtinstall('H', encodefmt);
	if(hex2bin("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f", A, 32) < 0
	|| hex2bin("202122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f", B, 32) < 0
	|| hex2bin("404142434445464748494a4b4c4d4e4f505152535455565758595a5b5c5d5e5f", E1, 32) < 0
	|| hex2bin("606162636465666768696a6b6c6d6e6f707172737475767778797a7b7c7d7e7f", E2, 32) < 0
	|| hex2bin("a931a0155b5c09e6d28628236af83c4b8a6af9af60986edeede9dc5d63192bf7", w0, 32) < 0
	|| hex2bin("742c9d833d430af4c48a8705e91631eecf295442bbca18996e597097723b1061", w1, 32) < 0
	|| hex2bin("aab97d097471f56651b0460ffc8aaa7d3342f7377597d60b925a1dac689adcbf", w2, 32) < 0
	|| hex2bin("6054e7565d3a493315f1b043216e06529f521c583ba231ee4e3e825b6a627a7dc40915d5fe03e3cf6774eba79181eeb16b4a1400556b47ad7ba014b6648e10f4", hash, 64) < 0
	|| hex2bin("b2fa9329769346b38d7906ee325b58c3e7da46ccb5d8298f48fc3aafd75d6c22", wid, 32) < 0
	|| hex2bin("f706c1ec45e81f5e9f3103460f9159a9101f3ea89d7362e97203447b50e92086", wid2, 32) < 0)
		sysfatal("vectors");

	ns_namespace(n0, n1, n2);
	if(memcmp(n0, w0, 32) != 0 || memcmp(n1, w1, 32) != 0 || memcmp(n2, w2, 32) != 0){
		print("namespace %.*H %.*H %.*H\n", 32, n0, 32, n1, 32, n2);
		sysfatal("namespace");
	}
	ns_streamid(id, hash, 1);
	if(memcmp(id, wid, 32) != 0){
		print("id %.*H\n", 32, id);
		sysfatal("streamid initiator");
	}
	ns_streamid(id, hash, 0);
	if(memcmp(id, wid2, 32) != 0){
		print("id %.*H\n", 32, id);
		sysfatal("streamid responder");
	}

	ns_init(&i, 1, A, nil);
	ns_init(&r, 0, B, nil);
	noise_set_ephemeral(&i.noise, E1);
	noise_set_ephemeral(&r.noise, E2);

	if(ns_write_handshake(&i, f1, &n1_) < 0 || ns_read_handshake(&r, f1, n1_) < 0
	|| ns_write_handshake(&r, f2, &n2_) < 0 || ns_read_handshake(&i, f2, n2_) < 0
	|| ns_write_handshake(&i, f3, &n3_) < 0 || ns_read_handshake(&r, f3, n3_) < 0)
		sysfatal("handshake: %r");
	if(!i.noise.complete || !r.noise.complete || memcmp(i.hash, r.hash, 64) != 0)
		sysfatal("handshake state");
	if(memcmp(i.hash, hash, 64) != 0)
		sysfatal("hash differs from node vector");

	if(ns_write_id(&i, fid, &nid) < 0 || ns_write_id(&r, fid2, &nid2) < 0
	|| ns_read_id(&r, fid, nid) < 0 || ns_read_id(&i, fid2, nid2) < 0)
		sysfatal("id exchange");
	if(memcmp(i.txid, r.rxid, 32) != 0 || memcmp(r.txid, i.rxid, 32) != 0)
		sysfatal("id mismatch");
	if(memcmp(i.txid, wid, 32) != 0 || memcmp(i.rxid, wid2, 32) != 0)
		sysfatal("id vector");

	m = ns_write(&i, f1, (u8*)"hello", 5);
	if(m != 3 + 5 + SSABytes || ns_read(&r, msg, f1, m, &tag) != 5
	|| tag != SSMessage || memcmp(msg, "hello", 5) != 0)
		sysfatal("data");

	m = ns_write(&r, f2, (u8*)"hi there", 8);
	if(ns_read(&i, msg, f2, m, &tag) != 8 || memcmp(msg, "hi there", 8) != 0)
		sysfatal("data 2");

	print("PASS\n");
	exits(nil);
}
