#include <u.h>
#include <libc.h>
#include <ip.h>
#include "monocypher.h"
#include "tweetnacl_p9.h"
#include "o9_dht.h"
#include "o9_punch.h"
#include "o9_udx9.h"
#include "o9_nstream.h"
#include "o9_holepunch.h"
#include "o9_hcwire.h"
#include "o9_hypercore.h"
#include "o9_hxenv.h"

/*
 * Serve a feed on the DHT: announce the topic with our address, answer
 * PEER_HANDSHAKE with a Noise IK responder and a noisePayload, then run
 * the hypercore server over the holepunched UDX stream.
 */

enum {
	MaxAddrs = 8,
	SMaxFrame = 1 << 20,
	DefaultMaxSessions = 8,
	MaxSessionsLimit = 64,
	MaxHandshakes = 64,
	HsLifeMs = 30000,
	SessionStack = 65536,
};

typedef struct Net Net;
typedef struct Sess Sess;
typedef struct Hs Hs;
typedef struct AnnCtx AnnCtx;

/* A completed handshake waiting for its first UDX packet. */
struct Hs {
	int	used;
	u32	lid;		/* our per-session UDX id */
	u32	peerudx;	/* the client's UDX id */
	DHTAddr	peer;
	Noise	no;		/* completed IK responder state */
	uvlong	when;
};

/* One live UDX session.  Its packets are queued by the dispatcher and
 * drained by the Udx reader through sessrecv(). */
struct Sess {
	Net	*n;
	DHTAddr	peer;
	u32	lid, peerudx;
	Noise	no;
	SStream	tx, rx;
	Udx	u;
	Lock	lk;
	UdxRaw	q[32];
	int	qh, qt, qn;
	int	done;
	Sess	*next;
};

struct Net {
	Punch	*punch;
	HCFeed	*feeds[2];
	int	nfeeds;
	u8	seed[32];
	u8	pk[32], sk[64];
	DHTAddr	addrs[MaxAddrs];
	int	naddrs;
	Noise	no;
	u32	udxid;
	int	*stop;		/* the seed's close() flag */
	Lock	lk;		/* protects sess */
	Sess	*sess;
	int	maxsess;	/* o9hxmaxsessions, default 8 */
	Hs	hs[MaxHandshakes];
	AnnCtx	*ann;		/* re-announce proc, joined on stop */
};

static int
put32(u8 *p, uint v)
{
	p[0] = v;
	p[1] = v >> 8;
	p[2] = v >> 16;
	p[3] = v >> 24;
	return 4;
}

/* compact-encoding's uint: <=0xfc one byte, else 0xfd/0xfe/0xff + LE */
static int
putvar(u8 *p, uvlong v)
{
	int i;

	if(v <= 0xfc){
		p[0] = v;
		return 1;
	}
	if(v <= 0xffff){
		p[0] = 0xfd;
		p[1] = v;
		p[2] = v >> 8;
		return 3;
	}
	if(v <= 0xffffffffULL){
		p[0] = 0xfe;
		for(i = 0; i < 4; i++)
			p[1+i] = v >> (8*i);
		return 5;
	}
	p[0] = 0xff;
	for(i = 0; i < 8; i++)
		p[1+i] = v >> (8*i);
	return 9;
}

static int
getvar(u8 *p, int n, uvlong *v)
{
	int i;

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
		*v = 0;
		for(i = 0; i < 4; i++)
			*v |= (uvlong)p[1+i] << (8*i);
		return 5;
	}
	if(p[0] == 0xff){
		if(n < 9)
			return -1;
		*v = 0;
		for(i = 0; i < 8; i++)
			*v |= (uvlong)p[1+i] << (8*i);
		return 9;
	}
	return -1;
}

