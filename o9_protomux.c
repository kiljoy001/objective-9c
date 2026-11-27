/* vendored from hyper9 protomux.c: channel multiplexing for the
 * hypercore stream protocol. */
#include <u.h>
#include <libc.h>
#include "o9_protomux.h"

static void sendreject(PM*, int);

static int
ulen(u64 n)
{
	if(n <= 0xfc)
		return 1;
	if(n <= 0xffff)
		return 3;
	if(n <= 0xffffffffULL)
		return 5;
	return 9;
}

static int
putuint(u8 *p, u64 n)
{
	int i;

	if(n <= 0xfc){
		p[0] = n;
		return 1;
	}
	if(n <= 0xffff){
		p[0] = 0xfd;
		p[1] = n;
		p[2] = n >> 8;
		return 3;
	}
	if(n <= 0xffffffffULL){
		p[0] = 0xfe;
		for(i = 0; i < 4; i++)
			p[1+i] = n >> (8*i);
		return 5;
	}
	p[0] = 0xff;
	for(i = 0; i < 8; i++)
		p[1+i] = n >> (8*i);
	return 9;
}

static int
getuint(u8 *p, int n, u64 *v)
{
	int i;
	u64 r;

	if(n < 1)
		return -1;
	if(p[0] <= 0xfc){
		*v = p[0];
		return 1;
	}
	if(p[0] == 0xfd){
		if(n < 3)
			return -1;
		*v = p[1] | p[2] << 8;
		return 3;
	}
	if(p[0] == 0xfe){
		if(n < 5)
			return -1;
		r = 0;
		for(i = 0; i < 4; i++)
			r |= (u64)p[1+i] << (8*i);
		*v = r;
		return 5;
	}
	if(n < 9)
		return -1;
	r = 0;
	for(i = 0; i < 8; i++)
		r |= (u64)p[1+i] << (8*i);
	*v = r;
	return 9;
}

static int
putbytes(u8 *p, u8 *b, int len)
{
	int n;

	n = putuint(p, len);
	if(len > 0)
		memmove(p + n, b, len);
	return n + len;
}

static int
getbytes(u8 *p, int n, u8 **b, int *len)
{
	u64 l;
	int m;

	if((m = getuint(p, n, &l)) < 0 || l > (u64)(n - m))
		return -1;
	*b = p + m;
	*len = l;
	return m + l;
}

static PMChan*
newchan(PM *pm)
{
	int i;

	for(i = 0; i < PMMaxChans; i++)
		if(pm->chans[i].pm == nil)
			return &pm->chans[i];
	return nil;
}

static int
allocid(PM *pm, PMChan *c)
{
	int i;

	for(i = 0; i < PMMaxChans; i++){
		if(pm->local[i] == nil){
			pm->local[i] = c;
			c->localid = i + 1;
			return 0;
		}
	}
	return -1;
}

static void
freechan(PMChan *c)
{
	PM *pm;

	pm = c->pm;
	free(c->hs);
	c->hs = nil;
	if(c->localid > 0)
		pm->local[c->localid - 1] = nil;
	if(c->remoteid > 0 && c->remoteid <= PMMaxChans)
		pm->remote[c->remoteid - 1] = nil;
	if(pm->nlocal > 0)
		pm->nlocal--;
	memset(c, 0, sizeof *c);
}

static int
match(PMChan *c, char *proto, u8 *id, int idlen)
{
	return strcmp(c->protocol, proto) == 0
		&& c->idlen == idlen
		&& (idlen == 0 || memcmp(c->id, id, idlen) == 0);
}

static void
sendopen(PMChan *c, u8 *hs, int hslen)
{
	PM *pm;
	u8 *buf;
	int n, o, plen;

	pm = c->pm;
	plen = strlen(c->protocol);
	n = 1 + 1 + ulen(c->localid) + ulen(plen) + plen
		+ ulen(c->idlen) + c->idlen + hslen;
	buf = mallocz(n, 1);
	if(buf == nil)
		sysfatal("protomux: %r");
	o = 0;
	buf[o++] = 0;
	buf[o++] = 1;
	o += putuint(buf + o, c->localid);
	o += putbytes(buf + o, (u8*)c->protocol, plen);
	o += putbytes(buf + o, c->id, c->idlen);
	if(hslen > 0){
		memmove(buf + o, hs, hslen);
		o += hslen;
	}
	pm->write(pm->ctx, buf, o);
	free(buf);
}

