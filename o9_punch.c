/* vendored from hyper9 punch.c: UDP holepunch framing. */
#include <u.h>
#include <libc.h>
#include <ip.h>
#include "o9_punch.h"
#include "o9_hxenv.h"

/*
 * 9front UDP headers mode: the 52-byte Udphdr is prefixed to every
 * datagram and the announced local port overrides the one in the
 * header.  That gives us one socket that can talk to the relay and
 * every holepunch candidate from a single NAT mapping.
 */

static void
v4put(u8 *p, DHTAddr *a)
{
	memset(p, 0, IPv4off);
	p[10] = 0xff;
	p[11] = 0xff;
	memmove(p + IPv4off, a->ip, 4);
}

static void
v4get(u8 *p, DHTAddr *a)
{
	memmove(a->ip, p + IPv4off, 4);
}

static void
mkheader(u8 *h, DHTAddr *to, DHTAddr *local)
{
	memset(h, 0, Udphdrsize);
	v4put(h, to);
	v4put(h + IPaddrlen, local);
	/* ifcaddr left zero; the stack picks the interface */
	h[3*IPaddrlen] = to->port >> 8;
	h[3*IPaddrlen + 1] = to->port;
	h[3*IPaddrlen + 2] = local->port >> 8;
	h[3*IPaddrlen + 3] = local->port;
}

/*
 * atnotify, not the old notify(): the o9 runtime is a libthread program
 * and mixing the two note mechanisms corrupts the note stack.
 */
static int
alarmnote(void *v, char *msg)
{
	USED(v);
	if(msg != nil && strcmp(msg, "alarm") == 0)
		return 1;	/* handled: read returns Eintr */
	return 0;
}

static int
parselocal(char *s, DHTAddr *a)
{
	char *p, buf[64];

	snprint(buf, sizeof buf, "%s", s);
	p = strrchr(buf, '!');
	if(p == nil)
		return -1;
	*p++ = 0;
	if(v4parseip(a->ip, buf) == nil)
		return -1;
	a->port = atoi(p);
	return 0;
}

Punch*
punch_open(char *addr, char *err, int errlen)
{
	Punch *p;
	char path[128], buf[64];
	int n, fd;

	p = mallocz(sizeof *p, 1);
	if(p == nil){
		snprint(err, errlen, "punch: %r");
		return nil;
	}
	p->ctl = -1;
	p->data = -1;
	p->ctl = announce(addr, p->dir);
	if(p->ctl < 0){
		snprint(err, errlen, "announce %s: %r", addr);
		free(p);
		return nil;
	}
	if(write(p->ctl, "headers", 7) != 7){
		snprint(err, errlen, "headers: %r");
		close(p->ctl);
		free(p);
		return nil;
	}
	snprint(path, sizeof path, "%s/data", p->dir);
	p->data = open(path, ORDWR);
	if(p->data < 0){
		snprint(err, errlen, "open %s: %r", path);
		close(p->ctl);
		free(p);
		return nil;
	}
	snprint(path, sizeof path, "%s/local", p->dir);
	fd = open(path, OREAD);
	if(fd < 0){
		snprint(err, errlen, "open %s: %r", path);
		punch_free(p);
		return nil;
	}
	n = read(fd, buf, sizeof buf - 1);
	close(fd);
	if(n <= 0){
		snprint(err, errlen, "read local: %r");
		punch_free(p);
		return nil;
	}
	buf[n] = 0;
	if(parselocal(buf, &p->local) < 0){
		snprint(err, errlen, "bad local %s", buf);
		punch_free(p);
		return nil;
	}
	/* The data fd keeps the announced conversation alive; ctl is no
	 * longer needed once headers mode is set. */
	close(p->ctl);
	p->ctl = -1;
	p->haspeer = 0;
	hx_notify_once(alarmnote);
	return p;
}

void
punch_close(Punch *p)
{
	if(p == nil)
		return;
	if(p->data >= 0)
		close(p->data);
	if(p->ctl >= 0)
		close(p->ctl);
	p->data = -1;
	p->ctl = -1;
}

void
punch_free(Punch *p)
{
	if(p == nil)
		return;
	punch_close(p);
	free(p);
}

int
punch_sameaddr(DHTAddr *a, DHTAddr *b)
{
	return memcmp(a->ip, b->ip, 4) == 0 && a->port == b->port;
}

int
punch_send(Punch *p, DHTAddr *to, void *buf, int len)
{
	u8 out[2048];
	int n;

	n = Udphdrsize + len;
	if(n > (int)sizeof out)
		return -1;
	mkheader(out, to, &p->local);
	memmove(out + Udphdrsize, buf, len);
	if(write(p->data, out, n) != n)
		return -1;
	return len;
}

int
punch_recv(Punch *p, DHTAddr *from, void *buf, int cap, int ms)
{
	u8 in[4096];
	int n;

	/*
	 * Re-point the alarm handler at the calling proc each time: inside
	 * the threaded runtime the handler is registered per proc, and a
	 * drive may be read from a different thread than the one that
	 * opened it.
	 */
	if(ms >= 0){
		hx_notify_once(alarmnote);
		alarm(ms);
	}
	n = read(p->data, in, sizeof in);
	if(ms >= 0)
		alarm(0);
	if(n < Udphdrsize)
		return -1;
	v4get(in, from);
	from->port = in[3*IPaddrlen] << 8 | in[3*IPaddrlen + 1];
	n -= Udphdrsize;
	if(n > cap)
		n = cap;
	memmove(buf, in + Udphdrsize, n);
	return n;
}

static int
usend(void *v, u8 *buf, int len)
{
	Punch *p;

	p = v;
	if(!p->haspeer)
		return -1;
	return punch_send(p, &p->peer, buf, len);
}

static int
urecv(void *v, u8 *buf, int cap)
{
	Punch *p;
	DHTAddr from;
	u8 tmp[4096];
	int n;

	p = v;
	for(;;){
		if(p->udx != nil && ((Udx*)p->udx)->closed)
			return -1;
		n = punch_recv(p, &from, tmp, sizeof tmp, -1);
		if(n < 0)
			return -1;
		/*
		 * Holepunch probes are one byte 0x00; UDX starts with
		 * 0xff 0x01.  Ignore probes and adopt the source of a
		 * real UDX packet as the punched peer.
		 */
		if(n < 20 || tmp[0] != 0xff || tmp[1] != 1)
			continue;
		if(!p->haspeer || !punch_sameaddr(&from, &p->peer)){
			p->peer = from;
			p->haspeer = 1;
		}
		if(n > cap)
			n = cap;
		memmove(buf, tmp, n);
		return n;
	}
}

void
punch_attach_udx(Punch *p, Udx *u, uint localid, uint remoteid)
{
	p->udx = u;
	udx_attach_io(u, usend, urecv, p, localid, remoteid);
}