static int
netlocal(Net *n)
{
	char path[128], buf[128];
	int fd, i, np;
	char *f[8];
	u16 port;

	snprint(path, sizeof path, "%s/local", n->punch->dir);
	fd = open(path, OREAD);
	if(fd < 0)
		return -1;
	i = read(fd, buf, sizeof buf - 1);
	close(fd);
	if(i <= 0)
		return -1;
	buf[i] = 0;
	{
		char *p = strrchr(buf, '!');
		if(p == nil)
			return -1;
		port = atoi(p + 1);
	}
	np = 0;
	/* the address the kernel picks to reach a bootstrap node */
	{
		char rdir[128], lbuf[128];
		int rfd, cfd, m;

		snprint(path, sizeof path, "udp!88.99.3.86!49737");
		rfd = dial(path, nil, rdir, &cfd);
		if(rfd >= 0){
			char lpath[256];

			snprint(lpath, sizeof lpath, "%s/local", rdir);
			m = open(lpath, OREAD);
			if(m >= 0){
				int k = read(m, lbuf, sizeof lbuf - 1);

				close(m);
				if(k > 0){
					char *bang;
					DHTAddr a;

					lbuf[k] = 0;
					bang = strrchr(lbuf, '!');
					if(bang != nil){
						*bang = 0;
						memset(&a, 0, sizeof a);
						if(v4parseip(a.ip, lbuf) != nil
						&& a.ip[0] != 0){
							a.port = port;
							n->addrs[np++] = a;
						}
					}
				}
			}
			close(rfd);
		}
	}
	memset(&n->addrs[np], 0, sizeof n->addrs[0]);
	n->addrs[np].ip[0] = 127;
	n->addrs[np].ip[3] = 1;
	n->addrs[np].port = port;
	np++;
	n->naddrs = np;
	return 0;
}

static int
dnstopic(char *topic, u8 out[32])
{
	/* topic is the discovery key in hex */
	int i, hi, lo;

	if(strlen(topic) != 64)
		return -1;
	for(i = 0; i < 32; i++){
		hi = topic[2*i];
		lo = topic[2*i+1];
		if(hi >= '0' && hi <= '9') hi -= '0';
		else if(hi >= 'a' && hi <= 'f') hi = hi - 'a' + 10;
		else if(hi >= 'A' && hi <= 'F') hi = hi - 'A' + 10;
		else return -1;
		if(lo >= '0' && lo <= '9') lo -= '0';
		else if(lo >= 'a' && lo <= 'f') lo = lo - 'a' + 10;
		else if(lo >= 'A' && lo <= 'F') lo = lo - 'A' + 10;
		else return -1;
		out[i] = (hi << 4) | lo;
	}
	return 0;
}

/* decoder for the noisePayload the client sends */
static int
decnoise(u8 *b, int n, uvlong *udxid, int *haveudx, DHTAddr *addrs, int *naddr)
{
	uvlong ver, flags, v, count;
	int m, o;

	o = 0;
	if((m = getvar(b + o, n - o, &ver)) < 0 || ver != 1)
		return -1;
	o += m;
	if((m = getvar(b + o, n - o, &flags)) < 0)
		return -1;
	o += m;
	if((m = getvar(b + o, n - o, &v)) < 0)	/* error */
		return -1;
	o += m;
	if((m = getvar(b + o, n - o, &v)) < 0)	/* firewall */
		return -1;
	o += m;
	*haveudx = 0;
	*naddr = 0;
	if(flags & 1){	/* holepunchInfo */
		if((m = getvar(b + o, n - o, &v)) < 0)
			return -1;
		o += m;
		if((m = getvar(b + o, n - o, &count)) < 0)
			return -1;
		o += m;
		if(count > (uvlong)(n - o) / 12)
			return -1;
		o += count * 12;
	}
	if(flags & 2){	/* addresses4 */
		int i;

		if((m = getvar(b + o, n - o, &count)) < 0 || count > 16)
			return -1;
		o += m;
		if((uvlong)(n - o) < count * 6)
			return -1;
		for(i = 0; i < (int)count && *naddr < 16; i++){
			memmove(addrs[*naddr].ip, b + o + 6*i, 4);
			addrs[*naddr].port = b[o+6*i+4] | b[o+6*i+5] << 8;
			(*naddr)++;
		}
		o += count * 6;
	}
	if(flags & 4){	/* addresses6 */
		if((m = getvar(b + o, n - o, &count)) < 0)
			return -1;
		o += m;
		if(count > (uvlong)(n - o) / 18)
			return -1;
		o += count * 18;
	}
	if(flags & 8){	/* udx: version, features, id, seq */
		if((m = getvar(b + o, n - o, &v)) < 0)
			return -1;
		o += m;
		if((m = getvar(b + o, n - o, &v)) < 0)
			return -1;
		o += m;
		if((m = getvar(b + o, n - o, &v)) < 0)
			return -1;
		o += m;
		*udxid = v;
		*haveudx = 1;
		if((m = getvar(b + o, n - o, &v)) < 0)
			return -1;
		o += m;
	}
	return 0;
}

