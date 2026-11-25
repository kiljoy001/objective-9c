#include <u.h>
#include <libc.h>
#include <thread.h>
#include "o9_swarmproc.h"

/*
 * Parent side of the swarm helper.
 *
 * The DHT/holepunch/UDX layers arm alarm(2) and use atnotify, which works
 * in a plain process (hyperfs proves it) and not inside the threaded
 * runtime.  So hxswarm starts o9hxdrive with the drive key and keeps the
 * pipe: the helper connects, then answers read/list requests on it.
 *
 * The child is created with procrfork(), as thread(2) requires for new
 * processes; it execs immediately, so no libthread state is carried into
 * the helper.
 *
 * Framing: one byte opcode, a 4-byte big-endian length, then the path.
 * Replies are a 4-byte length and the data, 0xffffffff meaning failure.
 */

enum {
	MaxPath = 4096,
};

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
get32(int fd, ulong *v)
{
	uchar b[4];

	if(hxreadn(fd, b, 4) < 0)
		return -1;
	*v = (ulong)b[0] << 24 | (ulong)b[1] << 16 | (ulong)b[2] << 8 | b[3];
	return 0;
}

typedef struct SpawnJ SpawnJ;
struct SpawnJ {
	char	keyhex[65];
	int	fd;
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
	dup(j->fd, 0);
	dup(j->fd, 1);
	close(j->fd);
	h = helperpath();
	execl(h, "o9hxdrive", j->keyhex, nil);
	n = snprint(msg, sizeof msg, "swarm: cannot exec %s: %r", h);
	put32(1, n);
	hxwriten(1, msg, n);
	exits("exec");
}

int
spawn_swarm(uchar *key, char *err, int errlen)
{
	int p[2], i;
	ulong st;
	char buf[256];
	SpawnJ *j;

	if(pipe(p) < 0){
		snprint(err, errlen, "swarm: %r");
		return -1;
	}
	j = mallocz(sizeof *j, 1);
	if(j == nil){
		close(p[0]);
		close(p[1]);
		snprint(err, errlen, "swarm: %r");
		return -1;
	}
	j->fd = p[1];
	for(i = 0; i < 32; i++)
		snprint(j->keyhex + 2*i, 3, "%02x", key[i]);
	if(procrfork(execjob, j, 32*1024, RFFDG|RFNOTEG) < 0){
		close(p[0]);
		close(p[1]);
		snprint(err, errlen, "swarm: procrfork: %r");
		return -1;
	}
	close(p[1]);
	/* j is shared with the child (RFMEM); it execs at once, so leak it
	 * rather than risk freeing memory still in use. */
	if(get32(p[0], &st) < 0){
		snprint(err, errlen, "swarm: no answer from o9hxdrive");
		close(p[0]);
		return -1;
	}
	if(st != 0){
		if(st >= sizeof buf)
			st = sizeof buf - 1;
		if(hxreadn(p[0], buf, st) < 0)
			st = 0;
		buf[st] = 0;
		snprint(err, errlen, "%s", buf);
		close(p[0]);
		return -1;
	}
	return p[0];
}

int
swarm_pipe_read(int fd, char *path, uchar **data, int *len)
{
	ulong n, plen;
	uchar *buf;

	*data = nil;
	*len = 0;
	plen = strlen(path);
	if(hxwriten(fd, "r", 1) < 0 || put32(fd, plen) < 0 || hxwriten(fd, path, plen) < 0)
		return -1;
	if(get32(fd, &n) < 0)
		return -1;
	if(n == 0xffffffffUL)
		return -1;
	buf = malloc(n + 1);
	if(buf == nil)
		return -1;
	if(n > 0 && hxreadn(fd, buf, n) < 0){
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
	if(hxwriten(fd, "l", 1) < 0 || put32(fd, plen) < 0 || hxwriten(fd, path, plen) < 0)
		return -1;
	if(get32(fd, &n) < 0)
		return -1;
	if(n == 0xffffffffUL)
		return -1;
	buf = malloc(n + 1);
	if(buf == nil)
		return -1;
	if(n > 0 && hxreadn(fd, buf, n) < 0){
		free(buf);
		return -1;
	}
	buf[n] = 0;
	*out = buf;
	*outlen = n;
	return 0;
}

int
swarm_pipe_stat(int fd, char *path, char *out, int outlen)
{
	ulong n, plen;
	char buf[256];

	plen = strlen(path);
	if(hxwriten(fd, "s", 1) < 0 || put32(fd, plen) < 0 ||
	   hxwriten(fd, path, plen) < 0)
		return -1;
	if(get32(fd, &n) < 0 || n == 0xffffffffUL)
		return -1;
	if(n >= sizeof buf)
		n = sizeof buf - 1;
	if(n > 0 && hxreadn(fd, buf, n) < 0)
		return -1;
	buf[n] = 0;
	snprint(out, outlen, "%s", buf);
	return 0;
}

int
swarm_pipe_range(int fd, char *path, uvlong off, int len, uchar **data, int *got)
{
	ulong n, plen;
	uchar *buf, ob[8];
	int i;

	plen = strlen(path);
	for(i = 0; i < 8; i++)
		ob[i] = off >> (8*(7-i));
	if(hxwriten(fd, "g", 1) < 0 || put32(fd, plen) < 0 ||
	   hxwriten(fd, path, plen) < 0 || hxwriten(fd, ob, 8) < 0 ||
	   put32(fd, (ulong)len) < 0)
		return -1;
	if(get32(fd, &n) < 0 || n == 0xffffffffUL)
		return -1;
	buf = malloc(n + 1);
	if(buf == nil)
		return -1;
	if(n > 0 && hxreadn(fd, buf, n) < 0){
		free(buf);
		return -1;
	}
	*data = buf;
	*got = n;
	return 0;
}

void
swarm_pipe_close(int fd)
{
	if(fd < 0)
		return;
	hxwriten(fd, "q", 1);
	close(fd);
}