void
pm_init(PM *pm, void (*write)(void*,u8*,int), void *ctx,
	PMOpen onopen, PMMsg onmsg, PMClose onclose)
{
	memset(pm, 0, sizeof *pm);
	pm->write = write;
	pm->ctx = ctx;
	pm->onopen = onopen;
	pm->onmsg = onmsg;
	pm->onclose = onclose;
}

PMChan*
pm_open(PM *pm, char *proto, u8 *id, int idlen, u8 *hs, int hslen, void *userdata)
{
	PMChan *c;

	if(idlen > PMIDLen || strlen(proto) >= PMProtocolLen)
		return nil;
	c = newchan(pm);
	if(c == nil)
		return nil;
	c->pm = pm;
	strncpy(c->protocol, proto, PMProtocolLen - 1);
	if(idlen > 0)
		memmove(c->id, id, idlen);
	c->idlen = idlen;
	c->userdata = userdata;
	if(allocid(pm, c) < 0){
		memset(c, 0, sizeof *c);
		return nil;
	}
	pm->nlocal++;
	sendopen(c, hs, hslen);
	return c;
}

int
pm_accept(PMChan *c, u8 *hs, int hslen)
{
	PM *pm;

	pm = c->pm;
	if(c->localid == 0){
		if(allocid(pm, c) < 0)
			return -1;
		pm->nlocal++;
	}
	c->opened = 1;
	sendopen(c, hs, hslen);
	return 0;
}

PMChan*
pm_pending(PM *pm, u8 *id, int idlen)
{
	int i;

	for(i = 0; i < PMMaxChans; i++){
		PMChan *c = pm->remote[i];
		if(c != nil && c->localid == 0 && c->idlen == idlen
		&& (idlen == 0 || memcmp(c->id, id, idlen) == 0))
			return c;
	}
	return nil;
}

void
pm_reject(PMChan *c)
{
	PM *pm;

	pm = c->pm;
	if(c->remoteid > 0)
		sendreject(pm, c->remoteid);
	c->closed = 1;
	if(pm->onclose != nil)
		pm->onclose(pm->ctx, c);
	freechan(c);
}

int
pm_send(PMChan *c, int type, u8 *body, int len)
{
	PM *pm;
	u8 *buf;
	int n, o;

	if(c->closed || c->remoteid == 0)
		return -1;
	pm = c->pm;
	n = ulen(c->remoteid) + ulen(type) + len;
	buf = mallocz(n, 1);
	if(buf == nil)
		sysfatal("protomux: %r");
	o = 0;
	o += putuint(buf + o, c->remoteid);
	o += putuint(buf + o, type);
	if(len > 0){
		memmove(buf + o, body, len);
		o += len;
	}
	pm->write(pm->ctx, buf, o);
	free(buf);
	return 0;
}

void
pm_close(PMChan *c)
{
	PM *pm;
	u8 buf[16];
	int o;

	if(c->closed)
		return;
	pm = c->pm;
	c->closed = 1;
	if(c->localid > 0){
		o = 0;
		buf[o++] = 0;
		buf[o++] = 3;
		o += putuint(buf + o, c->localid);
		pm->write(pm->ctx, buf, o);
	}
	if(pm->onclose != nil)
		pm->onclose(pm->ctx, c);
	freechan(c);
}

static void
sendreject(PM *pm, int remoteid)
{
	u8 buf[16];
	int o;

	o = 0;
	buf[o++] = 0;
	buf[o++] = 2;
	o += putuint(buf + o, remoteid);
	pm->write(pm->ctx, buf, o);
}

