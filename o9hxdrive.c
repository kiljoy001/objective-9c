#include <u.h>
#include <libc.h>
#include "tweetnacl_p9.h"
#include "o9_hdrive.h"
#include "o9_hswarm.h"

/*
 * o9hxdrive — the swarm helper.
 *
 * A standalone program, deliberately not a libthread one: the DHT,
 * holepunch and UDX layers arm alarm(2) and use atnotify, which is fine in
 * a plain process (this is the same environment hyperfs runs in) and not
 * fine inside the threaded runtime.  hxswarm starts it with the drive key
 * and keeps a pipe to it.
 *
 * One helper serves every drive a program opens.  Requests start with an
 * opcode byte; 'o' opens a drive (a 4-byte length and the key hex) and
 * gets back a drive slot, everything else starts with the opcode and the
 * slot byte, then a 4-byte big-endian path length and the path.  Replies
 * are a 4-byte length and the data, with 0xffffffff for failure.  Opening
 * replies with the slot, or 0xffffffff and an error length and text.
 */

enum {
	OpOpen = 'o',
	OpRead = 'r',
	OpList = 'l',
	OpStat = 's',
	OpRange = 'g',
	OpClose = 'c',
	OpQuit = 'q',
	MaxPath = 4096,
	MaxReply = 1 << 20,
	MaxDrives = 8,
};

/*
 * A stray alarm -- alarms are per process, so the connect code's timeouts
 * can land on this proc -- makes read/write return Eintr.  Retry instead
 * of treating that as a closed pipe.
 */
static int
interrupted(void)
{
	char e[ERRMAX];

	rerrstr(e, sizeof e);
	return strstr(e, "interrupt") != nil;
}

static int
hxwriten(int fd, void *buf, int n)
{
	int got, m;

	got = 0;
	while(got < n){
		m = write(fd, (char*)buf + got, n - got);
		if(m < 0 && interrupted())
			continue;
		if(m <= 0)
			return -1;
		got += m;
	}
	return 0;
}

static int
hxreadn(int fd, void *buf, int n)
{
	int got, m;

	got = 0;
	while(got < n){
		m = read(fd, (char*)buf + got, n - got);
		if(m < 0 && interrupted())
			continue;
		if(m <= 0)
			return -1;
		got += m;
	}
	return 0;
}

static int
put32(int fd, ulong v)
{
	uchar b[4];

	b[0] = v >> 24;
	b[1] = v >> 16;
	b[2] = v >> 8;
	b[3] = v;
	return hxwriten(fd, b, 4);
}

static int
get64(int fd, uvlong *v)
{
	uchar b[8];
	int i;

	if(hxreadn(fd, b, 8) < 0)
		return -1;
	*v = 0;
	for(i = 0; i < 8; i++)
		*v = (*v << 8) | b[i];
	return 0;
}

static int
get32(int fd, ulong *v)
{
	uchar b[4];

	if(hxreadn(fd, b, 4) < 0)
		return -1;
	*v = (ulong)b[0] << 24 | (ulong)b[1] << 16 | (ulong)b[2] << 8 | b[3];
	return 0;
}

typedef struct NameBuf NameBuf;
struct NameBuf {
	char *p;
	int n;
	int cap;
};

/* hdv_list's third argument is isdir, not a length. */
static void
collect(void *v, char *name, int isdir)
{
	NameBuf *b;
	char *np;
	int len;

	USED(isdir);
	len = strlen(name);
	b = v;
	if(b->n + len + 2 > b->cap){
		b->cap = (b->n + len + 2) * 2;
		np = realloc(b->p, b->cap);
		if(np == nil)
			return;
		b->p = np;
	}
	memmove(b->p + b->n, name, len);
	b->n += len;
	b->p[b->n++] = '\n';
}

