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
 * The pipe carries: one byte opcode, a 4-byte big-endian length, then the
 * path.  Replies are a 4-byte length and the data, with 0xffffffff for
 * failure.  The first reply is the connect status (0 ok, otherwise error
 * length).
 */

enum {
	OpRead = 'r',
	OpList = 'l',
	OpStat = 's',
	OpRange = 'g',
	OpQuit = 'q',
	MaxPath = 4096,
	MaxReply = 1 << 20,
};

void
randombytes(u8 *p, u64 n)
{
	int fd;
	long got, m;

	if(p == nil)
		return;
	fd = open("/dev/random", OREAD);
	if(fd < 0)
		fd = open("#c/random", OREAD);
	if(fd < 0){
		memset(p, 0x5a, n);
		return;
	}
	for(got = 0; got < n; got += m){
		m = read(fd, p + got, n - got);
		if(m <= 0)
			break;
	}
	close(fd);
}

static int
hxwriten(int fd, void *buf, int n)
{
	int got, m;

	got = 0;
	while(got < n){
		m = write(fd, (char*)buf + got, n - got);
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

static void
serve(int fd, void *conn)
{
	uchar op;
	ulong len;
	char *path, err[256];
	NameBuf nb;
	uchar *data;
	int n;

	for(;;){
		if(hxreadn(fd, &op, 1) < 0)
			break;
		if(op == OpQuit)
			break;
		if(get32(fd, &len) < 0 || len > MaxPath)
			break;
		path = malloc(len + 1);
		if(path == nil)
			break;
		if(hxreadn(fd, path, len) < 0){
			free(path);
			break;
		}
		path[len] = 0;
		if(op == OpRead){
			data = nil;
			n = 0;
			if(swarm_read(conn, path, &data, &n) < 0 || data == nil){
				put32(fd, 0xffffffffUL);
			} else {
				if(n > MaxReply)
					n = MaxReply;
				put32(fd, n);
				hxwriten(fd, data, n);
				free(data);
			}
		} else if(op == OpList){
			nb.p = malloc(256);
			nb.n = 0;
			nb.cap = 256;
			if(nb.p == nil || swarm_list(conn, path, collect, &nb) < 0){
				free(nb.p);
				put32(fd, 0xffffffffUL);
			} else {
				put32(fd, nb.n);
				hxwriten(fd, nb.p, nb.n);
				free(nb.p);
			}
		} else if(op == OpStat){
			HXStat st;
			char sbuf[128];
			int sl;

			if(swarm_stat(conn, path, &st) < 0){
				put32(fd, 0xffffffffUL);
			} else {
				sl = snprint(sbuf, sizeof sbuf, "%llud %d %llud",
					st.size, st.isdir, st.mtime);
				put32(fd, sl);
				hxwriten(fd, sbuf, sl);
			}
		} else if(op == OpRange){
			uvlong off;
			ulong want;
			uchar *buf;
			int got;

			if(get64(fd, &off) < 0 || get32(fd, &want) < 0){
				put32(fd, 0xffffffffUL);
			} else if(want > MaxReply){
				put32(fd, 0xffffffffUL);
			} else if((buf = malloc(want + 1)) == nil){
				put32(fd, 0xffffffffUL);
			} else if(swarm_range(conn, path, off, want, buf, &got) < 0){
				free(buf);
				put32(fd, 0xffffffffUL);
			} else {
				put32(fd, got);
				hxwriten(fd, buf, got);
				free(buf);
			}
		} else {
			put32(fd, 0xffffffffUL);
		}
		free(path);
	}
	USED(err);
}

void
main(int argc, char **argv)
{
	uchar key[32];
	void *conn;
	char err[256];
	ulong n;

	/* Diagnostics go to stderr; keep them out of the way unless asked. */
	if(getenv("o9hxdebug") == nil){
		int fd = open("/dev/null", OWRITE);
		if(fd >= 0){
			dup(fd, 2);
			close(fd);
		}
	}
	if(argc != 2)
		exits("usage: o9hxdrive drivekey-hex");
	if(hex2bin(argv[1], key, 32) < 0)
		exits("bad drive key");

	conn = swarm_connect(key, err, sizeof err);
	if(conn == nil){
		n = strlen(err);
		if(put32(0, n) == 0)
			hxwriten(0, err, n);
		exits("connect");
	}
	if(put32(0, 0) < 0){
		swarm_close(conn);
		exits("write");
	}
	serve(0, conn);
	swarm_close(conn);
	exits(nil);
}
