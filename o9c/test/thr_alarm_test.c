/* Does alarm(2) interrupt a blocking read inside a proccreate proc?
 *
 * The wire stack arms an alarm around a socket read to get a timeout, and
 * libthread installs its own note handler, so a plain atnotify is not
 * allowed; the proc must register with threadnotify.  This checks that the
 * note reaches the proc, that the handler runs, and that the read returns
 * with an error instead of hanging.
 */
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
	char b[8];
	int fd, n;
	uvlong t0;

	fd = *(int*)v;
	if(!threadnotify(alarmnote, 1))
		fprint(2, "worker: threadnotify failed\n");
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
	int p[2];
	uvlong t0;

	USED(argc);
	USED(argv);
	if(pipe(p) < 0)
		sysfatal("pipe: %r");
	if(proccreate(worker, &p[0], 16384) < 0)
		sysfatal("proccreate: %r");
	t0 = nsec();
	while(!done && (nsec() - t0) < 3000000000ULL)
		sleep(20);
	fprint(2, "main: %s\n", done ? "alarm worked" : "alarm did not fire");
	threadexits(done ? nil : "hang");
}
