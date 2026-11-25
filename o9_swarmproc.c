#include <u.h>
#include <libc.h>
#include "o9_hswarm.h"
#include "o9.h"

/*
 * The swarm connect path in its own process.
 *
 * hyperfs works standalone: the DHT, holepunch and UDX layers use alarm(2)
 * timeouts and their own reader threads, which do not survive being driven
 * from inside the o9 runtime's threaded process.  So hxswarm forks: the
 * child connects and then serves tiny read/list requests over a pipe; the
 * parent keeps the pipe as the handle.  No external service, no 9P mount.
 *
 * Framing: one byte opcode, then a 4-byte big-endian length argument, then
 * the path bytes.  Replies are a 4-byte length followed by the data; a
 * length of 0xffffffff means failure.
 */

enum {
	OpRead = 'r',
	OpList = 'l',
	OpQuit = 'q',
	MaxPath = 4096,
	MaxReply = 1 << 20,
};

static int
sp_writen(int fd, void *buf, int n)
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
sp_readn(int fd, void *buf, int n)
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
	return sp_writen(fd, b, 4);
}

static int
get32(int fd, ulong *v)
{
	uchar b[4];

	if(sp_readn(fd, b, 4) < 0)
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

static void
collect(void *v, char *name, int len)
{
	NameBuf *b;
	char *np;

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

/* Child: connect, then serve requests until the parent closes the pipe. */
static void
serve(int fd, uchar *key)
{
	uchar op;
	ulong len;
	char err[256], *path;
	void *conn;
	NameBuf nb;
	uchar *data;
	int n, ok;

	conn = swarm_connect(key, err, sizeof err);
	ok = conn != nil;
	len = strlen(err);
	if(put32(fd, ok ? 0 : len) < 0)
		exits(nil);
	if(!ok){
		sp_writen(fd, err, len);
		exits(nil);
	}
	for(;;){
		if(sp_readn(fd, &op, 1) < 0)
			break;
		if(op == OpQuit)
			break;
		if(get32(fd, &len) < 0 || len > MaxPath)
			break;
		path = malloc(len + 1);
		if(path == nil)
			break;
		if(sp_readn(fd, path, len) < 0){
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
				sp_writen(fd, data, n);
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
				sp_writen(fd, nb.p, nb.n);
				free(nb.p);
			}
		} else {
			put32(fd, 0xffffffffUL);
		}
		free(path);
	}
	swarm_close(conn);
	exits(nil);
}

/* Parent: fork the server and return the pipe, or -1 with err set. */
int
spawn_swarm(uchar *key, char *err, int errlen)
{
	int p[2];
	ulong st;
	char buf[256];

	if(pipe(p) < 0){
		snprint(err, errlen, "swarm: %r");
		return -1;
	}
	switch(rfork(RFPROC|RFFDG|RFNOWAIT)){
	default:
		close(p[1]);
		if(get32(p[0], &st) < 0){
			snprint(err, errlen, "swarm: no answer from helper");
			close(p[0]);
			return -1;
		}
		if(st != 0){
			if(st >= sizeof buf)
				st = sizeof buf - 1;
			if(sp_readn(p[0], buf, st) < 0)
				st = 0;
			buf[st] = 0;
			snprint(err, errlen, "%s", buf);
			close(p[0]);
			return -1;
		}
		return p[0];
	case -1:
		close(p[0]);
		close(p[1]);
		snprint(err, errlen, "swarm: rfork: %r");
		return -1;
	case 0:
		close(p[0]);
		serve(p[1], key);
		exits(nil);
	}
	return -1;
}

int
swarm_pipe_read(int fd, char *path, uchar **data, int *len)
{
	ulong n, plen;
	uchar *buf;

	*data = nil;
	*len = 0;
	plen = strlen(path);
	if(sp_writen(fd, "r", 1) < 0 || put32(fd, plen) < 0 || sp_writen(fd, path, plen) < 0)
		return -1;
	if(get32(fd, &n) < 0)
		return -1;
	if(n == 0xffffffffUL)
		return -1;
	buf = malloc(n + 1);
	if(buf == nil)
		return -1;
	if(n > 0 && sp_readn(fd, buf, n) < 0){
		free(buf);
		return -1;
	}
	*data = buf;
	*len = n;
	return 0;
}

int
swarm_pipe_list(int fd, char *path, char **out, int *outlen)
{
	ulong n, plen;
	char *buf;

	*out = nil;
	*outlen = 0;
	plen = strlen(path);
	if(sp_writen(fd, "l", 1) < 0 || put32(fd, plen) < 0 || sp_writen(fd, path, plen) < 0)
		return -1;
	if(get32(fd, &n) < 0)
		return -1;
	if(n == 0xffffffffUL)
		return -1;
	buf = malloc(n + 1);
	if(buf == nil)
		return -1;
	if(n > 0 && sp_readn(fd, buf, n) < 0){
		free(buf);
		return -1;
	}
	buf[n] = 0;
	*out = buf;
	*outlen = n;
	return 0;
}

void
swarm_pipe_close(int fd)
{
	ulong plen;

	USED(plen);
	if(fd < 0)
		return;
	sp_writen(fd, "q", 1);
	close(fd);
}
