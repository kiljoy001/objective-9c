/*
 * hyperfs: the swarm driver and feed server.
 *
 * The client side (swarm_connect/read/list/stat/range) reaches a drive by
 * key through DHT, holepunch, Noise, protomux and Hypercore sync.  The
 * serving side (seed/hxserve) answers a peer with the read-only sync
 * protocol.  There is no 9P listener here.
 */
#include <u.h>
#include <libc.h>
#include <ip.h>
#include <fcall.h>
#include "monocypher.h"
#include "o9_dht.h"
#include "o9_noise.h"
#include "o9_nstream.h"
#include "o9_secretstream.h"
#include "o9_protomux.h"
#include "o9_udx9.h"
#include "o9_punch.h"
#include "o9_holepunch.h"
#include "o9_hswarm.h"
#include "o9_hdrive.h"
#include "o9_hyperbee.h"

/*
 * A long connect must not starve the drives that are already open: their
 * keepalives need acknowledgements.  The helper installs a tick callback
 * that runs on this proc between the blocking waits.
 */
static void (*yieldfn)(void*);
static void *yieldctx;

void
swarm_setyield(void (*f)(void*), void *ctx)
{
	yieldfn = f;
	yieldctx = ctx;
	dht_setyield(f, ctx);
}

static void
swarmyield(void)
{
	if(yieldfn != nil)
		yieldfn(yieldctx);
}

void randombytes(u8*, u64);

enum {
	MaxFrame	= 131072,
};

typedef struct Conn Conn;

struct Conn {
	Noise	no;
	Udx	u;
	SStream	tx;
	SStream	rx;
	PM	pm;
	HXDrive	drive;
	Punch	punch;
	u8	enckey[32];
	int	enc;
	uvlong	version;
	int	haspunch;
	uvlong	peerudx;
	uint	localid;
	u8	*frame;
	u8	*plain;
	int	connected;
};

/* ---------- compact integers ---------- */

static int
putuint(u8 *p, uvlong n)
{
	int i;

	if(n <= 0xfc){ p[0] = n; return 1; }
	if(n <= 0xffff){ p[0] = 0xfd; p[1] = n; p[2] = n >> 8; return 3; }
	if(n <= 0xffffffffULL){
		p[0] = 0xfe;
		for(i = 0; i < 4; i++) p[1+i] = n >> (8*i);
		return 5;
	}
	p[0] = 0xff;
	for(i = 0; i < 8; i++) p[1+i] = n >> (8*i);
	return 9;
}

static int
getuint(u8 *p, int n, uvlong *v)
{
	uvlong x;
	int i;

	if(n < 1) return -1;
	if(p[0] <= 0xfc){ *v = p[0]; return 1; }
	if(p[0] == 0xfd){
		if(n < 3) return -1;
		*v = p[1] | p[2] << 8;
		return 3;
	}
	if(p[0] == 0xfe){
		if(n < 5) return -1;
		x = 0;
		for(i = 0; i < 4; i++) x |= (uvlong)p[1+i] << (8*i);
		*v = x;
		return 5;
	}
	if(n < 9) return -1;
	x = 0;
	for(i = 0; i < 8; i++) x |= (uvlong)p[1+i] << (8*i);
	*v = x;
	return 9;
}

/* ---------- DHT / handshake payloads ---------- */

static int
encpayload(u8 *b, int cap, uvlong udxid, int firewall)
{
	int o;

	o = 0;
	if(cap < 64) return -1;
	o += putuint(b + o, 1);
	o += putuint(b + o, 8 | 16);
	o += putuint(b + o, 0);
	o += putuint(b + o, firewall);
	o += putuint(b + o, 1);
	o += putuint(b + o, 0);
	o += putuint(b + o, udxid);
	o += putuint(b + o, 0);
	o += putuint(b + o, 1);
	return o;
}

typedef struct HPInfo HPInfo;
struct HPInfo {
	uvlong	id;
	int	n;
	DHTAddr	relay[8];
	DHTAddr	peer[8];
};

static void
hpgetaddr(u8 *p, DHTAddr *a)
{
	memmove(a->ip, p, 4);
	a->port = p[4] | p[5] << 8;
}

static int
dechandshake(u8 *b, int n, int *mode, u8 **noise, int *nlen,
	DHTAddr *peer, int *haspeer)
{
	uvlong flags, md, len;
	int m, o;

	o = 0;
	if((m = getuint(b + o, n - o, &flags)) < 0) return -1;
	o += m;
	if((m = getuint(b + o, n - o, &md)) < 0) return -1;
	o += m;
	*mode = md;
	if((m = getuint(b + o, n - o, &len)) < 0 || len > (uvlong)(n - o))
		return -1;
	o += m;
	*noise = b + o;
	*nlen = len;
	o += len;
	*haspeer = 0;
	if(flags & 1){
		if(n - o < 6) return -1;
		hpgetaddr(b + o, peer);
		*haspeer = 1;
	}
	return 0;
}