/*
 * Our noisePayload: version 1, addresses4 + udx + secretStream, firewall
 * OPEN so the client goes straight to one of our addresses.
 */
static int
encnoise(Net *n, u8 *b, int cap)
{
	int o, i;

	if(cap < 64 + n->naddrs * 6)
		return -1;
	o = 0;
	o += putvar(b + o, 1);
	o += putvar(b + o, 2 | 8 | 16);
	o += putvar(b + o, 0);		/* error */
	o += putvar(b + o, 1);		/* firewall OPEN */
	o += putvar(b + o, n->naddrs);
	for(i = 0; i < n->naddrs; i++){
		memmove(b + o, n->addrs[i].ip, 4);
		b[o+4] = n->addrs[i].port;
		b[o+5] = n->addrs[i].port >> 8;
		o += 6;
	}
	o += putvar(b + o, 1);		/* udx version */
	o += putvar(b + o, 0);		/* features */
	o += putvar(b + o, n->udxid);
	o += putvar(b + o, 0);		/* seq */
	o += putvar(b + o, 1);		/* secretStream version */
	return o;
}

static int
dhtquery(u8 *b, int n, DHTAddr *from, ulong *tid, uvlong *command,
	u8 **value, int *vlen)
{
	uvlong flags, v;
	int m, o;

	if(n < 12 || b[0] != DHTRequest)
		return -1;
	o = 1;
	if((m = getvar(b + o, n - o, &flags)) < 0)
		return -1;
	o += m;
	if(o + 8 > n)
		return -1;
	*tid = b[o] | b[o+1] << 8;
	o += 2;
	memmove(from->ip, b + o, 4);
	from->port = b[o+4] | b[o+5] << 8;
	o += 6;
	if(flags & DHTFlagID){
		if(n - o < 32) return -1;
		o += 32;
	}
	if(flags & DHTFlagToken){
		if(n - o < 32) return -1;
		o += 32;
	}
	if((m = getvar(b + o, n - o, command)) < 0)
		return -1;
	o += m;
	if(flags & DHTFlagTarget){
		if(n - o < 32) return -1;
		o += 32;
	}
	*value = nil;
	*vlen = 0;
	if(flags & DHTFlagValue){
		if((m = getvar(b + o, n - o, &v)) < 0 || v > (uvlong)(n - o - m))
			return -1;
		o += m;
		*value = b + o;
		*vlen = v;
	}
	return 0;
}

static int
dhtreplytid(Net *n, DHTAddr *to, u16 tid, u8 *value, int vlen)
{
	u8 out[2048];
	int o;

	o = 0;
	out[o++] = DHTResponse;
	out[o++] = DHTFlagValue;
	out[o++] = tid;
	out[o++] = tid >> 8;
	memmove(out + o, to->ip, 4);
	o += 4;
	out[o++] = to->port;
	out[o++] = to->port >> 8;
	o += putvar(out + o, vlen);
	if(vlen > 0){
		memmove(out + o, value, vlen);
		o += vlen;
	}
	return punch_send(n->punch, to, out, o);
}

static int
readn2(Udx *u, u8 *b, int n)
{
	int got, m;

	got = 0;
	while(got < n){
		m = udx_read(u, b + got, n - got, 5000);
		if(m <= 0)
			return -1;
		got += m;
	}
	return 0;
}

static u32
rd32(u8 *p)
{
	return p[0] | p[1] << 8 | p[2] << 16 | p[3] << 24;
}

static uvlong
nowms(void)
{
	return nsec() / 1000000;
}