static int
hex2bin(char *s, u8 *b, int n)
{
	int i, hi, lo;

	if(s == nil)
		return -1;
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

static void *conns[MaxDrives];
static int debugon;

static void
setdebug(void)
{
	char *d;

	d = getenv("o9hxdebug");
	if(d == nil)
		d = getenv("O9HXDEBUG");
	debugon = d != nil && *d != 0 && strcmp(d, "0") != 0;
}

/*
 * Idle ticking: while the program is not asking for anything the peer may
 * still be pinging, and those pings need acknowledgements.  The serve loop
 * waits on the request pipe with a one second alarm and drains every
 * drive's queued packets when it expires.
 */
static int
servenote(void *v, char *msg)
{
	USED(v);
	if(msg != nil && strcmp(msg, "alarm") == 0)
		return 1;
	return 0;
}

static int
readop(int fd, uchar *op)
{
	int n;

	alarm(1000);
	n = read(fd, op, 1);
	alarm(0);
	return n;
}

static void
tickdrives(void)
{
	int i;

	for(i = 0; i < MaxDrives; i++)
		if(conns[i] != nil)
			swarm_tick(conns[i]);
}

/* Read a 4-byte length and that many bytes; nil on failure. */
static char*
getstr(int fd, ulong *lenp)
{
	ulong len;
	char *p;

	if(get32(fd, &len) < 0 || len > MaxPath)
		return nil;
	p = malloc(len + 1);
	if(p == nil)
		return nil;
	if(len > 0 && hxreadn(fd, p, len) < 0){
		free(p);
		return nil;
	}
	p[len] = 0;
	if(lenp != nil)
		*lenp = len;
	return p;
}

/*
 * A connect walks the DHT and punches, which can take minutes.  Blocking
 * here would stop the idle ticks, and the drives already open would be
 * dropped for want of acknowledgements.  swarm_connect calls back into
 * yielddrives between its waits, still on this proc, so ticking cannot
 * race a read.
 */
static void
yielddrives(void *v)
{
	USED(v);
	tickdrives();
}

static void
openfail(int fd, char *msg)
{
	int n;

	n = strlen(msg);
	put32(fd, 0xffffffffUL);
	put32(fd, n);
	hxwriten(fd, msg, n);
}

static int
openslot(int fd, char *caphex)
{
	uchar key[32], enc[32];
	char err[256];
	void *conn;
	int i, hasenc, n;

	n = caphex != nil ? strlen(caphex) : 0;
	hasenc = n == 128;
	if((n != 64 && n != 128) || hex2bin(caphex, key, 32) < 0
	|| (hasenc && hex2bin(caphex + 64, enc, 32) < 0)){
		openfail(fd, "bad drive capability");
		return -1;
	}
	swarm_setyield(yielddrives, nil);
	conn = swarm_connect_enc(key, hasenc ? enc : nil, err, sizeof err);
	swarm_setyield(nil, nil);
	if(conn == nil){
		openfail(fd, err[0] != 0 ? err : "no reachable peer");
		return -1;
	}
	for(i = 0; i < MaxDrives; i++){
		if(conns[i] == nil){
			conns[i] = conn;
			put32(fd, i);
			return i;
		}
	}
	swarm_close(conn);
	openfail(fd, "helper is full: too many drives");
	return -1;
}

static void
serve(int rfd, int wfd)
{
	uchar op, slot;
	ulong want, use;
	uvlong off;
	char *path;
	NameBuf nb;
	void *conn;
	uchar *data;
	int n, i, got;

	for(;;){
		n = readop(rfd, &op);
		if(n < 0){
			if(interrupted()){
				tickdrives();
				continue;
			}
			if(debugon)
				fprint(2, "o9hxdrive: request read: %r\n");
			break;
		}
		if(n == 0){
			if(debugon)
				fprint(2, "o9hxdrive: request pipe eof\n");
			break;
		}
		if(op == OpQuit)
			break;
		if(op == OpOpen){
			path = getstr(rfd, nil);
			if(path == nil)
				break;
			openslot(wfd, path);
			free(path);
			continue;
		}
		if(hxreadn(rfd, &slot, 1) < 0)
			break;
		if(op == OpClose){
			if(slot < MaxDrives && (conn = conns[slot]) != nil){
				conns[slot] = nil;
				swarm_close(conn);
			}
			put32(wfd, 0);
			continue;
		}
		/*
		 * Read the whole request before acting on it: a stale slot or an
		 * unknown opcode must not leave bytes in the pipe for the next
		 * request to misread.
		 */
		path = getstr(rfd, nil);
		if(path == nil)
			break;
		off = 0;
		want = 0;
		if(op == OpRange && (get64(rfd, &off) < 0 || get32(rfd, &want) < 0)){
			free(path);
			break;
		}
		if(slot >= MaxDrives || (conn = conns[slot]) == nil){
			put32(wfd, 0xffffffffUL);
			free(path);
			continue;
		}
		if(debugon)
			fprint(2, "o9hxdrive: op %c slot %d %s\n", op, slot, path);
		if(op == OpRead){
			data = nil;
			n = 0;
			if(swarm_read(conn, path, &data, &n) < 0 || data == nil){
				put32(wfd, 0xffffffffUL);
				if(debugon){
					char st[128];

					swarm_stats(conn, st, sizeof st);
					fprint(2, "o9hxdrive: read failed: %s [%s]\n",
						swarm_err(conn), st);
				}
			} else if(n > MaxReply){
				/* Refuse to truncate silently; range reads exist. */
				free(data);
				put32(wfd, 0xffffffffUL);
				if(debugon)
					fprint(2, "o9hxdrive: %s is %d bytes, over the %d reply cap\n",
						path, n, MaxReply);
			} else {
				put32(wfd, n);
				hxwriten(wfd, data, n);
				free(data);
			}
		} else if(op == OpList){
			nb.p = malloc(256);
			nb.n = 0;
			nb.cap = 256;
			if(nb.p == nil || swarm_list(conn, path, collect, &nb) < 0){
				free(nb.p);
				put32(wfd, 0xffffffffUL);
			} else {
				put32(wfd, nb.n);
				hxwriten(wfd, nb.p, nb.n);
				free(nb.p);
			}
		} else if(op == OpStat){
			HXStat st;
			char sbuf[128];
			int sl;

			if(swarm_stat(conn, path, &st) < 0){
				put32(wfd, 0xffffffffUL);
			} else {
				sl = snprint(sbuf, sizeof sbuf, "%llud %d %llud",
					st.size, st.isdir, st.mtime);
				put32(wfd, sl);
				hxwriten(wfd, sbuf, sl);
			}
		} else if(op == OpRange){
			uchar *buf;

			use = want > MaxReply ? MaxReply : want;
			if((buf = malloc(use + 1)) == nil){
				put32(wfd, 0xffffffffUL);
			} else if(swarm_range(conn, path, off, (int)use, buf, &got) < 0){
				free(buf);
				put32(wfd, 0xffffffffUL);
			} else {
				put32(wfd, got);
				hxwriten(wfd, buf, got);
				free(buf);
			}
		} else {
			put32(wfd, 0xffffffffUL);
		}
		free(path);
	}
	if(debugon)
		fprint(2, "o9hxdrive: closing drives\n");
	for(i = 0; i < MaxDrives; i++)
		if(conns[i] != nil)
			swarm_close(conns[i]);
	if(debugon)
		fprint(2, "o9hxdrive: done\n");
}

void
main(int argc, char **argv)
{
	uchar key[32];
	void *conn;
	char err[256];
	ulong n;

	/* Diagnostics go to stderr; keep them out of the way unless asked.
	 * rc convention is lower case, but accept the upper-case spelling too. */
	setdebug();
	if(debugon){
		/* Its own file: the program's stderr also carries the seed
		 * and the runtime, and interleaved logs hide which side
		 * dropped a packet. */
		int fd = open("/tmp/o9hx-drive.log", OWRITE);
		if(fd < 0)
			fd = create("/tmp/o9hx-drive.log", OWRITE, 0666);
		if(fd >= 0){
			dup(fd, 2);
			close(fd);
		}
	} else {
		int fd = open("/dev/null", OWRITE);
		if(fd >= 0){
			dup(fd, 2);
			close(fd);
		}
	}
	USED(key);
	USED(conn);
	USED(err);
	USED(n);
	atnotify(servenote, 1);
	if(argc > 2)
		exits("usage: o9hxdrive [drivekey-hex]");
	if(argc == 1 && put32(1, 0) < 0)
		exits("write");
	if(argc == 2){
		/* For hand testing: connect now, then answer on slot 0. */
		{
			int hn = strlen(argv[1]);
			uchar enc[32];

			if((hn != 64 && hn != 128)
			|| hex2bin(argv[1], key, 32) < 0
			|| (hn == 128 && hex2bin(argv[1] + 64, enc, 32) < 0))
				exits("bad drive capability");
			conn = swarm_connect_enc(key, hn == 128 ? enc : nil,
				err, sizeof err);
		}
		if(conn == nil){
			n = strlen(err);
			if(put32(1, n) == 0)
				hxwriten(1, err, n);
			exits("connect");
		}
		conns[0] = conn;
		if(put32(1, 0) < 0){
			swarm_close(conn);
			exits("write");
		}
	}
	serve(0, 1);
	/*
	 * exits() ends this proc only; the UDX readers are procs too, and
	 * leaving one behind keeps the whole process (and its pipe) alive.
	 */
	postnote(PNGROUP, getpid(), "die");
	exits(nil);
}