static int
encpayloadhandshake(u8 *b, int cap, u8 *noise, int nlen)
{
	int o;

	o = 0;
	if(cap < nlen + 32) return -1;
	o += putuint(b + o, 0);
	o += putuint(b + o, 0);
	o += putuint(b + o, nlen);
	memmove(b + o, noise, nlen);
	return o + nlen;
}

static int
decpayload(u8 *b, int n, int *ver, int *err, int *fw, uvlong *udx,
	int *hasudx, DHTAddr *addrs, int *naddr, HPInfo *hp)
{
	uvlong flags, v, count, ev, fv;
	int m, o;

	o = 0;
	if((m = getuint(b + o, n - o, &v)) < 0) return -1;
	o += m;
	*ver = v;
	if(v != 1) return -1;
	if((m = getuint(b + o, n - o, &flags)) < 0) return -1;
	o += m;
	if((m = getuint(b + o, n - o, &ev)) < 0) return -1;
	o += m;
	*err = ev;
	if((m = getuint(b + o, n - o, &fv)) < 0) return -1;
	o += m;
	*fw = fv;
	*hasudx = 0;
	*naddr = 0;
	if(flags & 1){
		if((m = getuint(b + o, n - o, &v)) < 0) return -1;
		o += m;
		hp->id = v;
		if((m = getuint(b + o, n - o, &count)) < 0 || count > 8) return -1;
		o += m;
		if((uvlong)(n - o) < count * 12) return -1;
		hp->n = count;
		for(m = 0; m < (int)count; m++){
			hpgetaddr(b + o, &hp->relay[m]);
			hpgetaddr(b + o + 6, &hp->peer[m]);
			o += 12;
		}
	}
	if(flags & 2){
		if((m = getuint(b + o, n - o, &count)) < 0 || count > 256) return -1;
		o += m;
		if((uvlong)(n - o) < count * 6) return -1;
		for(m = 0; m < (int)count && *naddr < 16; m++){
			addrs[*naddr].ip[0] = b[o+6*m];
			addrs[*naddr].ip[1] = b[o+6*m+1];
			addrs[*naddr].ip[2] = b[o+6*m+2];
			addrs[*naddr].ip[3] = b[o+6*m+3];
			addrs[*naddr].port = b[o+6*m+4] | b[o+6*m+5] << 8;
			(*naddr)++;
		}
		o += count * 6;
	}
	if(flags & 4){
		if((m = getuint(b + o, n - o, &count)) < 0 || count > 256) return -1;
		o += m;
		if((uvlong)(n - o) < count * 18) return -1;
		o += count * 18;
	}
	if(flags & 8){
		if((m = getuint(b + o, n - o, &v)) < 0) return -1;
		o += m;
		if((m = getuint(b + o, n - o, &v)) < 0) return -1;
		o += m;
		if((m = getuint(b + o, n - o, &v)) < 0) return -1;
		o += m;
		*udx = v;
		*hasudx = 1;
		if((m = getuint(b + o, n - o, &count)) < 0) return -1;
		o += m;
	}
	return 0;
}

/* ---------- UDX / protomux ---------- */

static int
get24(u8 *p)
{
	return p[0] | p[1] << 8 | p[2] << 16;
}

static void
put24(u8 *p, int n)
{
	p[0] = n;
	p[1] = n >> 8;
	p[2] = n >> 16;
}

static int
uxreadn(Udx *u, u8 *p, int n, int timeout)
{
	int got, m;

	got = 0;
	while(got < n){
		m = udx_read(u, p + got, n - got, timeout);
		if(m <= 0)
			return -1;
		got += m;
	}
	return 0;
}

static void
pmwrite(void *v, u8 *buf, int len)
{
	Conn *c;
	u8 *out;
	int n;

	c = v;
	out = mallocz(len + 32, 1);
	if(out == nil)
		sysfatal("hyperfs: %r");
	n = ss_push(&c->tx, out + 3, buf, len, SSMessage);
	if(n < 0){
		free(out);
		return;
	}
	if(getenv("o9hxdebug") != nil)
		fprint(2, "pmwrite %d -> %d\n", len, n);
	put24(out, n);
	udx_write(&c->u, out, n + 3);
	free(out);
}

static int
hcpump_to(Conn *c, int ms)
{
	u8 hdr[3];
	int n, m, tag;

	if(c == nil)
		return -1;
	if(uxreadn(&c->u, hdr, 3, ms) < 0)
		return -1;
	n = get24(hdr);
	if(n <= 0 || n > MaxFrame)
		return -1;
	if(uxreadn(&c->u, c->frame, n, ms) < 0)
		return -1;
	m = ss_pull(&c->rx, c->plain, c->frame, n, &tag);
	if(m < 0)
		return -1;
	/* An empty secretstream message is the peer's keepalive. */
	if(m == 0)
		return 0;
	return pm_recv(&c->pm, c->plain, m);
}

static int
hcpump(void *v)
{
	return hcpump_to(v, 5000);
}