/* A free handshake slot, or the oldest one (expired entries first). */
static Hs*
hsslot(Net *n)
{
	int i, old;
	uvlong now;

	now = nowms();
	old = 0;
	for(i = 0; i < MaxHandshakes; i++){
		if(!n->hs[i].used)
			return &n->hs[i];
		if(n->hs[i].when < n->hs[old].when)
			old = i;
		if(now - n->hs[i].when > HsLifeMs)
			return &n->hs[i];
	}
	return &n->hs[old];
}

/* The handshake whose reply carried this UDX id, if it is still fresh. */
static Hs*
hsfind(Net *n, u32 lid)
{
	int i;

	for(i = 0; i < MaxHandshakes; i++){
		if(!n->hs[i].used || n->hs[i].lid != lid)
			continue;
		if(nowms() - n->hs[i].when > HsLifeMs){
			n->hs[i].used = 0;
			return nil;
		}
		return &n->hs[i];
	}
	return nil;
}

static Sess*
sessfind(Net *n, u32 lid)
{
	Sess *s;

	lock(&n->lk);
	for(s = n->sess; s != nil; s = s->next)
		if(!s->done && s->lid == lid)
			break;
	unlock(&n->lk);
	return s;
}

static int
sesscount(Net *n)
{
	Sess *s;
	int i;

	i = 0;
	lock(&n->lk);
	for(s = n->sess; s != nil; s = s->next)
		if(!s->done)
			i++;
	unlock(&n->lk);
	return i;
}

static Sess*
sessnew(Net *n, Hs *h, DHTAddr *from)
{
	Sess *s;

	s = mallocz(sizeof *s, 1);
	if(s == nil)
		return nil;
	s->n = n;
	s->peer = *from;
	s->lid = h->lid;
	s->peerudx = h->peerudx;
	s->no = h->no;
	h->used = 0;
	lock(&n->lk);
	s->next = n->sess;
	n->sess = s;
	unlock(&n->lk);
	return s;
}

static void
sessdrop(Net *n, Sess *s)
{
	Sess **pp;

	lock(&n->lk);
	for(pp = &n->sess; *pp != nil; pp = &(*pp)->next)
		if(*pp == s){
			*pp = s->next;
			break;
		}
	unlock(&n->lk);
	free(s);
}

static void
sessenqueue(Sess *s, u8 *pkt, int len)
{
	int next;

	if(len <= 0 || len > (int)sizeof s->q[0].data)
		return;
	lock(&s->lk);
	if(s->qn < nelem(s->q)){
		next = (s->qh + 1) % nelem(s->q);
		memmove(s->q[s->qh].data, pkt, len);
		s->q[s->qh].len = len;
		s->qh = next;
		s->qn++;
	}
	unlock(&s->lk);
}

static int
sesssend(void *v, u8 *buf, int len)
{
	Sess *s;

	s = v;
	return punch_send(s->n->punch, &s->peer, buf, len);
}

static int
sessrecv(void *v, u8 *buf, int cap)
{
	Sess *s;
	int n;

	s = v;
	for(;;){
		lock(&s->lk);
		if(s->u.closed){
			unlock(&s->lk);
			return -1;
		}
		if(s->qn > 0){
			n = s->q[s->qt].len;
			if(n > cap)
				n = cap;
			memmove(buf, s->q[s->qt].data, n);
			s->qt = (s->qt + 1) % nelem(s->q);
			s->qn--;
			unlock(&s->lk);
			return n;
		}
		unlock(&s->lk);
		sleep(1);
	}
}

/* One session proc: the secretstream header, then the sync protocol. */
static void
sessrun(void *v)
{
	Sess *s;
	u8 hdr[3], body[64], txhdr[24], txid[32], rxid[32];
	u8 frame[3+32+24];
	char err[160];
	int r, o;

	s = v;
	if(readn2(&s->u, hdr, 3) < 0
	|| (hdr[0] | hdr[1] << 8 | hdr[2] << 16) != 56)
		goto out;
	if(readn2(&s->u, body, 56) < 0)
		goto out;
	ns_streamid(rxid, s->no.h, 1);
	if(memcmp(body, rxid, 32) != 0)
		goto out;
	/* the client's header keys our rx */
	ss_init(&s->rx, body + 32, s->no.rx);
	ns_streamid(txid, s->no.h, 0);
	randombytes(txhdr, sizeof txhdr);
	ss_init(&s->tx, txhdr, s->no.tx);
	o = 0;
	frame[o++] = 56;
	frame[o++] = 0;
	frame[o++] = 0;
	memmove(frame + o, txid, 32);
	o += 32;
	memmove(frame + o, txhdr, 24);
	o += 24;
	if(udx_write(&s->u, frame, o) < 0)
		goto out;
	r = hx_serve_udx(&s->u, &s->tx, &s->rx, s->no.h, s->n->feeds,
		s->n->nfeeds, s->n->stop, err, sizeof err);
	if(r < 0)
		fprint(2, "seed: udx serve: %s\n", err);
out:
	udx_close(&s->u);
	lock(&s->n->lk);
	s->done = 1;
	unlock(&s->n->lk);
}

