#include <u.h>
#include <libc.h>
#include <thread.h>
#include "o9_swarmproc.h"

/*
 * Parent side of the swarm helper.
 *
 * The DHT/holepunch/UDX layers arm alarm(2) and use atnotify, which works
 * in a plain process (hyperfs proves it) and not inside the threaded
 * runtime.  So the runtime starts one o9hxdrive and keeps the pipe: the
 * helper opens drives on request and serves read/list/stat/range for any
 * of them.
 *
 * The child is created with procrfork(), as thread(2) requires for new
 * processes; it execs immediately, so no libthread state is carried into
 * the helper.
 *
 * Framing: 'o' opens a drive (a 4-byte length and the key hex, answered
 * with the slot or 0xffffffff and an error), 'c' closes one, and every
 * other request is the opcode, a slot byte, a 4-byte big-endian path
 * length, then the path.  Replies are a 4-byte length and the data,
 * 0xffffffff meaning failure.
 *
 * Two pipes, not one: with a single #| channel the helper holds a
 * reference to the parent's end, so a parent exit never looks like EOF and
 * every helper would outlive its program.  With a request pipe and a reply
 * pipe, the helper's read returns 0 when the parent is gone.
 */

enum {
	MaxPath = 4096,
};

static QLock helplock;
static QLock pipelock;
static int helperfd = -1;	/* replies */
static int helperwfd = -1;	/* requests */
static int helpergen;
static int dbg = -1;

static int
debug(void)
{
	if(dbg < 0){
		char *d;

		d = getenv("o9hxdebug");
		if(d == nil)
			d = getenv("O9HXDEBUG");
		dbg = d != nil && *d != 0 && strcmp(d, "0") != 0;
	}
	return dbg;
}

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
get32(int fd, ulong *v)
{
	uchar b[4];

	if(hxreadn(fd, b, 4) < 0)
		return -1;
	*v = (ulong)b[0] << 24 | (ulong)b[1] << 16 | (ulong)b[2] << 8 | b[3];
	return 0;
}

/* The request side of the helper pipe, valid only for the live helper. */
static int
reqw(int fd)
{
	if(fd < 0 || fd != helperfd || helperwfd < 0)
		return -1;
	return helperwfd;
}

/* opcode and drive slot, which starts every request but 'o'. */
static int
putreq(int fd, char op, int slot)
{
	uchar b[2];

	b[0] = op;
	b[1] = slot;
	return hxwriten(fd, b, 2);
}

typedef struct SpawnJ SpawnJ;
struct SpawnJ {
	int	creq;	/* child: request read end */
	int	crep;	/* child: reply write end */
	int	preq;	/* parent: request write end */
	int	prep;	/* parent: reply read end */
};

static char*
helperpath(void)
{
	static char home[128], arch[160];
	char *p;

	p = getenv("o9hxdrive");
	if(p != nil && *p != 0)
		return p;
	if(access("/bin/o9hxdrive", AEXEC) == 0)
		return "/bin/o9hxdrive";
	p = getenv("home");
	if(p != nil && *p != 0){
		snprint(home, sizeof home, "%s/bin/o9hxdrive", p);
		if(access(home, AEXEC) == 0)
			return home;
		snprint(arch, sizeof arch, "%s/bin/%s/o9hxdrive", p, getenv("objtype") ? getenv("objtype") : "amd64");
		if(access(arch, AEXEC) == 0)
			return arch;
	}
	return "/bin/o9hxdrive";
}

/* Runs in the new process; exec replaces libthread and the shared image. */
static void
execjob(void *v)
{
	SpawnJ *j;
	char *h;
	char msg[128];
	int n;

	j = v;
	dup(j->creq, 0);
	dup(j->crep, 1);
	close(j->creq);
	close(j->crep);
	close(j->preq);
	close(j->prep);
	h = helperpath();
	execl(h, "o9hxdrive", nil);
	n = snprint(msg, sizeof msg, "swarm: cannot exec %s: %r", h);
	put32(1, n);
	hxwriten(1, msg, n);
	exits("exec");
}