/*
 * Drain already-queued frames for a short window so a live append's sync is
 * processed before the next read.  Returns 0 on success or a short timeout,
 * -1 only if the session is broken.
 */
int
swarm_pump(void *v)
{
	Conn *c;
	uvlong mlen, blen;
	int i, r;

	c = v;
	if(c == nil)
		return -1;
	mlen = c->drive.meta.remoteLength;
	blen = c->drive.blob.remoteLength;
	for(i = 0; i < 8; i++){
		r = hcpump_to(c, 250);
		if(r < 0)
			break;
	}
	USED(mlen);
	USED(blen);
	return c->u.closed ? -1 : 0;
}

static HXCore*
hccore(Conn *c, PMChan *ch)
{
	if(ch->idlen != 32)
		return nil;
	if(memcmp(ch->id, c->drive.meta.discovery, 32) == 0)
		return &c->drive.meta;
	if(memcmp(ch->id, c->drive.blob.discovery, 32) == 0)
		return &c->drive.blob;
	return nil;
}

static void
hcopen(void *v, PMChan *ch, u8 *hs, int hslen)
{
	Conn *c;
	HXCore *h;

	c = v;
	h = hccore(c, ch);
	if(h == nil)
		return;
	if(hx_onopen(h, ch, hs, hslen) < 0)
		return;
	ch->userdata = h;
}

static void
hcmsg(void *v, PMChan *ch, int type, u8 *buf, int len)
{
	HXCore *h;

	USED(v);
	h = ch->userdata;
	if(h != nil)
		hx_onmsg(h, ch, type, buf, len);
}

static int
hshake(Conn *c, char *err, int errlen)
{
	u8 hdr[24], frame[128], txid[32], rxid[32];

	randombytes(hdr, sizeof hdr);
	ss_init(&c->tx, hdr, c->no.tx);
	ns_streamid(txid, c->no.h, 1);
	put24(frame, 56);
	memmove(frame + 3, txid, 32);
	memmove(frame + 35, hdr, 24);
	{
		int r;

		r = udx_write(&c->u, frame, 59);
		if(r < 0){
			snprint(err, errlen, "secretstream write");
			return -1;
		}
		r = uxreadn(&c->u, frame, 3, 5000);
		if(r < 0 || get24(frame) != 56){
			snprint(err, errlen, "secretstream header");
			return -1;
		}
		r = uxreadn(&c->u, frame + 3, 56, 5000);
		if(r < 0){
			snprint(err, errlen, "secretstream body");
			return -1;
		}
	}
	ns_streamid(rxid, c->no.h, 0);
	if(memcmp(frame + 3, rxid, 32) != 0){
		snprint(err, errlen, "secretstream stream id");
		return -1;
	}
	ss_init(&c->rx, frame + 35, c->no.rx);
	return 0;
}

/* ---------- holepunch ---------- */

static int
punchsample(Punch *pn, DHTNode *nodes, int nnodes, DHTAddr *addr, int *fw)
{
	DHTReply r;
	DHTAddr s[8];
	char err[256];
	int i, j, n, best, hits, maxhits;

	n = 0;
	fprint(2, "punchsample: %d nodes\n", nnodes);
	for(i = 0; i < nnodes && n < nelem(s); i++){
		if(dht_request_punch(pn, &nodes[i].addr, DHTPing, 1, nil, nil, 0,
			&r, err, sizeof err) < 0)
			continue;
		s[n++] = r.to;
		dht_freereply(&r);
	}
	fprint(2, "punchsample: %d answered\n", n);
	if(n == 0)
		return -1;
	best = 0;
	maxhits = 0;
	for(i = 0; i < n; i++){
		hits = 0;
		for(j = 0; j < n; j++)
			if(punch_sameaddr(&s[i], &s[j]))
				hits++;
		if(hits > maxhits){
			maxhits = hits;
			best = i;
		}
	}
	*addr = s[best];
	fprint(2, "punchsample: best %d.%d.%d.%d:%d hits %d/%d\n",
		addr->ip[0], addr->ip[1], addr->ip[2], addr->ip[3],
		addr->port, maxhits, n);
	if(maxhits == n)
		*fw = 2;
	else if(maxhits == 1)
		*fw = 3;
	else
		*fw = 0;
	return 0;
}

