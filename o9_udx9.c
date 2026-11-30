/* vendored from hyper9 udx9.c: the UDX reliable UDP transport. */
#include <u.h>
#include <libc.h>
#include "o9_udx9.h"
#include "o9_hxenv.h"

static uvlong nowms(void);

enum {
	HeartbeatMs = 5000,
	ReadTickMs = 200,	/* how often the reader wakes to notice close */
};

/*
 * Alarms are per process, not per proc, so the DHT and holepunch reads in
 * the main proc can deliver their alarm note to this reader.  Without a
 * handler that read would return Eintr, the reader would exit, and the
 * drive would go silent while the connection still looked open.
 */
static int
readernote(void *v, char *msg)
{
	USED(v);
	if(msg != nil && strcmp(msg, "alarm") == 0)
		return 1;
	return 0;
}

static void
reader(void *v)
{
	Udx *u;
	UdxRaw p;
	uvlong lastprobe;
	int next;

	u = v;
	hx_notify_once(readernote);
	lastprobe = nowms();
	if(getenv("o9hxdebug") != nil)
		fprint(2, "udx reader start lid %ud pid %d\n",
			u->localid, getpid());
	for(;;){
		alarm(ReadTickMs);
		p.len = u->xrecv != nil ? u->xrecv(u->xctx, p.data, sizeof p.data)
			: read(u->fd, p.data, sizeof p.data);
		alarm(0);
		if(u->closed)
			break;
		if(p.len > 0)
			u->nrx++;
		if(p.len > 0 && getenv("o9hxdebug") != nil)
			fprint(2, "udx reader got %d lid %ud (nrx %llud)\n",
				p.len, u->localid, u->nrx);
		/*
		 * A failed read does not mean the socket is gone.  The
		 * heartbeat alarm interrupts it, and a UDP socket also
		 * reports errors from an earlier send (ICMP unreachable
		 * for a peer that has moved on) on the next read.  Dropping
		 * the reader there left a live connection silent while the
		 * peer kept retransmitting into it.
		 */
		if(p.len < 0){
			if(getenv("o9hxdebug") != nil)
				fprint(2, "udx reader retry lid %ud: %r\n",
					u->localid);
			if(nowms() - lastprobe >= HeartbeatMs){
				udx_probe(u);
				lastprobe = nowms();
			}
			sleep(10);
			continue;
		}
		lock(&u->lk);
		next = (u->rawh + 1) % nelem(u->raw);
		if(next != u->rawt){
			u->raw[u->rawh] = p;
			u->rawh = next;
		}
		unlock(&u->lk);
	}
	lock(&u->lk);
	u->rdead = 1;
	unlock(&u->lk);
}

static int
xwrite(Udx *u, u8 *buf, int n)
{
	if(u->xsend != nil)
		return u->xsend(u->xctx, buf, n);
	return write(u->fd, buf, n);
}

static uvlong
nowms(void)
{
	return nsec() / 1000000;
}

/*
 * Node/libudx starts at a 1200-byte IPv4 packet and probes up in 32-byte
 * steps to 1500.  o9hxmtu sets the ceiling (1200..1500), o9hxrwnd the
 * receive window (default 4 MiB, as libudx).
 */
static void
udx_mtuinit(Udx *u)
{
	char *v;
	long ip, rw;

	ip = UdxMtuMax;
	v = getenv("o9hxmtu");
	if(v != nil && v[0] != '\0'){
		ip = strtoll(v, nil, 10);
		if(ip < UdxMtuBase)
			ip = UdxMtuBase;
		if(ip > UdxMtuMax)
			ip = UdxMtuMax;
	}
	rw = 4L * 1024 * 1024;
	v = getenv("o9hxrwnd");
	if(v != nil && v[0] != '\0'){
		rw = strtoll(v, nil, 10);
		if(rw < 65536)
			rw = 65536;
		if(rw > 16L * 1024 * 1024)
			rw = 16L * 1024 * 1024;
	}
	u->mtu = UdxMtuBase;
	u->mtu_max = (int)ip;
	u->mtu_probe = u->mtu;
	u->mtu_probes = 0;
	u->mtu_state = u->mtu_max <= u->mtu ? UdxMtuComplete : UdxMtuBaseState;
	u->mtu_want = 0;
	u->rwnd = (uint)rw;
	u->peerRwnd = (uint)rw;
	werrstr("");	/* absent optional knobs are not errors */
}

static void
put32(u8 *p, uint v)
{
	p[0] = v;
	p[1] = v >> 8;
	p[2] = v >> 16;
	p[3] = v >> 24;
}