static void
recvopen(PM *pm, u8 *p, int n)
{
	PMChan *c;
	u8 *id, *hs;
	u64 lid;
	int m, idlen, hl, i;
	char proto[PMProtocolLen];

	if((m = getuint(p, n, &lid)) < 0)
		return;
	p += m, n -= m;
	if((m = getbytes(p, n, (u8**)&id, &idlen)) < 0 || idlen >= PMProtocolLen)
		return;
	memmove(proto, id, idlen);
	proto[idlen] = 0;
	p += m, n -= m;
	if((m = getbytes(p, n, &id, &idlen)) < 0)
		return;
	if(idlen > PMIDLen)
		return;
	p += m, n -= m;
	hs = p;
	hl = n;

	if(lid == 0 || lid > PMMaxChans)
		return;

	for(i = 0; i < PMMaxChans; i++){
		c = pm->local[i];
		if(c != nil && c->remoteid == 0 && match(c, proto, id, idlen)){
			if(pm->remote[lid-1] != nil)
				return;
			c->remoteid = lid;
			pm->remote[lid-1] = c;
			c->opened = 1;
			if(pm->onopen != nil)
				pm->onopen(pm->ctx, c, hs, hl);
			return;
		}
	}

	/* no local open: create a passive channel and let the app accept */
	c = newchan(pm);
	if(c == nil){
		sendreject(pm, lid);
		return;
	}
	c->pm = pm;
	strncpy(c->protocol, proto, PMProtocolLen - 1);
	if(idlen > 0)
		memmove(c->id, id, idlen);
	c->idlen = idlen;
	c->remoteid = lid;
	if(pm->remote[lid-1] != nil){
		memset(c, 0, sizeof *c);
		return;
	}
	pm->remote[lid-1] = c;
	c->hs = mallocz(hl, 1);
	if(c->hs == nil)
		sysfatal("protomux: %r");
	memmove(c->hs, hs, hl);
	c->hslen = hl;
	if(pm->onopen != nil)
		pm->onopen(pm->ctx, c, hs, hl);
}

static void
dispatch(PM *pm, u64 rid, u64 type, u8 *p, int n)
{
	PMChan *c;

	if(rid == 0 || rid > PMMaxChans)
		return;
	c = pm->remote[rid-1];
	if(c == nil || c->closed)
		return;
	if(pm->onmsg != nil)
		pm->onmsg(pm->ctx, c, type, p, n);
}

static void
recvctl(PM *pm, u64 ctl, u8 *p, int n)
{
	uvlong lid;
	int m;

	if(ctl == 1){
		recvopen(pm, p, n);
		return;
	}
	if(ctl == 2){
		if((m = getuint(p, n, &lid)) < 0)
			return;
		if(lid > 0 && lid <= PMMaxChans && pm->local[lid-1] != nil)
			pm_close(pm->local[lid-1]);
		return;
	}
	if(ctl == 3){
		if((m = getuint(p, n, &lid)) < 0)
			return;
		if(lid > 0 && lid <= PMMaxChans && pm->remote[lid-1] != nil)
			pm_close(pm->remote[lid-1]);
	}
}

static void
recvbatch(PM *pm, u8 *p, int n)
{
	u64 rid, len, type;
	int m;

	if((m = getuint(p, n, &rid)) < 0)
		return;
	p += m, n -= m;
	while(n > 0){
		if((m = getuint(p, n, &len)) < 0)
			return;
		p += m, n -= m;
		if(len == 0){
			if((m = getuint(p, n, &rid)) < 0)
				return;
			p += m, n -= m;
			continue;
		}
		if(len > (u64)n)
			return;
		if((m = getuint(p, len, &type)) >= 0){
			if(rid == 0)
				recvctl(pm, type, p + m, len - m);
			else
				dispatch(pm, rid, type, p + m, len - m);
		}
		p += len, n -= len;
	}
}

int
pm_recv(PM *pm, u8 *buf, int len)
{
	u64 rid, type;
	int m, ctl;

	if(len <= 0)
		return 0;
	if((m = getuint(buf, len, &rid)) < 0)
		return -1;
	buf += m, len -= m;
	if((m = getuint(buf, len, &type)) < 0)
		return -1;
	buf += m, len -= m;

	if(rid != 0){
		dispatch(pm, rid, type, buf, len);
		return 0;
	}

	ctl = type;
	if(ctl == 0){
		recvbatch(pm, buf, len);
		return 0;
	}
	recvctl(pm, ctl, buf, len);
	return 0;
}
