#include <u.h>
#include <libc.h>
#include "tweetnacl_p9.h"
#include "o9_hcwire.h"
#include "o9_hypercore.h"
#include "o9_hxseednet.h"

/*
 * o9hxseed — serve a local hypercore feed on a TCP address.
 *
 * A plain program, not libthread: plan 9's announce/listen/accept and the
 * per-connection fork are process work, and the wire code wants to arm
 * alarms.  The helper reports the bound address and its pid on the pipe,
 * then serves until it is killed or its parent is gone.
 */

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

static int
put32(int fd, ulong v)
{
	u8 b[4];

	b[0] = v >> 24;
	b[1] = v >> 16;
	b[2] = v >> 8;
	b[3] = v;
	return srvwriten(fd, b, 4);
}

static int
parentalive(char *pid)
{
	char path[64];

	snprint(path, sizeof path, "/proc/%s/status", pid);
	return access(path, AEXIST) == 0;
}

static int
localaddr(char *dir, char *out, int outlen)
{
	char path[128], buf[128];
	int fd, n;

	snprint(path, sizeof path, "%s/local", dir);
	fd = open(path, OREAD);
	if(fd < 0)
		return -1;
	n = read(fd, buf, sizeof buf - 1);
	close(fd);
	if(n <= 0)
		return -1;
	buf[n] = 0;
	while(n > 0 && (buf[n-1] == '\n' || buf[n-1] == 0))
		buf[--n] = 0;
	snprint(out, outlen, "tcp!%s", buf);
	return 0;
}

static int
snote(void *v, char *msg)
{
	USED(v);
	if(msg != nil && strcmp(msg, "alarm") == 0)
		return 1;
	return 0;
}

static void
servecon(int fd, HCFeed *meta, HCFeed *blob)
{
	char err[160];

	if(blob != nil){
		if(hx_serve_drive(fd, meta, blob, err, sizeof err) < 0)
			fprint(2, "seed: %s\n", err);
	}else if(hx_serve(fd, meta, err, sizeof err) < 0)
		fprint(2, "seed: %s\n", err);
	close(fd);
	exits(nil);
}

void
main(int argc, char **argv)
{
	HCFeed *f, *blob;
	char dir[64], ndir[64], addr[128], err[160];
	int ctl, lfd, fd, pid;

	if(getenv("o9hxdebug") != nil){
		int lfd2 = open("/tmp/o9hx-seed.log", OWRITE);
		if(lfd2 < 0)
			lfd2 = create("/tmp/o9hx-seed.log", OWRITE, 0666);
		if(lfd2 >= 0){
			dup(lfd2, 2);
			close(lfd2);
		}
	}
	if(argc < 3)
		exits("usage: o9hxseed feeddir addr parentpid [blobdir] | o9hxseed dht feeddir parentpid [blobdir]");
	if(strcmp(argv[1], "dht") == 0){
		HCFeed *f2[2];
		int nf;

		if(hc_open(&f2[0], argv[2]) < 0)
			exits("feed");
		nf = 1;
		if(argc > 4 && hc_open(&f2[1], argv[4]) == 0)
			nf = 2;
		seednet_serve(f2, nf, argv[3], err, sizeof err);
		exits(nil);
	}
	blob = nil;
	if(hc_open(&f, argv[1]) < 0){
		fprint(2, "o9hxseed: open %s: %r\n", argv[1]);
		int n = strlen("cannot open the feed");
		put32(1, 0xffffffffUL);
		put32(1, n);
		srvwriten(1, (u8*)"cannot open the feed", n);
		exits("feed");
	}
	if(argc == 5 && hc_open(&blob, argv[4]) < 0){
		fprint(2, "o9hxseed: open blob %s: %r\n", argv[4]);
		blob = nil;
	}
	ctl = announce(argv[2], dir);
	if(ctl < 0){
		fprint(2, "o9hxseed: announce %s: %r\n", argv[2]);
		int n = snprint(err, sizeof err, "announce %s: %r", argv[2]);
		put32(1, 0xffffffffUL);
		put32(1, n);
		srvwriten(1, (u8*)err, n);
		exits("announce");
	}
	if(localaddr(dir, addr, sizeof addr) < 0){
		fprint(2, "o9hxseed: local: %r\n");
		int n = snprint(err, sizeof err, "no local address: %r");
		put32(1, 0xffffffffUL);
		put32(1, n);
		srvwriten(1, (u8*)err, n);
		exits("local");
	}
	put32(1, 0);
	put32(1, strlen(addr));
	srvwriten(1, (u8*)addr, strlen(addr));
	put32(1, getpid());

	atnotify(snote, 1);
	for(;;){
		alarm(2000);
		lfd = listen(dir, ndir);
		alarm(0);
		if(!parentalive(argv[3]))
			exits("parent");
		if(lfd < 0)
			continue;
		fd = accept(lfd, ndir);
		close(lfd);
		if(fd < 0)
			continue;
		switch(pid = rfork(RFPROC|RFFDG)){
		case -1:
			close(fd);
			break;
		case 0:
			servecon(fd, f, blob);
		default:
			close(fd);	/* our copy; the child has its own */
			break;
		}
	}
	USED(ctl);
}