static uint
get32(u8 *p)
{
	return p[0] | p[1] << 8 | p[2] << 16 | p[3] << 24;
}

static void
header(u8 *h, int type, uint remoteid, uint rwnd, uint seq, uint ack)
{
	h[0] = 0xff;
	h[1] = 1;
	h[2] = type;
	h[3] = 0;
	put32(h + 4, remoteid);
	put32(h + 8, rwnd);
	put32(h + 12, seq);
	put32(h + 16, ack);
}

static void
deliver(Udx *u, u8 *data, int len)
{
	if(len <= 0)
		return;
	if(u->rlen + len > u->rcap){
		u->rcap = (u->rlen + len) * 2 + 4096;
		u->rbuf = realloc(u->rbuf, u->rcap);
		if(u->rbuf == nil)
			sysfatal("udx9: %r");
	}
	memmove(u->rbuf + u->rlen, data, len);
	u->rlen += len;
}

static void
drainooo(Udx *u)
{
	int i, j;

	for(;;){
		for(i = 0; i < u->nooo; i++)
			if(u->ooo[i].seq == u->ack)
				break;
		if(i == u->nooo)
			return;
		if(u->ooo[i].flags & UdxData)
			deliver(u, u->ooo[i].data, u->ooo[i].len);
		if(u->ooo[i].flags & UdxEnd){
			u->remoteEnded = 1;
			u->remoteEndSeq = u->ack;
		}
		u->ack++;
		free(u->ooo[i].data);
		for(j = i; j < u->nooo - 1; j++)
			u->ooo[j] = u->ooo[j+1];
		u->nooo--;
	}
}

static void
compactout(Udx *u)
{
	int i, j;

	for(i = j = 0; i < u->nout; i++){
		if(u->out[i].acked){
			free(u->out[i].data);
			continue;
		}
		u->out[j++] = u->out[i];
	}
	u->nout = j;
}

static void
sendpkt(Udx *u, UdxPkt *p)
{
	u8 buf[UdxPacketMax + 8];
	int ip, n, pad, probe;

	pad = 0;
	probe = 0;
	if(!p->sent && u->mtu_state == UdxMtuSearch && u->mtu_want
	&& (p->flags & UdxData) && p->len > 0){
		ip = UdxHeader + p->len + UdxIpOverhead;
		pad = u->mtu_probe - ip;
		if(pad >= 0 && pad <= 255)
			probe = 1;
		else
			pad = 0;
	}
	n = UdxHeader + pad + p->len;
	if(n > (int)sizeof buf)
		return;
	header(buf, p->flags, u->remoteid,
		u->rwnd > (uint)u->rlen ? u->rwnd - u->rlen : 0, p->seq, u->ack);
	if(probe)
		buf[3] = pad;
	if(pad > 0)
		memset(buf + UdxHeader, 0, pad);
	if(p->len > 0)
		memmove(buf + UdxHeader + pad, p->data, p->len);
	if(getenv("o9hxdebug") != nil)
		fprint(2, "udx send lid %ud seq %ud len %d pad %d\n",
			u->localid, p->seq, p->len, pad);
	if(xwrite(u, buf, n) != n)
		return;
	p->sent = 1;
	p->sentms = nowms();
	if(probe){
		p->probe = 1;
		p->probe_size = u->mtu_probe;
		u->mtu_probes++;
		u->mtu_want = 0;
	}
}

static void
sendack(Udx *u)
{
	u8 buf[UdxHeader + 8 * 64];
	uint *pairs;
	int i, j, n, np, start, end;
	UdxOoo tmp;

	/* sort the out-of-order set by sequence and coalesce */
	for(i = 1; i < u->nooo; i++){
		tmp = u->ooo[i];
		for(j = i; j > 0 && u->ooo[j-1].seq > tmp.seq; j--)
			u->ooo[j] = u->ooo[j-1];
		u->ooo[j] = tmp;
	}
	pairs = (uint*)(buf + UdxHeader);
	np = 0;
	for(i = 0; i < u->nooo && np < 60; ){
		start = u->ooo[i].seq;
		end = start + 1;
		for(i++; i < u->nooo && u->ooo[i].seq == end; i++)
			end++;
		put32((u8*)&pairs[2*np], start);
		put32((u8*)&pairs[2*np+1], end);
		np++;
	}
	n = UdxHeader + np * 8;
	header(buf, np > 0 ? UdxSack : 0, u->remoteid,
		u->rwnd > (uint)u->rlen ? u->rwnd - u->rlen : 0, u->seq, u->ack);
	xwrite(u, buf, n);
}

