#include <u.h>
#include <libc.h>
#include <thread.h>
#include "o9_seedproc.h"

/*
 * Parent side of the feed server helper.
 *
 * o9hxseed announces, listens and forks a proc per connection; none of
 * that belongs in the runtime.  It reports the bound address and its pid
 * on a pipe.  The helper watches our pid, so a program that dies takes it
 * along; seed_stop() kills it early when the seed is closed.
 */

enum { MaxPath = 4096 };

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
	char e[ERRMAX];

	got = 0;
	while(got < n){
		m = read(fd, (char*)buf + got, n - got);
		if(m < 0){
			rerrstr(e, sizeof e);
			if(strstr(e, "interrupt") != nil)
				continue;
			return -1;
		}
		if(m == 0)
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
	char	feeddir[512];
	char	blobdir[512];
	char	addr[128];
	int	dht;
	char	parent[32];
	int	fd;
};

static char*
helperpath(void)
{
	static char home[128], arch[160];
	char *p;

	p = getenv("o9hxseed");
	if(p != nil && *p != 0)
		return p;
	if(access("/bin/o9hxseed", AEXEC) == 0)
		return "/bin/o9hxseed";
	p = getenv("home");
	if(p != nil && *p != 0){
		snprint(home, sizeof home, "%s/bin/o9hxseed", p);
		if(access(home, AEXEC) == 0)
			return home;
		snprint(arch, sizeof arch, "%s/bin/%s/o9hxseed", p,
			getenv("objtype") ? getenv("objtype") : "amd64");
		if(access(arch, AEXEC) == 0)
			return arch;
	}
	return "/bin/o9hxseed";
}

/* Runs in the new process; exec replaces libthread and the shared image. */
static void
execjob(void *v)
{
	SpawnJ *j;
	char *h;
	char msg[128];
	int n, fd;

	j = v;
	dup(j->fd, 1);
	close(j->fd);
	fd = open("/dev/null", OREAD);
	if(fd >= 0){
		dup(fd, 0);
		close(fd);
	}
	h = helperpath();
	if(j->dht){
		if(j->blobdir[0] != 0)
			execl(h, "o9hxseed", "dht", j->feeddir, j->parent,
				j->blobdir, nil);
		else
			execl(h, "o9hxseed", "dht", j->feeddir, j->parent, nil);
	} else if(j->blobdir[0] != 0)
		execl(h, "o9hxseed", j->feeddir, j->addr, j->parent, j->blobdir, nil);
	else
		execl(h, "o9hxseed", j->feeddir, j->addr, j->parent, nil);
	n = snprint(msg, sizeof msg, "seed: cannot exec %s: %r", h);
	put32(1, n);
	hxwriten(1, msg, n);
	exits("exec");
}

int
seed_spawn(char *feeddir, char *blobdir, char *addr, char *outaddr, int outlen, int *pid)
{
	int p[2], fd;
	ulong st, n, hpid;
	char buf[256];
	SpawnJ *j;

	if(feeddir == nil || addr == nil || outaddr == nil)
		return -1;
	if(pipe(p) < 0){
		fprint(2, "seed: pipe: %r\n");
		return -1;
	}
	j = mallocz(sizeof *j, 1);
	if(j == nil){
		close(p[0]);
		close(p[1]);
		return -1;
	}
	snprint(j->feeddir, sizeof j->feeddir, "%s", feeddir);
	if(blobdir != nil)
		snprint(j->blobdir, sizeof j->blobdir, "%s", blobdir);
	snprint(j->addr, sizeof j->addr, "%s", addr);
	snprint(j->parent, sizeof j->parent, "%d", getpid());
	j->fd = p[1];
	if(procrfork(execjob, j, 32*1024, RFFDG|RFNOTEG) < 0){
		fprint(2, "seed: procrfork: %r\n");
		close(p[0]);
		close(p[1]);
		return -1;
	}
	close(p[1]);
	/* j is shared with the child, which execs at once: leak it. */
	fd = p[0];
	if(get32(fd, &st) < 0){
		fprint(2, "seed: no answer from o9hxseed\n");
		close(fd);
		return -1;
	}
	if(st == 0xffffffffUL){
		if(get32(fd, &n) < 0 || n >= sizeof buf){
			close(fd);
			return -1;
		}
		if(n > 0 && hxreadn(fd, buf, n) < 0){
			close(fd);
			return -1;
		}
		buf[n] = 0;
		werrstr("%s", buf);
		close(fd);
		return -1;
	}
	if(get32(fd, &n) < 0 || n >= sizeof buf){
		close(fd);
		return -1;
	}
	if(n > 0 && hxreadn(fd, buf, n) < 0){
		close(fd);
		return -1;
	}
	buf[n] = 0;
	if(get32(fd, &hpid) < 0){
		close(fd);
		return -1;
	}
	snprint(outaddr, outlen, "%s", buf);
	if(pid != nil)
		*pid = (int)hpid;
	return fd;
}

void
seed_stop(int fd, int pid)
{
	char path[64], msg[32];
	int n, f;

	if(pid > 0){
		snprint(path, sizeof path, "/proc/%d/note", pid);
		f = open(path, OWRITE);
		if(f >= 0){
			n = snprint(msg, sizeof msg, "kill");
			write(f, msg, n);
			close(f);
		}
	}
	if(fd >= 0)
		close(fd);
}

int
seed_spawn_dht(char *feeddir, char *blobdir, char *outaddr, int outlen, int *pid)
{
	int p[2], fd;
	ulong st, n, hpid;
	char buf[256];
	SpawnJ *j;

	if(feeddir == nil || outaddr == nil)
		return -1;
	if(pipe(p) < 0)
		return -1;
	j = mallocz(sizeof *j, 1);
	if(j == nil){
		close(p[0]);
		close(p[1]);
		return -1;
	}
	j->dht = 1;
	snprint(j->feeddir, sizeof j->feeddir, "%s", feeddir);
	if(blobdir != nil)
		snprint(j->blobdir, sizeof j->blobdir, "%s", blobdir);
	snprint(j->parent, sizeof j->parent, "%d", getpid());
	j->fd = p[1];
	if(procrfork(execjob, j, 32*1024, RFFDG|RFNOTEG) < 0){
		close(p[0]);
		close(p[1]);
		return -1;
	}
	close(p[1]);
	fd = p[0];
	if(get32(fd, &st) < 0){
		close(fd);
		return -1;
	}
	if(st == 0xffffffffUL){
		if(get32(fd, &n) < 0 || n >= sizeof buf){
			close(fd);
			return -1;
		}
		if(n > 0 && hxreadn(fd, buf, n) < 0){
			close(fd);
			return -1;
		}
		buf[n] = 0;
		werrstr("%s", buf);
		close(fd);
		return -1;
	}
	if(get32(fd, &n) < 0 || n >= sizeof buf){
		close(fd);
		return -1;
	}
	if(n > 0 && hxreadn(fd, buf, n) < 0){
		close(fd);
		return -1;
	}
	buf[n] = 0;
	if(get32(fd, &hpid) < 0){
		close(fd);
		return -1;
	}
	snprint(outaddr, outlen, "%s", buf);
	if(pid != nil)
		*pid = (int)hpid;
	return fd;
}
