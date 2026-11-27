#include <u.h>
#include <libc.h>
#include "tweetnacl_p9.h"
#include "o9_hcwire.h"
#include "o9_hypercore.h"
#include "o9_hxseednet.h"
#include "o9_hxenv.h"
#include "o9_seedlib.h"

/*
 * A drive server the program starts in its own process: Seed.serve opens
 * the feed, announces it over TCP (or the DHT), tells the caller what it
 * bound, then serves until seed_stop.  No o9hxseed, no pipe protocol, no
 * parent-liveness polling -- the proc dies with the program.
 */

struct SeedJob {
	char	meta[512];
	char	blob[512];	/* empty: a raw feed */
	char	want[128];	/* announce address, or "dht" */
	char	addr[128];	/* what was bound */
	char	status[160];	/* empty when ready, else the failure */
	int	ready;
	int	done;		/* seed_stop */
	int	exited;
};

static int
snote(void *v, char *msg)
{
	USED(v);
	return msg != nil && strcmp(msg, "alarm") == 0;
}

static void
seedfail(SeedJob *j, char *what)
{
	snprint(j->status, sizeof j->status, "%s: %r", what);
	j->ready = 1;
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

enum {
	DefaultTcpConns = 64,
	MaxTcpConnsLimit = 256,
};

/* Shared with connprocs; leaked on purpose so a proc that outlives
 * seedtcp can still decrement it safely. */
typedef struct ConnLimit ConnLimit;
struct ConnLimit {
	Lock	lk;
	int	n;
	int	max;
};

typedef struct ConnJob ConnJob;
struct ConnJob {
	int	fd;
	HCFeed	*meta;
	HCFeed	*blob;
	ConnLimit *lim;
};

static void
connproc(void *v)
{
	ConnJob *c;
	char err[160];

	c = v;
	if(c->blob != nil){
		if(hx_serve_drive(c->fd, c->meta, c->blob, err, sizeof err) < 0)
			fprint(2, "seed: %s\n", err);
	}else if(hx_serve(c->fd, c->meta, err, sizeof err) < 0)
		fprint(2, "seed: %s\n", err);
	close(c->fd);
	if(c->lim != nil){
		lock(&c->lim->lk);
		c->lim->n--;
		unlock(&c->lim->lk);
	}
	free(c);
}

static void
seedtcp(SeedJob *j, HCFeed *meta, HCFeed *blob)
{
	char dir[64], ndir[64], *v;
	ConnLimit *lim;
	long k;
	int ctl, lfd, fd, cfd;

	lim = mallocz(sizeof *lim, 1);
	if(lim != nil){
		lim->max = DefaultTcpConns;
		v = getenv("o9hxmaxtcp");
		if(v != nil && v[0] != '\0'){
			k = strtoll(v, nil, 10);
			if(k > 0)
				lim->max = k > MaxTcpConnsLimit
					? MaxTcpConnsLimit : k;
		}
		if(getenv("o9hxdebug") != nil)
			fprint(2, "seed: max tcp connections %d\n", lim->max);
		werrstr("");	/* an absent optional env var is not an error */
	}
	ctl = announce(j->want, dir);
	if(ctl < 0){
		seedfail(j, "announce");
		return;
	}
	if(localaddr(dir, j->addr, sizeof j->addr) < 0){
		snprint(j->status, sizeof j->status, "seed: no local address: %r");
		j->ready = 1;
		close(ctl);
		return;
	}
	j->ready = 1;
	for(;;){
		ConnJob *c;

		alarm(2000);
		lfd = listen(dir, ndir);
		alarm(0);
		if(j->done)
			break;
		if(lfd < 0)
			continue;
		fd = accept(lfd, ndir);
		close(lfd);
		if(fd < 0)
			continue;
		/*
		 * The proc shares this fd table, so give the connection its
		 * own reference before handing it over.
		 */
		cfd = dup(fd, -1);
		close(fd);
		if(cfd < 0)
			continue;
		if(lim != nil){
			lock(&lim->lk);
			if(lim->n >= lim->max){
				unlock(&lim->lk);
				if(getenv("o9hxdebug") != nil)
					fprint(2, "seed: tcp connection limit reached (%d)\n",
						lim->max);
				close(cfd);
				continue;
			}
			lim->n++;
			unlock(&lim->lk);
		}
		c = mallocz(sizeof *c, 1);
		if(c == nil){
			if(lim != nil){
				lock(&lim->lk);
				lim->n--;
				unlock(&lim->lk);
			}
			close(cfd);
			continue;
		}
		c->fd = cfd;
		c->meta = meta;
		c->blob = blob;
		c->lim = lim;
		if(hx_spawn(connproc, c, 32768, nil) < 0){
			if(lim != nil){
				lock(&lim->lk);
				lim->n--;
				unlock(&lim->lk);
			}
			close(cfd);
			free(c);
		}
	}
	close(ctl);
}

static void
seedproc(void *v)
{
	SeedJob *j;
	HCFeed *meta, *blob;

	j = v;
	hx_notify_once(snote);
	if(hc_open(&meta, j->meta) < 0){
		seedfail(j, "seed: cannot open the meta feed");
		j->exited = 1;
		return;
	}
	blob = nil;
	if(j->blob[0] != 0 && hc_open(&blob, j->blob) < 0){
		seedfail(j, "seed: cannot open the blob feed");
		j->exited = 1;
		return;
	}
	if(strcmp(j->want, "dht") == 0){
		HCFeed *feeds[2];
		int nf;

		feeds[0] = meta;
		nf = 1;
		if(blob != nil)
			feeds[nf++] = blob;
		snprint(j->addr, sizeof j->addr, "dht");
		if(seednet_serve(feeds, nf, &j->done, &j->ready, j->status,
		    sizeof j->status) < 0){
			if(j->status[0] == 0)
				snprint(j->status, sizeof j->status,
					"seed: announce failed");
			j->ready = 1;	/* report the failure */
		}
	}else
		seedtcp(j, meta, blob);
	j->exited = 1;
}

SeedJob*
seed_start(char *metadir, char *blobdir, char *addr, char *err, int errlen)
{
	SeedJob *j;
	int i;

	if(metadir == nil || metadir[0] == 0){
		snprint(err, errlen, "seed: no feed");
		return nil;
	}
	j = mallocz(sizeof *j, 1);
	if(j == nil){
		snprint(err, errlen, "seed: %r");
		return nil;
	}
	snprint(j->meta, sizeof j->meta, "%s", metadir);
	if(blobdir != nil)
		snprint(j->blob, sizeof j->blob, "%s", blobdir);
	snprint(j->want, sizeof j->want, "%s",
		addr != nil && addr[0] != 0 ? addr : "dht");
	if(hx_spawn(seedproc, j, 65536, nil) < 0){
		snprint(err, errlen, "seed: %r");
		free(j);
		return nil;
	}
	/*
	 * A DHT announce is a lookup plus a request to the closest nodes; it
	 * can take longer than a local open.  The proc still owns the job, so
	 * a timeout must not free it.
	 */
	for(i = 0; i < 3000 && !j->ready; i++)
		sleep(10);
	if(!j->ready){
		snprint(err, errlen, "seed: no answer from the server proc");
		j->done = 1;
		return nil;
	}
	if(j->status[0] != 0){
		snprint(err, errlen, "%s", j->status);
		j->done = 1;
		free(j);
		return nil;
	}
	return j;
}

void
seed_stop(SeedJob *j)
{
	int i;

	if(j == nil)
		return;
	j->done = 1;
	for(i = 0; i < 600 && !j->exited; i++)
		sleep(10);
	/* A proc that has not noticed yet must not see a freed struct. */
	if(j->exited)
		free(j);
}

char*
seed_addr(SeedJob *j)
{
	return j != nil ? j->addr : nil;
}