/*
 * Keepalive.  libudx sends a heartbeat probe when a stream has been idle
 * (udx_keepalive_timeout); a peer that only ever hears from us when we
 * read a file will otherwise decide the stream is dead.  The reader arms
 * its own alarm -- alarms reach the proc that set them -- and the expiry
 * is the idle tick.
 */
void
udx_probe(Udx *u)
{
	u8 buf[UdxHeader];

	if(u == nil || u->closed || (u->xsend == nil && u->fd < 0))
		return;
	header(buf, UdxHeartbeat, u->remoteid,
		u->rwnd > (uint)u->rlen ? u->rwnd - u->rlen : 0, u->seq, u->ack);
	if(xwrite(u, buf, sizeof buf) == sizeof buf)
		u->nprobe++;
}

static void
ackpkt(Udx *u, UdxPkt *p)
{
	if(p->acked)
		return;
	p->acked = 1;
	if(p->sent && u->inflightBytes >= (uvlong)p->len)
		u->inflightBytes -= p->len;
	if(p->probe && u->mtu_state == UdxMtuSearch){
		u->mtu = p->probe_size;
		u->mtu_probes = 0;
		p->probe = 0;
		if(getenv("o9hxdebug") != nil)
			fprint(2, "udx mtu probe acked -> %d\n", u->mtu);
		if(u->mtu >= u->mtu_max)
			u->mtu_state = UdxMtuComplete;
		else {
			u->mtu_probe = u->mtu + UdxMtuStep;
			if(u->mtu_probe > u->mtu_max)
				u->mtu_probe = u->mtu_max;
			u->mtu_want = 1;
		}
	}
	if(u->mtu_state == UdxMtuBaseState){
		u->mtu_state = UdxMtuSearch;
		u->mtu_want = 1;
	}
}

static void
process(Udx *u, u8 *b, int n)
{
	uint lid, rwnd, seq, ack, s, e;
	int type, doff, i, j, nsack, hlen, off, len;
	u8 *data;

	if(n < UdxHeader || b[0] != 0xff || b[1] != 1)
		return;
	type = b[2];
	doff = b[3];
	lid = get32(b + 4);
	if(lid != u->localid){
		if(getenv("o9hxdebug") != nil)
			fprint(2, "udx drop lid %ud want %ud\n", lid, u->localid);
		return;
	}
	rwnd = get32(b + 8);
	seq = get32(b + 12);
	ack = get32(b + 16);
	u->peerRwnd = rwnd;

	/* mark acknowledged packets */
	hlen = n - UdxHeader;
	if((type & UdxSack) && doff == 0)
		nsack = hlen / 8;
	else
		nsack = 0;
	for(i = 0; i < u->nout; i++)
		if(u->out[i].seq < ack)
			ackpkt(u, &u->out[i]);
	for(i = 0; i < nsack; i++){
		s = get32(b + UdxHeader + 8*i);
		e = get32(b + UdxHeader + 8*i + 4);
		for(j = 0; j < u->nout; j++)
			if(u->out[j].seq >= s && u->out[j].seq < e)
				ackpkt(u, &u->out[j]);
	}
	compactout(u);

	off = UdxHeader + doff;
	if(off > n)
		return;
	data = b + off;
	len = n - off;

	if(type & (UdxData | UdxEnd)){
		if(seq == u->ack){
			if((type & UdxData) && len > 0){
				if(getenv("o9hxdebug") != nil)
					fprint(2, "udx deliver lid %ud seq %ud len %d\n",
						lid, seq, len);
				deliver(u, data, len);
			}
			if(type & UdxEnd){
				u->remoteEnded = 1;
				u->remoteEndSeq = seq;
			}
			u->ack++;
			drainooo(u);
		} else if(seq > u->ack){
			int dup = 0;

			if(getenv("o9hxdebug") != nil)
				fprint(2, "udx ooo lid %ud seq %ud ack %ud\n",
					lid, seq, u->ack);

			for(i = 0; i < u->nooo; i++)
				if(u->ooo[i].seq == seq)
					dup = 1;
			if(!dup && u->nooo < 512){
				if(u->nooo == u->cooo){
					u->cooo = u->cooo * 2 + 16;
					u->ooo = realloc(u->ooo, u->cooo * sizeof(UdxOoo));
					if(u->ooo == nil)
						sysfatal("udx9: %r");
				}
				u->ooo[u->nooo].seq = seq;
				u->ooo[u->nooo].len = len;
				u->ooo[u->nooo].flags = type;
				u->ooo[u->nooo].data = nil;
				if(len > 0){
					u->ooo[u->nooo].data = mallocz(len, 1);
					if(u->ooo[u->nooo].data == nil)
						sysfatal("udx9: %r");
					memmove(u->ooo[u->nooo].data, data, len);
				}
				u->nooo++;
			}
		}
	}
	if(type & UdxDestroy)
		u->closed = 1;
	if(type & (UdxData | UdxEnd | UdxHeartbeat))
		sendack(u);
}