/* Free sessions whose proc has finished.  Only the dispatcher frees. */
static void
sessreap(Net *n)
{
	Sess *s, **pp;

	for(;;){
		lock(&n->lk);
		for(s = n->sess; s != nil && !s->done; s = s->next)
			;
		if(s == nil){
			unlock(&n->lk);
			break;
		}
		for(pp = &n->sess; *pp != nil; pp = &(*pp)->next)
			if(*pp == s){
				*pp = s->next;
				break;
			}
		unlock(&n->lk);
		free(s);
	}
}

/* Route one UDX packet to its session, creating it from a handshake. */
static void
sessstart(Net *n, DHTAddr *from, u8 *pkt, int len)
{
	Hs *h;
	Sess *s;
	u32 lid;

	lid = rd32(pkt + 4);
	s = sessfind(n, lid);
	if(s == nil){
		h = hsfind(n, lid);
		if(h == nil)
			return;
		if(sesscount(n) >= n->maxsess){
			h->used = 0;
			return;
		}
		s = sessnew(n, h, from);
		if(s == nil)
			return;
		udx_attach_io(&s->u, sesssend, sessrecv, s, lid, s->peerudx);
		if(hx_spawn(sessrun, s, SessionStack, nil) < 0){
			udx_close(&s->u);
			sessdrop(n, s);
			return;
		}
	}
	sessenqueue(s, pkt, len);
}

static int
handleq(Net *n, DHTAddr *src, u8 *pkt, int len, char *err, int errlen)
{
	DHTAddr todummy;
	u8 *value;
	ulong tid;
	int vlen;
	uvlong cmd;

	if(dhtquery(pkt, len, &todummy, &tid, &cmd, &value, &vlen) < 0)
		return -1;
	if(getenv("o9hxdebug") != nil)
		fprint(2, "seed: query cmd %llud from %d.%d.%d.%d:%d vlen %d\n",
			cmd, src->ip[0], src->ip[1], src->ip[2], src->ip[3],
			src->port, vlen);
	if(cmd != 0 || value == nil)	/* PEER_HANDSHAKE */
		return -1;
	{
		DHTAddr caddr, caddrs[16];
		u8 plain[1024], out[1024], rep[1200];
		uvlong ver, flags, mode, nlen, v, udxid;
		u8 ns[32];
		int m, o, plen, rlen, olen, naddr, haveudx, i;

		o = 0;
		if((m = getvar(value + o, vlen - o, &flags)) < 0)
			return -1;
		o += m;
		if((m = getvar(value + o, vlen - o, &mode)) < 0)
			return -1;
		o += m;
		if((m = getvar(value + o, vlen - o, &nlen)) < 0
		|| nlen > (uvlong)(vlen - o - m))
			return -1;
		o += m;
		if(mode != 0 || nlen == 0)	/* FROM_CLIENT */
			return -1;
		dht_namespace(ns, "hyperswarm/dht", 0);
		noise_init_ik(&n->no, 0, n->seed, nil, ns, 32);
		if(noise_ik_read(&n->no, value + o, nlen, plain, sizeof plain, &plen) < 0){
			snprint(err, errlen, "seed: ik read");
			return -1;
		}
		if(decnoise(plain, plen, &udxid, &haveudx, caddrs, &naddr) < 0)
			return -1;
		if(!haveudx)
			return -1;
		/*
		 * A fresh UDX id per handshake: the reply carries it and the
		 * client stamps its packets with it, so the dispatcher can
		 * route each session without one shared peer address.
		 */
		do {
			randombytes((u8*)&n->udxid, sizeof n->udxid);
		} while(n->udxid == 0 || hsfind(n, n->udxid) != nil
			|| sessfind(n, n->udxid) != nil);
		if(getenv("o9hxdebug") != nil)
			fprint(2, "seed: handshake ok, client udx %ud -> lid %ud\n",
				udxid, n->udxid);
		olen = encnoise(n, out, sizeof out);
		if(olen < 0)
			return -1;
		if(noise_ik_write(&n->no, out, olen, rep + 64, &rlen) < 0){
			snprint(err, errlen, "seed: ik write");
			return -1;
		}
		/*
		 * Keep the completed responder state for the session proc.  A
		 * new handshake can reuse n->no as soon as this is copied.
		 */
		{
			Hs *h = hsslot(n);

			h->used = 1;
			h->lid = n->udxid;
			h->peerudx = udxid;
			h->peer = *src;
			h->no = n->no;
			h->when = nowms();
		}
		/* handshake reply: flags=0, mode=REPLY(4), noise buffer */
		o = 0;
		o += putvar(rep + o, 0);
		o += putvar(rep + o, 4);
		o += putvar(rep + o, rlen);
		memmove(rep + o, rep + 64, rlen);
		o += rlen;
		USED(ver);
		USED(v);
		USED(caddr);
		USED(i);
		{
			int rr = dhtreplytid(n, src, tid, rep, o);

			if(getenv("o9hxdebug") != nil)
				fprint(2, "seed: reply tid %d len %d -> %d\n",
					tid, o, rr);
			return rr;
		}
	}
}