static int
tryholepunch(Conn *c, u8 target[32], DHTAddr *relay, HPInfo *hp,
	DHTAddr *server, DHTAddr *lan, int nlan, DHTNode *nodes, int nnodes,
	char *err, int errlen)
{
	HPPayload p, rp;
	DHTReply r;
	DHTAddr ext, cand[24], rpeer, from;
	u8 secret[32], local[32], token[32], servertoken[32];
	u8 plain[512], cipher[1024], out[1024], *payload;
	u8 *pre, *msg;
	char host[64], a[64];
	int round, n, m, mode, plen, haspeer, haveserver, ncand, i, fw, havepre;
	int remotefw;

	pre = mallocz(2048, 1);
	msg = mallocz(2048, 1);
	if(pre == nil || msg == nil){
		free(pre);
		free(msg);
		snprint(err, errlen, "holepunch: %r");
		return -1;
	}
	fprint(2, "tryholepunch: enter fw %d remotefw %d\n", fw, remotefw);
	hp_secret(secret, c->no.h);
	randombytes(local, sizeof local);
	haveserver = 0;
	ncand = 0;
	fw = 2;
	remotefw = 2;
	c->punch.haspeer = 0;
	memset(&ext, 0, sizeof ext);
	punchsample(&c->punch, nodes, nnodes, &ext, &fw);

	for(round = 0; round < 2; round++){
		memset(&p, 0, sizeof p);
		p.firewall = fw;
		p.round = round;
		if(round == 1){
			p.punching = 1;
			if(ext.port != 0){
				p.addrs = &ext;
				p.naddrs = 1;
			}
			snprint(host, sizeof host, "%d.%d.%d.%d",
				server->ip[0], server->ip[1], server->ip[2],
				server->ip[3]);
			hp_token(token, local, host);
			memmove(p.token, token, 32);
			p.hastoken = 1;
			if(haveserver){
				memmove(p.remtoken, servertoken, 32);
				p.hasremtoken = 1;
			}
		} else {
			p.remote = *server;
			p.hasremote = 1;
		}
		n = hp_payload_encode(plain, sizeof plain, &p);
		if(n < 0) goto fail;
		n = hp_encrypt(cipher, sizeof cipher, plain, n, secret);
		if(n < 0) goto fail;
		n = hp_message_encode(msg, 2048, 0, hp->id, cipher, n, nil);
		if(n < 0) goto fail;
		if(dht_request_punch(&c->punch, relay, 1, 0, target, msg, n, &r,
			a, sizeof a) < 0){
			snprint(err, errlen, "holepunch round %d: %s", round, a);
			goto fail;
		}
		if(r.value == nil){
			snprint(err, errlen, "holepunch round %d: no value", round);
			dht_freereply(&r);
			goto fail;
		}
		if(hp_message_decode(r.value, r.vlen, &mode, &hp->id, &payload,
			&plen, &rpeer, &haspeer) < 0 || mode != 4){
			snprint(err, errlen, "holepunch round %d: bad reply", round);
			dht_freereply(&r);
			goto fail;
		}
		m = hp_decrypt(out, sizeof out, payload, plen, secret);
		if(m < 0 || hp_payload_decode(out, m, &rp) < 0){
			snprint(err, errlen, "holepunch round %d: bad payload", round);
			dht_freereply(&r);
			goto fail;
		}
		if(rp.error != 0){
			snprint(err, errlen, "holepunch round %d: remote error %d",
				round, rp.error);
			free(rp.addrs);
			dht_freereply(&r);
			goto fail;
		}
		remotefw = rp.firewall;
		if(rp.hastoken){
			memmove(servertoken, rp.token, 32);
			haveserver = 1;
		}
		if(round == 0 && !ext.port)
			ext = r.to;
		for(i = 0; i < rp.naddrs && ncand < nelem(cand); i++)
			cand[ncand++] = rp.addrs[i];
		if(haspeer && ncand < nelem(cand))
			cand[ncand++] = rpeer;
		free(rp.addrs);
		dht_freereply(&r);
	}

	if(ncand < nelem(cand)){
		for(i = 0; i < ncand; i++)
			if(punch_sameaddr(&cand[i], server))
				break;
		if(i == ncand)
			cand[ncand++] = *server;
	}
	for(i = 0; i < nlan && ncand < nelem(cand); i++){
		DHTAddr la;
		int k;

		la = lan[i];
		la.port = server->port;
		for(k = 0; k < ncand; k++)
			if(punch_sameaddr(&cand[k], &la))
				break;
		if(k == ncand)
			cand[ncand++] = la;
	}
	fprint(2, "tryholepunch: ncand %d\n", ncand);
	for(i = 0; i < ncand; i++){
		fprint(2, "swarm: cand %d.%d.%d.%d:%d\n",
			cand[i].ip[0], cand[i].ip[1], cand[i].ip[2],
			cand[i].ip[3], cand[i].port);
	}
	if(ncand == 0){
		snprint(err, errlen, "holepunch: no candidates");
		goto fail;
	}

	havepre = 0;
	if(remotefw >= 3){
		DHTAddr rnd;
		u32 rv;

		if(fw >= 3){
			snprint(err, errlen, "both NATs are random");
			goto fail;
		}
		fprint(2, "hyperfs: random peer; random-port probes\n");
		rnd = *server;
		for(i = 0; i < 1750; i++){
			u8 probe = 0;

			randombytes((u8*)&rv, sizeof rv);
			rnd.port = 1000 + (rv % 64536);
			punch_send(&c->punch, &rnd, &probe, 1);
			n = punch_recv(&c->punch, &from, out, sizeof out, 20);
			if(n == 1 && out[0] == 0){
				c->punch.peer = from;
				c->punch.haspeer = 1;
				goto punched;
			}
			if(n >= 20 && out[0] == 0xff && out[1] == 1){
				c->punch.peer = from;
				c->punch.haspeer = 1;
				memmove(pre, out, n);
				havepre = n;
				goto punched;
			}
		}
		snprint(err, errlen, "random probe timeout");
		goto fail;
	}
	fprint(2, "tryholepunch: probing\n");
	for(round = 0; round < 50; round++){
		for(i = 0; i < ncand; i++){
			u8 probe = 0;

			punch_send(&c->punch, &cand[i], &probe, 1);
		}
		for(;;){
			n = punch_recv(&c->punch, &from, out, sizeof out, 200);
			if(n < 0)
				break;
			if(n == 1 && out[0] == 0){
				c->punch.peer = from;
				c->punch.haspeer = 1;
				goto punched;
			}
			if(n >= 20 && out[0] == 0xff && out[1] == 1){
				c->punch.peer = from;
				c->punch.haspeer = 1;
				memmove(pre, out, n);
				havepre = n;
				goto punched;
			}
		}
	}
	snprint(err, errlen, "holepunch: no reply");
	fprint(2, "tryholepunch: no reply after 50 rounds\n");
	goto fail;

punched:
	fprint(2, "tryholepunch: punched\n");
	fprint(2, "swarm: punched from %d.%d.%d.%d:%d havepre %d\n",
		from.ip[0], from.ip[1], from.ip[2], from.ip[3], from.port,
		havepre);
	punch_attach_udx(&c->punch, &c->u, c->localid, c->peerudx);
	if(havepre)
		udx_inject(&c->u, pre, havepre);
	if(hshake(c, err, errlen) < 0){
		udx_close(&c->u);
		goto fail;
	}
	c->connected = 1;
	free(pre);
	free(msg);
	return 0;

fail:
	fprint(2, "tryholepunch: failed: %s\n", err);
	free(pre);
	free(msg);
	return -1;
}