static void
flush(Udx *u)
{
	int i, sent;
	uvlong now;

	if(u->closed)
		return;
	now = nowms();
	sent = 0;
	for(i = 0; i < u->nout; i++){
		UdxPkt *p = &u->out[i];

		if(p->acked)
			continue;
		if(!p->sent){
			if(sent >= UdxMaxFlight)
				break;
			if(u->peerRwnd > 0 && u->inflightBytes + p->len > u->peerRwnd)
				break;
			sendpkt(u, p);
			u->inflightBytes += p->len;
			sent++;
		} else if(now - p->sentms >= p->rto){
			if(p->probe){
				p->probe = 0;
				if(getenv("o9hxdebug") != nil)
					fprint(2, "udx mtu probe lost %d/%d at %d\n",
						u->mtu_probes, UdxMtuProbes, u->mtu_probe);
				if(u->mtu_probes >= UdxMtuProbes)
					u->mtu_state = UdxMtuComplete;
				else
					u->mtu_want = 1;
			}
			sendpkt(u, p);
			if(p->rto < 2000)
				p->rto *= 2;
		}
	}

	if(u->writeEnded && !u->endSent){
		UdxPkt *p;

		if(u->nout == u->cout){
			u->cout = u->cout * 2 + 16;
			u->out = realloc(u->out, u->cout * sizeof(UdxPkt));
			if(u->out == nil)
				sysfatal("udx9: %r");
		}
		p = &u->out[u->nout++];
		memset(p, 0, sizeof *p);
		p->seq = u->seq++;
		p->flags = UdxData | UdxEnd;
		p->len = 0;
		p->rto = 300;
		sendpkt(u, p);
		u->endSent = 1;
	}
}

int
udx_open(Udx *u, char *remote, char *local, uint localid, uint remoteid,
	char *err, int errlen)
{
	char dir[256];
	int cfd;

	memset(u, 0, sizeof *u);
	u->fd = dial(remote, local, dir, &cfd);
	if(u->fd < 0){
		snprint(err, errlen, "dial %s: %r", remote);
		return -1;
	}
	close(cfd);
	u->localid = localid;
	u->remoteid = remoteid;
	udx_mtuinit(u);
	if(hx_spawn(reader, u, 16384, &u->rpid) < 0){
		snprint(err, errlen, "udx reader: %r");
		close(u->fd);
		u->fd = -1;
		return -1;
	}
	u->startms = nowms();
	return 0;
}

int
udx_attach(Udx *u, int fd, uint localid, uint remoteid, char *err, int errlen)
{
	USED(err);
	USED(errlen);
	memset(u, 0, sizeof *u);
	u->fd = fd;
	u->localid = localid;
	u->remoteid = remoteid;
	udx_mtuinit(u);
	if(hx_spawn(reader, u, 16384, &u->rpid) < 0){
		snprint(err, errlen, "udx reader: %r");
		close(u->fd);
		u->fd = -1;
		return -1;
	}
	u->startms = nowms();
	return 0;
}

void
udx_attach_io(Udx *u, UdxXfer send, UdxXfer recv, void *ctx,
	uint localid, uint remoteid)
{
	memset(u, 0, sizeof *u);
	u->fd = -1;
	u->xsend = send;
	u->xrecv = recv;
	u->xctx = ctx;
	u->localid = localid;
	u->remoteid = remoteid;
	udx_mtuinit(u);
	if(hx_spawn(reader, u, 16384, &u->rpid) < 0)
		u->rdead = 1;
	u->startms = nowms();
}

/*
 * Drain queued packets through the protocol without handing data to the
 * reader: acks, heartbeats and window updates are handled, and any payload
 * stays in rbuf for the next udx_read.  Idle callers use this so a peer
 * that pings gets answered instead of timing us out.
 */
void
udx_tick(Udx *u)
{
	UdxRaw p;

	if(u == nil || u->closed)
		return;
	for(;;){
		lock(&u->lk);
		if(u->rawt == u->rawh){
			unlock(&u->lk);
			break;
		}
		p = u->raw[u->rawt];
		u->rawt = (u->rawt + 1) % nelem(u->raw);
		unlock(&u->lk);
		if(p.len > 0)
			process(u, p.data, p.len);
	}
}