/* Caller holds helplock. */
static int
starthelper(int *wfd, char *err, int errlen)
{
	int req[2], rep[2], fd;
	ulong st;
	char buf[256];
	SpawnJ *j;

	if(pipe(req) < 0 || pipe(rep) < 0){
		snprint(err, errlen, "swarm: %r");
		return -1;
	}
	j = mallocz(sizeof *j, 1);
	if(j == nil){
		close(req[0]);
		close(req[1]);
		close(rep[0]);
		close(rep[1]);
		snprint(err, errlen, "swarm: %r");
		return -1;
	}
	j->creq = req[0];
	j->crep = rep[1];
	j->preq = req[1];
	j->prep = rep[0];
	if(procrfork(execjob, j, 32*1024, RFFDG|RFNOTEG) < 0){
		close(req[0]);
		close(req[1]);
		close(rep[0]);
		close(rep[1]);
		snprint(err, errlen, "swarm: procrfork: %r");
		return -1;
	}
	close(req[0]);
	close(rep[1]);
	/* j is shared with the child (RFMEM); it execs at once, so leak it
	 * rather than risk freeing memory still in use. */
	fd = rep[0];
	if(get32(fd, &st) < 0){
		snprint(err, errlen, "swarm: no answer from o9hxdrive");
		close(fd);
		close(req[1]);
		return -1;
	}
	if(st != 0){
		if(st >= sizeof buf)
			st = sizeof buf - 1;
		if(hxreadn(fd, buf, st) < 0)
			st = 0;
		buf[st] = 0;
		snprint(err, errlen, "%s", buf);
		close(fd);
		close(req[1]);
		return -1;
	}
	*wfd = req[1];
	helpergen++;
	return fd;
}

int
swarm_helper(void)
{
	int fd;

	qlock(&helplock);
	if(helperfd < 0){
		helperwfd = -1;
		helperfd = starthelper(&helperwfd, nil, 0);
	}
	fd = helperfd;
	qunlock(&helplock);
	return fd;
}

int
swarm_helper_fd(void)
{
	int fd;

	qlock(&helplock);
	fd = helperfd;
	qunlock(&helplock);
	return fd;
}

/*
 * A helper restart invalidates every drive slot it handed out: a new helper
 * numbers slots from zero again.  The epoch lets the caller tell a live
 * handle from one that belongs to a helper that is gone.
 */
int
swarm_epoch(void)
{
	int g;

	qlock(&helplock);
	g = helpergen;
	qunlock(&helplock);
	return g;
}

void
swarm_helper_hangup(void)
{
	qlock(&helplock);
	if(helperfd >= 0){
		close(helperfd);
		close(helperwfd);
		helperfd = -1;
		helperwfd = -1;
		helpergen++;
	}
	qunlock(&helplock);
}

int
swarm_pipe_open(int fd, char *keyhex, char *err, int errlen)
{
	ulong n, plen;
	ulong st;
	char buf[256];
	int w;

	if(fd < 0){
		snprint(err, errlen, "swarm: no helper");
		return -1;
	}
	plen = strlen(keyhex);
	qlock(&pipelock);
	w = reqw(fd);
	if(w < 0){
		qunlock(&pipelock);
		snprint(err, errlen, "swarm: no helper");
		return -1;
	}
	if(hxwriten(w, "o", 1) < 0 || put32(w, plen) < 0 ||
	   hxwriten(w, keyhex, plen) < 0 || get32(fd, &st) < 0){
		qunlock(&pipelock);
		swarm_helper_hangup();
		snprint(err, errlen, "swarm: lost the helper");
		return -1;
	}
	if(st == 0xffffffffUL){
		if(get32(fd, &n) < 0 || n >= sizeof buf){
			qunlock(&pipelock);
			swarm_helper_hangup();
			snprint(err, errlen, "swarm: helper error");
			return -1;
		}
		if(n > 0 && hxreadn(fd, buf, n) < 0){
			qunlock(&pipelock);
			swarm_helper_hangup();
			snprint(err, errlen, "swarm: lost the helper");
			return -1;
		}
		qunlock(&pipelock);
		buf[n] = 0;
		snprint(err, errlen, "%s", buf);
		return -1;
	}
	qunlock(&pipelock);
	return (int)st;
}

int
swarm_pipe_read(int fd, int slot, char *path, uchar **data, int *len)
{
	ulong n, plen;
	uchar *buf;
	int w;

	*data = nil;
	*len = 0;
	if(fd < 0)
		return -1;
	plen = strlen(path);
	qlock(&pipelock);
	w = reqw(fd);
	if(w < 0){
		qunlock(&pipelock);
		return -1;
	}
	if(putreq(w, 'r', slot) < 0 || put32(w, plen) < 0 ||
	   hxwriten(w, path, plen) < 0 || get32(fd, &n) < 0 ||
	   n == 0xffffffffUL){
		qunlock(&pipelock);
		return -1;
	}
	buf = malloc(n + 1);
	if(buf == nil){
		qunlock(&pipelock);
		return -1;
	}
	if(n > 0 && hxreadn(fd, buf, n) < 0){
		free(buf);
		qunlock(&pipelock);
		swarm_helper_hangup();
		return -1;
	}
	qunlock(&pipelock);
	if(debug())
		fprint(2, "swarm: read slot=%d %s -> %lud bytes\n", slot, path, n);
	*data = buf;
	*len = n;
	return 0;
}