/* ---------- connection ---------- */

static int
trydirect(Conn *c, DHTAddr *addrs, int naddr, char *err, int errlen)
{
	char remote[128];
	int i;

	for(i = 0; i < naddr; i++){
		snprint(remote, sizeof remote, "udp!%d.%d.%d.%d!%d",
			addrs[i].ip[0], addrs[i].ip[1], addrs[i].ip[2],
			addrs[i].ip[3], addrs[i].port);
		fprint(2, "trydirect: %s\n", remote);
		if(udx_open(&c->u, remote, nil, c->localid, c->peerudx,
			err, errlen) < 0){
			fprint(2, "trydirect: udx: %s\n", err);
			continue;
		}
		fprint(2, "trydirect: stream handshake\n");
		if(hshake(c, err, errlen) < 0){
			fprint(2, "trydirect: hshake: %s\n", err);
			udx_close(&c->u);
			continue;
		}
		c->connected = 1;
		return 0;
	}
	return -1;
}

static int
connectpeer(Conn *c, u8 *topic, u8 *peerkey, int first, char *err,
	int errlen)
{
	DHT *d;
	DHTNode *nodes;
	DHTPeer *peers;
	Noise no;
	HPInfo hp;
	DHTReply r;
	DHTAddr peeraddr, serveraddr, addrs[16];
	u8 seed[32], ns[32], target[32], payload[128], msg[512], hv[600], rp[512];
	u8 *noise;
	char uaddr[128];
	int i, j, k, np, naddr, plen, mlen, hlen, nlen, mode, ver, e, fw;
	int tries;
	int hasudx, haspeer;
	uvlong udx = 0;

	fmtinstall('H', encodefmt);
	/*
	 * The runtime runs this on a fixed-size thread stack, so the node and
	 * peer arrays live on the heap too.
	 */
	nodes = mallocz(16 * sizeof *nodes, 1);
	peers = mallocz(32 * sizeof *peers, 1);
	if(nodes == nil || peers == nil){
		snprint(err, errlen, "swarm: %r");
		free(nodes);
		free(peers);
		return -1;
	}
	dht_namespace(ns, "hyperswarm/dht", 0);
	randombytes(seed, 32);
	/*
	 * DHT holds 512 nodes (~24k); the o9 runtime runs application code on
	 * a small thread stack, so keep it off it.
	 */
	if((d = mallocz(sizeof *d, 1)) == nil){
		snprint(err, errlen, "swarm: %r");
		return -1;
	}
	/*
	 * Topic results are probabilistic: a lookup can come back empty when
	 * the first nodes it picks do not know the topic.  Ask a few times
	 * with a fresh node set before giving up.
	 */
	np = 0;
	for(tries = 0; tries < 3 && np == 0; tries++){
		swarmyield();
		dht_init(d);
		fprint(2, "connectpeer: lookup_topic %d\n", tries);
		np = dht_lookup_topic(d, topic, peers, 32, nodes, 16, err, errlen);
		fprint(2, "connectpeer: np=%d\n", np);
	}
	if(np < 0){
		free(d);
		free(nodes);
		free(peers);
		return -1;
	}

	for(k = 0; k < np; k++){
		i = np > 0 ? (first + k) % np : k;
		swarmyield();
		fprint(2, "cp: peer %d nrelay %d\n", i, peers[i].nrelay);
		if(peerkey != nil && memcmp(peers[i].publicKey, peerkey, 32) != 0)
			continue;
		crypto_blake2b(target, 32, peers[i].publicKey, 32);
		for(j = 0; j < peers[i].nrelay && j < 4; j++){
			swarmyield();
			fprint(2, "cp: noise_init_ik\n");
			noise_init_ik(&no, 1, seed, peers[i].publicKey, ns, 32);
			fprint(2, "cp: encpayload\n");
			plen = encpayload(payload, sizeof payload, c->localid, 0);
			fprint(2, "cp: ik_write\n");
			if(noise_ik_write(&no, payload, plen, msg, &mlen) < 0)
				continue;
			fprint(2, "cp: ik_write ok %d\n", mlen);
			hlen = encpayloadhandshake(hv, sizeof hv, msg, mlen);
			fprint(2, "cp: payloadhs %d\n", hlen);
			snprint(uaddr, sizeof uaddr, "udp!%d.%d.%d.%d!%d",
				peers[i].relay[j].ip[0], peers[i].relay[j].ip[1],
				peers[i].relay[j].ip[2], peers[i].relay[j].ip[3],
				peers[i].relay[j].port);
			fprint(2, "cp: request_punch %s\n", uaddr);
			if(c->haspunch
			? dht_request_punch(&c->punch, &peers[i].relay[j], 0, 0,
				target, hv, hlen, &r, err, errlen) < 0
			: dht_request(uaddr, 0, 0, target, hv, hlen, &r, err,
				errlen) < 0){
				fprint(2, "cp: request failed\n");
				continue;
			}
			fprint(2, "cp: request ok\n");
			fprint(2, "cp: reply %d bytes\n", r.vlen);
			if(r.value == nil){
				dht_freereply(&r);
				continue;
			}
			fprint(2, "cp: dechandshake\n");
			if(dechandshake(r.value, r.vlen, &mode, &noise, &nlen,
				&peeraddr, &haspeer) < 0 || mode != 4){
				dht_freereply(&r);
				continue;
			}
			fprint(2, "cp: mode %d nlen %d\n", mode, nlen);
			if(noise_ik_read(&no, noise, nlen, rp, sizeof rp, &plen) < 0){
				dht_freereply(&r);
				continue;
			}
			fprint(2, "cp: ik_read ok plen %d\n", plen);
			memset(&hp, 0, sizeof hp);
			if(decpayload(rp, plen, &ver, &e, &fw, &udx, &hasudx,
				addrs, &naddr, &hp) < 0 || ver != 1 || e != 0){
				dht_freereply(&r);
				continue;
			}
			fprint(2, "cp: payload ver %d err %d fw %d udx %lud naddr %d\n",
				ver, e, fw, udx, naddr);
			c->peerudx = udx;
			c->no = no;
			serveraddr = haspeer ? peeraddr : peers[i].relay[j];
			/*
			 * The helper is a fresh process, so punching is safe here;
			 * fall back to the relay-observed address and the payload
			 * addresses if it fails.
			 */
			if(c->haspunch && hp.n > 0
			&& tryholepunch(c, target, &peers[i].relay[j], &hp,
				&serveraddr, addrs, naddr, nodes, 4,
				err, errlen) == 0){
				dht_freereply(&r);
				free(d);
				return 0;
			}
			fprint(2, "cp: haspeer %d peeraddr %d.%d.%d.%d:%d\n",
				haspeer, peeraddr.ip[0], peeraddr.ip[1],
				peeraddr.ip[2], peeraddr.ip[3], peeraddr.port);
			if(haspeer){
				DHTAddr pub[1];

				pub[0] = peeraddr;
				if(trydirect(c, pub, 1, err, errlen) == 0){
					dht_freereply(&r);
					free(d);
					return 0;
				}
			}
			if(trydirect(c, addrs, naddr, err, errlen) == 0){
				dht_freereply(&r);
				free(d);
				return 0;
			}
			dht_freereply(&r);
		}
	}
	snprint(err, errlen, "no reachable peer");
	return -1;
}

