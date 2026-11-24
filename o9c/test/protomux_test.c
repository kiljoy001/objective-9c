#include <u.h>
#include <libc.h>
#include "o9_protomux.h"

typedef struct Side Side;
struct Side {
	PM	pm;
	Side	*peer;
	char	name;
	int	opens;
	int	msgs;
	int	closed;
	u8	peerhs;
	char	last[64];
};

static void
xwrite(void *ctx, u8 *buf, int len)
{
	Side *s;

	s = ctx;
	if(pm_recv(&s->peer->pm, buf, len) < 0)
		sysfatal("recv");
}

static void
xopen(void *ctx, PMChan *c, u8 *hs, int hslen)
{
	Side *s;

	s = ctx;
	s->opens++;
	if(hslen != 1)
		sysfatal("bad handshake");
	s->peerhs = hs[0];
	if(c->localid == 0){
		u8 mine = s->name;
		if(pm_accept(c, &mine, 1) < 0)
			sysfatal("accept");
	}
}

static void
xmsg(void *ctx, PMChan *c, int type, u8 *buf, int len)
{
	Side *s;

	USED(c);
	s = ctx;
	if(type != 0 || len > (int)sizeof s->last - 1)
		sysfatal("bad message");
	s->msgs++;
	memmove(s->last, buf, len);
	s->last[len] = 0;
}

static void
xclose(void *ctx, PMChan *c)
{
	Side *s;

	USED(c);
	s = ctx;
	s->closed++;
}

static void
putuint(u8 *p, int *o, uvlong n)
{
	if(n <= 0xfc)
		p[(*o)++] = n;
	else if(n <= 0xffff){
		p[(*o)++] = 0xfd;
		p[(*o)++] = n;
		p[(*o)++] = n >> 8;
	}
}

void
main(void)
{
	Side a, b;
	u8 hs;
	PMChan *ca;
	u8 batch[64];
	int o, rid;

	memset(&a, 0, sizeof a);
	memset(&b, 0, sizeof b);
	a.name = 0x11;
	b.name = 0x22;
	a.peer = &b;
	b.peer = &a;
	pm_init(&a.pm, xwrite, &a, xopen, xmsg, xclose);
	pm_init(&b.pm, xwrite, &b, xopen, xmsg, xclose);

	hs = 0x11;
	ca = pm_open(&a.pm, "hyper9/test", nil, 0, &hs, 1, nil);
	if(ca == nil)
		sysfatal("open");

	if(a.opens != 1 || b.opens != 1 || a.peerhs != 0x22 || b.peerhs != 0x11)
		sysfatal("open/pair failed: %d %d %x %x", a.opens, b.opens, a.peerhs, b.peerhs);
	if(ca->remoteid == 0)
		sysfatal("no remote id");

	if(pm_send(ca, 0, (u8*)"one", 3) < 0)
		sysfatal("send");
	if(b.msgs != 1 || strcmp(b.last, "one") != 0)
		sysfatal("recv one");

	if(pm_send(b.pm.remote[ca->remoteid-1], 0, (u8*)"two", 3) < 0)
		sysfatal("send b");
	if(a.msgs != 1 || strcmp(a.last, "two") != 0)
		sysfatal("recv two");

	/* batch frame: 0,0,remoteid, len=4, type=0, "tri" */
	o = 0;
	putuint(batch, &o, 0);
	putuint(batch, &o, 0);
	rid = ca->remoteid;
	putuint(batch, &o, rid);
	putuint(batch, &o, 4);
	putuint(batch, &o, 0);
	memmove(batch + o, "tri", 3);
	o += 3;
	if(pm_recv(&b.pm, batch, o) < 0)
		sysfatal("batch recv");
	if(b.msgs != 2 || strcmp(b.last, "tri") != 0)
		sysfatal("recv batch");

	pm_close(ca);
	if(b.closed != 1)
		sysfatal("close");

	print("PASS\n");
	exits(nil);
}