/*
 * Serve until the parent is gone.  Announce to the topic, answer
 * handshakes, and switch to UDX when the client reaches us.
 */
/*
 * The DHT forgets an announcement; hyperdht re-announces about every five
 * minutes (and whenever it loses relays).  A seed that only announced at
 * startup became unfindable while its session carried on, which is exactly
 * when a long-running server matters.
 */
enum { AnnounceRefreshMs = 5*60*1000, AnnounceStack = 32768 };

typedef struct AnnCtx AnnCtx;
struct AnnCtx {
	u8	topic[32];
	u8	pk[32], sk[64];
	DHTAddr	addrs[MaxAddrs];
	int	naddrs;
	int	*stop;
	int	exited;
};

static int
announcetick(void)
{
	char *v;
	int ms;

	ms = AnnounceRefreshMs;
	v = getenv("o9hxannounce");
	if(v != nil && atoi(v) > 0)
		ms = atoi(v);
	return ms;
}

static void
announceproc(void *v)
{
	AnnCtx *a;
	DHT *d;
	char e[160];
	int waited, tick, i;

	a = v;
	for(;;){
		tick = announcetick();
		for(waited = 0; waited < tick; waited += 1000){
			if(a->stop != nil && *a->stop)
				break;
			sleep(1000);
		}
		if(a->stop != nil && *a->stop)
			break;
		d = mallocz(sizeof *d, 1);
		if(d == nil)
			continue;
		dht_init(d);
		for(i = 0; i < 2; i++){
			if(dht_announce_topic(d, a->topic, a->pk, a->sk,
			    a->addrs, a->naddrs, e, sizeof e) > 0)
				break;
			sleep(1000);
		}
		free(d);
		if(getenv("o9hxdebug") != nil)
			fprint(2, "seed: re-announced\n");
	}
	/*
	 * Do not free: seednet_serve joins on exited, then frees.  Freeing
	 * here would let the seed read freed memory while waiting.
	 */
	a->exited = 1;
}

/* Caller has just announced: keep the record fresh from its own proc. */
static AnnCtx*
seedrefresh(u8 *topic, u8 *pk, u8 *sk, DHTAddr *addrs, int naddrs, int *stop)
{
	AnnCtx *a;

	a = mallocz(sizeof *a, 1);
	if(a == nil)
		return nil;
	memmove(a->topic, topic, 32);
	memmove(a->pk, pk, 32);
	memmove(a->sk, sk, 64);
	memmove(a->addrs, addrs, sizeof a->addrs);
	a->naddrs = naddrs;
	a->stop = stop;
	if(hx_spawn(announceproc, a, AnnounceStack, nil) < 0){
		free(a);
		return nil;
	}
	return a;
}