static char*
hcerr(HXCore *h)
{
	return h->err[0] ? h->err : "timeout";
}

static int
opendrive(Conn *c, u8 *drivekey, char *err, int errlen)
{
	u8 blobkey[32], mk[32];
	HXManifest *cm;
	PMChan *pc;
	int tries, compat;
	uvlong deadline;

	hdv_setup_enc(&c->drive, &c->pm, drivekey, nil, c->no.h,
		c->enc ? c->enckey : nil);
	if(c->version != 0)
		hdv_checkout(&c->drive, c->version);
	c->drive.meta.pump = hcpump;
	c->drive.meta.pumpctx = c;
	hx_open(&c->drive.meta);
	deadline = nsec() + 60000000000ULL;
	for(tries = 0; c->drive.meta.remoteLength == 0
	&& !c->drive.meta.failed && tries < 500; tries++){
		if(nsec() > deadline)
			break;
		if(hcpump(c) < 0)
			break;
	}
	if(c->drive.meta.remoteLength == 0){
		snprint(err, errlen, "meta sync: %s", hcerr(&c->drive.meta));
		return -1;
	}
	cm = nil;
	compat = 0;
	if(c->drive.meta.remoteHasManifest){
		hx_request_manifest(&c->drive.meta);
		for(tries = 0; !c->drive.meta.manDone && !c->drive.meta.failed
		&& tries < 200; tries++)
			if(hcpump(c) < 0)
				break;
		if(!c->drive.meta.manDone){
			snprint(err, errlen, "manifest: %s", hcerr(&c->drive.meta));
			return -1;
		}
		hx_manifest_key(mk, &c->drive.meta.man);
		if(memcmp(mk, drivekey, 32) == 0){
			hx_verify_use(&c->drive.meta, &c->drive.meta.man, 0);
		} else if(c->drive.meta.man.nsigners == 1
		&& memcmp(c->drive.meta.man.signers[0].pk, drivekey, 32) == 0){
			hx_verify_compat(&c->drive.meta);
			compat = 1;
		} else {
			snprint(err, errlen, "manifest key mismatch");
			return -1;
		}
	} else {
		hx_verify_compat(&c->drive.meta);
		compat = 1;
	}
	if(hx_upgrade(&c->drive.meta) < 0){
		snprint(err, errlen, "meta tree: %s", hcerr(&c->drive.meta));
		return -1;
	}
	if(compat){
		if(hb_content_feed(&c->drive.meta, blobkey) != 0){
			snprint(err, errlen, "no content feed");
			return -1;
		}
	} else {
		cm = mallocz(sizeof *cm, 1);
		if(cm == nil || hx_content_manifest(&c->drive.meta, cm) < 0){
			snprint(err, errlen, "content manifest");
			free(cm);
			return -1;
		}
		hx_manifest_key(blobkey, cm);
	}
	{
		uvlong bv = 0;

		if(c->version != 0 && hdv_blobversion(&c->drive, &bv) < 0){
			snprint(err, errlen, "blob version");
			return -1;
		}
		hdv_checkoutblob(&c->drive, bv);
		/* No visible entry: no blob view is needed (and the snapshot
		 * must not depend on the current blob feed being reachable). */
		if(c->version != 0 && bv == 0)
			return 0;
	}
	hdv_setupblob(&c->drive, &c->pm, blobkey, c->no.h);
	c->drive.blob.pump = hcpump;
	c->drive.blob.pumpctx = c;
	if(compat)
		hx_verify_compat(&c->drive.blob);
	else
		hx_verify_use(&c->drive.blob, cm, 1);
	pc = pm_pending(&c->pm, c->drive.blob.discovery, 32);
	if(pc != nil){
		if(hx_onopen(&c->drive.blob, pc, pc->hs, pc->hslen) < 0){
			snprint(err, errlen, "blob open: %s", hcerr(&c->drive.blob));
			return -1;
		}
		pc->userdata = &c->drive.blob;
	} else
		hx_open(&c->drive.blob);
	deadline = nsec() + 60000000000ULL;
	for(tries = 0; c->drive.blob.remoteLength == 0
	&& !c->drive.blob.failed && tries < 500; tries++){
		if(nsec() > deadline)
			break;
		if(hcpump(c) < 0)
			break;
	}
	if(c->drive.blob.remoteLength == 0){
		snprint(err, errlen, "blob sync: %s", hcerr(&c->drive.blob));
		return -1;
	}
	if(hx_upgrade(&c->drive.blob) < 0){
		snprint(err, errlen, "blob tree: %s", hcerr(&c->drive.blob));
		return -1;
	}
	return 0;
}