void
udx_inject(Udx *u, u8 *data, int len)
{
	UdxRaw p;
	int next;

	if(len <= 0 || len > (int)sizeof p.data)
		return;
	memmove(p.data, data, len);
	p.len = len;
	lock(&u->lk);
	next = (u->rawh + 1) % nelem(u->raw);
	if(next != u->rawt){
		u->raw[u->rawh] = p;
		u->rawh = next;
	}
	unlock(&u->lk);
}

int
udx_write(Udx *u, u8 *data, int len)
{
	int off, n;
	UdxPkt *p;

	if(u->closed || u->writeEnded)
		return -1;
	off = 0;
	while(off < len){
		n = len - off;
		if(n > u->mtu - UdxIpOverhead - UdxHeader)
			n = u->mtu - UdxIpOverhead - UdxHeader;
		if(n <= 0)
			return -1;
		if(u->nout == u->cout){
			u->cout = u->cout * 2 + 16;
			u->out = realloc(u->out, u->cout * sizeof(UdxPkt));
			if(u->out == nil)
				sysfatal("udx9: %r");
		}
		p = &u->out[u->nout++];
		memset(p, 0, sizeof *p);
		p->seq = u->seq++;
		p->flags = UdxData;
		p->len = n;
		p->rto = 300;
		p->data = mallocz(n, 1);
		if(p->data == nil)
			sysfatal("udx9: %r");
		memmove(p->data, data + off, n);
		off += n;
	}
	flush(u);
	return 0;
}

int
udx_read(Udx *u, u8 *buf, int cap, int timeoutms)
{
	UdxRaw p;
	uvlong deadline;
	int m;

	deadline = nowms() + timeoutms;
	for(;;){
		if(u->rlen > 0){
			m = u->rlen < cap ? u->rlen : cap;
			memmove(buf, u->rbuf, m);
			memmove(u->rbuf, u->rbuf + m, u->rlen - m);
			u->rlen -= m;
			return m;
		}
		if(u->closed || u->rdead)
			return -1;
		if(u->remoteEnded && u->nooo == 0 && u->ack > u->remoteEndSeq)
			return 0;
		flush(u);
		if(nowms() >= deadline)
			return 0;
		sleep(10);
		for(;;){
			lock(&u->lk);
			if(u->rawt == u->rawh){
				unlock(&u->lk);
				break;
			}
			p = u->raw[u->rawt];
			u->rawt = (u->rawt + 1) % nelem(u->raw);
			unlock(&u->lk);
			if(p.len > 0)
				process(u, p.data, p.len);
		}
	}
}

void
udx_end(Udx *u)
{
	u->writeEnded = 1;
	flush(u);
}

void
udx_close(Udx *u)
{
	u8 buf[UdxHeader];
	int i;

	/*
	 * Idempotent: after the first close the buffers are gone.  A remote
	 * UdxDestroy may already have set u->closed in process(), so do not
	 * return on that alone -- the reader still has to be joined and the
	 * buffers freed.
	 */
	if(u->rpid == 0 && u->out == nil && u->ooo == nil && u->rbuf == nil)
		return;
	if(!u->closed){
		u->closed = 1;
		if(u->xsend != nil || u->fd >= 0){
			header(buf, UdxDestroy, u->remoteid, 0, u->seq, u->ack);
			xwrite(u, buf, sizeof buf);
			if(u->xsend == nil)
				close(u->fd);
			u->fd = -1;
		}
	}
	/*
	 * Join the reader before freeing the buffers it still looks at.
	 * The reader wakes on closed (its read is under a 200 ms alarm, and
	 * a custom xrecv returns -1 once the Udx is closed), so this is a
	 * short wait.  It is not bounded on purpose: a timeout here would
	 * free memory the reader may still use.  xrecv implementations must
	 * return when the stream is closed.
	 */
	if(u->rpid > 0){
		for(;;){
			lock(&u->lk);
			i = u->rdead;
			unlock(&u->lk);
			if(i)
				break;
			sleep(1);
		}
		u->rpid = 0;
	}
	for(i = 0; i < u->nout; i++)
		free(u->out[i].data);
	for(i = 0; i < u->nooo; i++)
		free(u->ooo[i].data);
	free(u->out);
	free(u->ooo);
	free(u->rbuf);
	u->out = nil;
	u->ooo = nil;
	u->rbuf = nil;
	u->closed = 1;
}