int
swarm_pipe_list(int fd, int slot, char *path, char **out, int *outlen)
{
	ulong n, plen;
	char *buf;
	int w;

	*out = nil;
	*outlen = 0;
	if(fd < 0)
		return -1;
	plen = strlen(path);
	qlock(&pipelock);
	w = reqw(fd);
	if(w < 0){
		qunlock(&pipelock);
		return -1;
	}
	if(putreq(w, 'l', slot) < 0 || put32(w, plen) < 0 ||
	   hxwriten(w, path, plen) < 0 || get32(fd, &n) < 0 ||
	   n == 0xffffffffUL){
		qunlock(&pipelock);
		return -1;
	}
	buf = malloc(n + 1);
	if(buf == nil){
		qunlock(&pipelock);
		return -1;
	}
	if(n > 0 && hxreadn(fd, buf, n) < 0){
		free(buf);
		qunlock(&pipelock);
		swarm_helper_hangup();
		return -1;
	}
	qunlock(&pipelock);
	buf[n] = 0;
	if(debug())
		fprint(2, "swarm: list slot=%d %s -> %lud bytes\n", slot, path, n);
	*out = buf;
	*outlen = n;
	return 0;
}

int
swarm_pipe_stat(int fd, int slot, char *path, char *out, int outlen)
{
	ulong n, plen;
	char buf[256];
	int w;

	if(fd < 0)
		return -1;
	plen = strlen(path);
	qlock(&pipelock);
	w = reqw(fd);
	if(w < 0){
		qunlock(&pipelock);
		return -1;
	}
	if(putreq(w, 's', slot) < 0 || put32(w, plen) < 0 ||
	   hxwriten(w, path, plen) < 0 || get32(fd, &n) < 0 ||
	   n == 0xffffffffUL){
		qunlock(&pipelock);
		return -1;
	}
	if(n >= sizeof buf)
		n = sizeof buf - 1;
	if(n > 0 && hxreadn(fd, buf, n) < 0){
		qunlock(&pipelock);
		swarm_helper_hangup();
		return -1;
	}
	qunlock(&pipelock);
	buf[n] = 0;
	if(debug())
		fprint(2, "swarm: stat slot=%d %s -> %s\n", slot, path, buf);
	snprint(out, outlen, "%s", buf);
	return 0;
}

int
swarm_pipe_range(int fd, int slot, char *path, uvlong off, int len, uchar **data, int *got)
{
	ulong n, plen;
	uchar *buf, ob[8];
	int i, w;

	if(fd < 0)
		return -1;
	plen = strlen(path);
	for(i = 0; i < 8; i++)
		ob[i] = off >> (8*(7-i));
	qlock(&pipelock);
	w = reqw(fd);
	if(w < 0){
		qunlock(&pipelock);
		return -1;
	}
	if(putreq(w, 'g', slot) < 0 || put32(w, plen) < 0 ||
	   hxwriten(w, path, plen) < 0 || hxwriten(w, ob, 8) < 0 ||
	   put32(w, (ulong)len) < 0 || get32(fd, &n) < 0 ||
	   n == 0xffffffffUL){
		qunlock(&pipelock);
		return -1;
	}
	buf = malloc(n + 1);
	if(buf == nil){
		qunlock(&pipelock);
		return -1;
	}
	if(n > 0 && hxreadn(fd, buf, n) < 0){
		free(buf);
		qunlock(&pipelock);
		swarm_helper_hangup();
		return -1;
	}
	qunlock(&pipelock);
	*data = buf;
	*got = n;
	return 0;
}

void
swarm_pipe_close(int fd, int slot)
{
	ulong st;
	int w;

	if(fd < 0 || slot < 0)
		return;
	qlock(&pipelock);
	w = reqw(fd);
	if(w < 0){
		qunlock(&pipelock);
		return;
	}
	if(putreq(w, 'c', slot) < 0 || get32(fd, &st) < 0)
		swarm_helper_hangup();
	qunlock(&pipelock);
}