static void
closeconn(Conn *c)
{
	if(c == nil)
		return;
	if(c->connected){
		udx_close(&c->u);
		c->connected = 0;
	}
	if(c->haspunch)
		punch_close(&c->punch);
	hx_free(&c->drive.meta);
	hx_free(&c->drive.blob);
}

/* ---------- public API for the o9 runtime ---------- */

void*
swarm_connect(u8 *drivekey, char *err, int errlen)
{
	return swarm_connect_at(drivekey, 0, err, errlen);
}

void*
swarm_connect_enc(u8 *drivekey, u8 *enckey, char *err, int errlen)
{
	return swarm_connect_at_enc(drivekey, enckey, 0, err, errlen);
}

void*
swarm_connect_at(u8 *drivekey, int first, char *err, int errlen)
{
	return swarm_connect_at_enc(drivekey, nil, first, err, errlen);
}

void*
swarm_connect_at_enc(u8 *drivekey, u8 *enckey, int first, char *err, int errlen)
{
	return swarm_connect_at_version(drivekey, enckey, first, 0, err, errlen);
}

void*
swarm_connect_version(u8 *drivekey, u8 *enckey, uvlong version,
	char *err, int errlen)
{
	return swarm_connect_at_version(drivekey, enckey, 0, version, err, errlen);
}

