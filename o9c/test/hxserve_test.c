/*
 * Loopback test of the hypercore sync server: a local feed is served over
 * TCP and read back by the client half of the same wire code.
 *
 * Not part of the .o9 API; this pins the server before it is wrapped in a
 * helper and builtins.
 */
#include <u.h>
#include <libc.h>
#include "monocypher.h"
#include "o9_nstream.h"
#include "o9_secretstream.h"
#include "o9_protomux.h"
#include "o9_hcwire.h"
#include "o9_hypercore.h"

void randombytes(u8*, u64);

enum { MaxFrame = 1 << 20 };

static NStream cns;
static PM cpm;
static HXCore *gcore;

static void
clopen(void *v, PMChan *c, u8 *hs, int hl)
{
	USED(v);
	if(hx_onopen(gcore, c, hs, hl) < 0)
		fprint(2, "open: %s\n", gcore->err);
}

static void
clmsg(void *v, PMChan *c, int type, u8 *buf, int len)
{
	USED(v);
	hx_onmsg(gcore, c, type, buf, len);
}
static int cfd;
static u8 *cframe, *cplain;

static int
srvwriten(int fd, u8 *b, int n)
{
	int got, m;

	got = 0;
	while(got < n){
		m = write(fd, b + got, n - got);
		if(m <= 0)
			return -1;
		got += m;
	}
	return 0;
}

/* total length, length prefix retained (ns_read_* check it) */
static int
getframe(int fd, u8 *buf, int max)
{
	int n;

	if(readn(fd, buf, 3) != 3)
		return -1;
	n = buf[0] | buf[1] << 8 | buf[2] << 16;
	if(n <= 0 || n > max - 3)
		return -1;
	if(readn(fd, buf + 3, n) != n)
		return -1;
	return n + 3;
}

static void
clwrite(void *v, u8 *buf, int len)
{
	u8 h[3], *out;
	int n;

	USED(v);
	out = mallocz(len + 64, 1);
	n = ss_push(&cns.tx, out, buf, len, SSMessage);
	if(n > 0){
		h[0] = n, h[1] = n >> 8, h[2] = n >> 16;
		if(srvwriten(cfd, h, 3) == 0)
			srvwriten(cfd, out, n);
	}
	free(out);
}

static int
clpump(void *v)
{
	int n, m, tag;

	USED(v);
	alarm(3000);
	n = getframe(cfd, cframe, MaxFrame);
	alarm(0);
	if(n < 0)
		return -1;
	m = ss_pull(&cns.rx, cplain, cframe + 3, n - 3, &tag);
	if(m < 0)
		return -1;
	if(m == 0)
		return 0;
	return pm_recv(&cpm, cplain, m);
}

static void
server(char *dir, HCFeed *f)
{
	char ndir[64], err[160];
	int lfd, fd;

	lfd = listen(dir, ndir);	/* blocks until the client dials */
	if(lfd < 0)
		exits("listen");
	fd = accept(lfd, ndir);
	close(lfd);
	if(fd < 0)
		exits("accept");
	if(hx_serve(fd, f, err, sizeof err) < 0)
		fprint(2, "serve: %s\n", err);
	close(fd);
	exits(nil);
}

void
main(void)
{
	HCFeed *f;
	HXCore core;
	u8 seed[32], buf[1024];
	u8 *blk;
	uvlong got;
	uvlong want[3] = {5, 4000, 32768};
	int i, ctl, pid, n, ol, tries;
	char dir[64], addr[64];
	char root[64];

	fmtinstall('H', encodefmt);
	randombytes(seed, 32);
	snprint(root, sizeof root, "/tmp/hxserve-%d", getpid());
	if(hc_create_seed(&f, root, seed) < 0){
		fprint(2, "create: %r\n");
		exits("create");
	}
	for(i = 0; i < nelem(want); i++){
		blk = mallocz(want[i], 1);
		memset(blk, 'a' + i, want[i]);
		if(hc_append(f, blk, want[i], &got) < 0){
			fprint(2, "append %d: %r\n", i);
			exits("append");
		}
		free(blk);
	}
	hc_close(f);
	if(hc_open(&f, root) < 0){
		fprint(2, "open: %r\n");
		exits("open");
	}
	print("feed length %llud roots %d\n", f->length, f->nroots);
	for(i = 0; i < f->nroots; i++)
		print("root %d index %llud size %llud\n", i,
			f->roots[i].index, f->roots[i].size);

	cframe = mallocz(MaxFrame, 1);
	cplain = mallocz(MaxFrame, 1);
	if(cframe == nil || cplain == nil)
		exits("mem");

	snprint(addr, sizeof addr, "tcp!127.0.0.1!%d", 9000 + (int)(getpid()%1000));
	ctl = announce(addr, dir);
	if(ctl < 0){
		fprint(2, "announce: %r\n");
		exits("announce");
	}
	switch(pid = rfork(RFPROC|RFNOTEG)){
	case -1:
		exits("rfork");
	case 0:
		server(dir, f);
	}
	sleep(100);

	/* client half */
	cfd = dial(addr, nil, nil, nil);
	if(cfd < 0){
		fprint(2, "dial: %r\n");
		exits("dial");
	}
	randombytes(seed, 32);
	ns_init(&cns, 1, seed, nil);
	if(ns_write_handshake(&cns, buf, &ol) < 0 || srvwriten(cfd, buf, ol) < 0)
		exits("hs1");
	fprint(2, "client h1 wrote %d\n", ol);
	if((n = getframe(cfd, buf, sizeof buf)) < 0){
		fprint(2, "hs2 frame: %r\n");
		exits("hs2");
	}
	if(ns_read_handshake(&cns, buf, n) < 0){
		fprint(2, "hs2 noise: %r (n=%d)\n", n);
		exits("hs2");
	}
	if(ns_write_handshake(&cns, buf, &ol) < 0 || srvwriten(cfd, buf, ol) < 0)
		exits("hs3");
	if(ns_write_id(&cns, buf, &ol) < 0 || srvwriten(cfd, buf, ol) < 0)
		exits("id1");
	if((n = getframe(cfd, buf, sizeof buf)) < 0 || ns_read_id(&cns, buf, n) < 0)
		exits("id2");

	memset(&core, 0, sizeof core);
	hx_setup(&core, &cpm, f->key, 1, cns.hash);
	gcore = &core;
	pm_init(&cpm, clwrite, nil, clopen, clmsg, nil);
	hx_open(&core);
	core.pump = clpump;
	core.pumpctx = nil;
	hx_verify_compat(&core);	/* check the served upgrade and proofs */

	for(tries = 0; core.remoteLength == 0 && !core.failed && tries < 500; tries++){
		if(clpump(nil) < 0)
			break;
		sleep(10);
	}
	print("remote length %llud\n", core.remoteLength);

	for(i = 0; i < nelem(want); i++){
		hx_request(&core, i);
		for(tries = 0; !core.replied && !core.failed && tries < 500; tries++){
			if(clpump(nil) < 0)
				break;
			sleep(10);
		}
		if(!core.replied){
			print("block %d: no reply (%s)\n", i,
				core.err[0] ? core.err : "no error");
			continue;
		}
		if((uvlong)core.blockLen != want[i])
			print("block %d: len %d want %llud\n", i,
				core.blockLen, want[i]);
		else if(core.block[0] != 'a' + i
		|| core.block[want[i]-1] != 'a' + i)
			print("block %d: content mismatch\n", i);
		else
			print("block %d: ok (%d bytes)\n", i, core.blockLen);
	}
	close(cfd);
	postnote(PNPROC, pid, "die");
	exits(nil);
}