int
seednet_serve(HCFeed **feeds, int nfeeds, int *stop, int *ready,
	char *err, int errlen)
{
	Net *n;
	DHT *d;
	u8 topic[32], big[2048];
	int i;

	n = mallocz(sizeof *n, 1);
	if(n == nil){
		snprint(err, errlen, "seed: %r");
		return -1;
	}
	n->stop = stop;
	n->maxsess = DefaultMaxSessions;
	{
		char *v = getenv("o9hxmaxsessions");

		if(v != nil && v[0] != '\0'){
			long k = strtoll(v, nil, 10);

			if(k > 0)
				n->maxsess = k > MaxSessionsLimit ? MaxSessionsLimit : k;
		}
	}
	werrstr("");	/* an absent optional env var is not an error */
	if(getenv("o9hxdebug") != nil)
		fprint(2, "seed: max sessions %d\n", n->maxsess);
	if(nfeeds <= 0 || nfeeds > 2){
		snprint(err, errlen, "seed: bad feed count");
		free(n);
		return -1;
	}
	for(i = 0; i < nfeeds; i++)
		n->feeds[i] = feeds[i];
	n->nfeeds = nfeeds;
	randombytes(n->seed, 32);
	crypto_sign_seed_keypair(n->pk, n->sk, n->seed);
	n->punch = punch_open("udp!*!0", err, errlen);
	if(n->punch == nil){
		free(n);
		return -1;
	}
	if(netlocal(n) < 0){
		snprint(err, errlen, "seed: no local address: %r");
		punch_close(n->punch);
		free(n->punch);
		free(n);
		return -1;
	}
	if(getenv("o9hxdebug") != nil){
		for(i = 0; i < n->naddrs; i++)
			fprint(2, "seed: addr %d.%d.%d.%d:%d\n",
				n->addrs[i].ip[0], n->addrs[i].ip[1],
				n->addrs[i].ip[2], n->addrs[i].ip[3],
				n->addrs[i].port);
	}
	memmove(topic, feeds[0]->discovery, 32);

	d = mallocz(sizeof *d, 1);
	if(d == nil){
		snprint(err, errlen, "seed: %r");
		punch_close(n->punch);
		free(n->punch);
		free(n);
		return -1;
	}
	dht_init(d);
	for(i = 0; i < 2; i++){
		char e[160];

		if(dht_announce_topic(d, topic, n->pk, n->sk, n->addrs, n->naddrs,
			e, sizeof e) > 0)
			break;
		sleep(1000);
	}
	free(d);
	if(i == 2){
		snprint(err, errlen, "seed: announce failed");
		punch_close(n->punch);
		free(n->punch);
		free(n);
		return -1;
	}
	fprint(2, "seed: announced\n");
	/* The topic is live: the caller may start looking for it now. */
	if(ready != nil)
		*ready = 1;
	n->ann = seedrefresh(topic, n->pk, n->sk, n->addrs, n->naddrs, stop);

	/*
	 * One dispatcher reads the announced socket; each peer gets its own
	 * session proc, Udx and queue, so a slow or stalled peer does not
	 * hold up the others.  The handshake reply carried the per-session
	 * UDX id, which is how a packet is routed here.
	 */
	for(;;){
		DHTAddr from;
		int r;

		sessreap(n);
		if(stop != nil && *stop)
			break;
		r = punch_recv(n->punch, &from, big, sizeof big, 1000);
		if(r <= 0)
			continue;
		if(big[0] == DHTRequest)
			handleq(n, &from, big, r, err, errlen);
		else if(r >= 20 && big[0] == 0xff && big[1] == 1)
			sessstart(n, &from, big, r);
	}
	/* Let every session proc see stop and leave before n goes away. */
	while(sesscount(n) > 0){
		sessreap(n);
		sleep(10);
	}
	/* The re-announce proc checks stop once a second; join it too. */
	while(n->ann != nil && !n->ann->exited)
		sleep(10);
	free(n->ann);
	n->ann = nil;
	punch_close(n->punch);
	free(n->punch);
	free(n);
	return 0;
}