void*
swarm_connect_at_version(u8 *drivekey, u8 *enckey, int first, uvlong version,
	char *err, int errlen)
{
	Conn *c;
	Punch *p;
	u8 topic[32];
	char a[64];
	int attempt;

	if(drivekey == nil){
		snprint(err, errlen, "swarm: no drive key");
		return nil;
	}
	c = mallocz(sizeof *c, 1);
	if(c == nil){
		snprint(err, errlen, "swarm: %r");
		return nil;
	}
	c->version = version;
	if(enckey != nil){
		memmove(c->enckey, enckey, 32);
		c->enc = 1;
	}
	/*
	 * Punching is probabilistic: a NAT mapping that fails now can work a
	 * few seconds later from a fresh source port.  Retry the connect with
	 * a new local id and a new punch socket.
	 */
	c->punch.data = -1;
	c->punch.ctl = -1;
	for(attempt = 0; attempt < 4; attempt++){
		swarmyield();
		randombytes((u8*)&c->localid, sizeof c->localid);
		if(c->localid == 0)
			c->localid = 1;
		c->haspunch = 1;
		if(c->punch.data >= 0)
			punch_close(&c->punch);
		c->punch.data = -1;
		c->punch.ctl = -1;
		fprint(2, "swarm: punch_open (attempt %d)\n", attempt);
		p = punch_open("udp!*!0", err, errlen);
		if(p == nil)
			break;
		c->punch = *p;
		free(p);
		dht_addrstr(&c->punch.local, a, sizeof a);
		if(c->frame == nil){
			c->frame = mallocz(MaxFrame, 1);
			c->plain = mallocz(MaxFrame, 1);
			if(c->frame == nil || c->plain == nil){
				snprint(err, errlen, "swarm: %r");
				goto fail;
			}
		}
		crypto_blake2b_keyed(topic, 32, drivekey, 32, (u8*)"hypercore", 9);
		fprint(2, "swarm: connectpeer (attempt %d)\n", attempt);
		if(connectpeer(c, topic, nil, first, err, errlen) == 0)
			break;
		fprint(2, "swarm: attempt %d: %s\n", attempt, err);
		sleep(2000);
		swarmyield();
	}
	if(!c->connected){
		if(err[0] == 0)
			snprint(err, errlen, "swarm: no reachable peer");
		fprint(2, "swarm: giving up: %s\n", err);
		goto fail;
	}
	fprint(2, "swarm: connected, pm_init\n");
	pm_init(&c->pm, pmwrite, c, hcopen, hcmsg, nil);
	fprint(2, "swarm: opendrive\n");
	if(opendrive(c, drivekey, err, errlen) < 0)
		goto fail;
	return c;

fail:
	closeconn(c);
	free(c->frame);
	free(c->plain);
	free(c);
	return nil;
}

int
swarm_read(void *v, char *path, u8 **data, int *len)
{
	Conn *c;

	c = v;
	if(c == nil || path == nil)
		return -1;
	return hdv_get(&c->drive, path, data, len);
}

void
swarm_tick(void *v)
{
	Conn *c;

	c = v;
	if(c != nil)
		udx_tick(&c->u);
}

void
swarm_stats(void *v, char *buf, int len)
{
	Conn *c;

	c = v;
	if(c == nil){
		snprint(buf, len, "no conn");
		return;
	}
	snprint(buf, len, "closed %d rdead %d nrx %llud nprobe %llud seq %ud ack %ud",
		c->u.closed, c->u.rdead, c->u.nrx, c->u.nprobe,
		c->u.seq, c->u.ack);
}

char*
swarm_err(void *v)
{
	Conn *c;

	c = v;
	if(c == nil)
		return "no connection";
	if(c->drive.meta.err[0] != 0)
		return c->drive.meta.err;
	if(c->drive.blob.err[0] != 0)
		return c->drive.blob.err;
	return "";
}

int
swarm_stat(void *v, char *path, struct HXStat *st)
{
	Conn *c;

	c = v;
	if(c == nil || path == nil || st == nil)
		return -1;
	return hdv_stat(&c->drive, path, st);
}

int
swarm_range(void *v, char *path, uvlong off, int len, uchar *out, int *got)
{
	Conn *c;

	c = v;
	if(c == nil || path == nil || out == nil)
		return -1;
	return hdv_readrange(&c->drive, path, off, len, out, got);
}

int
swarm_list(void *v, char *path, void (*cb)(void*,char*,int), void *ctx)
{
	Conn *c;

	c = v;
	if(c == nil || path == nil)
		return -1;
	return hdv_list(&c->drive, path, cb, ctx);
}

void
swarm_close(void *v)
{
	Conn *c;

	c = v;
	if(c == nil)
		return;
	closeconn(c);
	free(c->frame);
	free(c->plain);
	free(c);
}
