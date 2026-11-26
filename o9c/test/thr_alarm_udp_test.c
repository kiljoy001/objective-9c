/* Same question as thr_alarm_test, but on a /net/udp data file: the wire
 * stack's timeouts alarm around a socket read, not a pipe read. */
#include <u.h>
#include <libc.h>
#include <thread.h>

static int done;

static int
alarmnote(void *v, char *msg)
{
	USED(v);
	fprint(2, "worker: note %s\n", msg == nil ? "(nil)" : msg);
	return msg != nil && strcmp(msg, "alarm") == 0;
}

static void
worker(void *v)
{
	char b[64];
	int fd, n;
	uvlong t0;

	fd = *(int*)v;
	threadnotify(alarmnote, 1);
	t0 = nsec();
	alarm(200);
	n = read(fd, b, sizeof b);
	alarm(0);
	fprint(2, "worker: read %d after %lludms: %r\n", n,
		(nsec() - t0) / 1000000);
	done = 1;
	threadexits(nil);
}

void
threadmain(int argc, char **argv)
{
	char dir[64], path[128];
	int ctl, dfd;
	uvlong t0;

	USED(argc);
	USED(argv);
	if((ctl = announce("udp!127.0.0.1!0", dir)) < 0)
		sysfatal("announce: %r");
	snprint(path, sizeof path, "%s/data", dir);
	dfd = open(path, ORDWR);
	if(dfd < 0)
		sysfatal("open %s: %r", path);
	if(proccreate(worker, &dfd, 16384) < 0)
		sysfatal("proccreate: %r");
	t0 = nsec();
	while(!done && (nsec() - t0) < 3000000000ULL)
		sleep(20);
	fprint(2, "main: %s\n", done ? "alarm worked" : "alarm did not fire");
	threadexits(done ? nil : "hang");
}
