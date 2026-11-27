/* vendored from hyper9 dht.c: the Kademlia DHT used for hyperswarm. */
#include <u.h>
#include <libc.h>
#include <ip.h>
#include "monocypher.h"
#include "o9_dht.h"
#include "o9_hxenv.h"
#include "o9_punch.h"

void randombytes(u8*, u64);

static int
putuint(u8 *p, uvlong n)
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
getuint(u8 *p, int n, uvlong *v)
{
	uvlong x;
	int i, m;

	if(n < 1)
		return -1;
	if(p[0] <= 0xfc){
		*v = p[0];
		return 1;
	}
	if(p[0] == 0xfd){
		if(n < 3) return -1;
		*v = p[1] | p[2] << 8;
		return 3;
	}
	if(p[0] == 0xfe){
		if(n < 5) return -1;
		x = 0;
		for(i = 0; i < 4; i++)
			x |= (uvlong)p[1+i] << (8*i);
		*v = x;
		return 5;
	}
	if(n < 9) return -1;
	x = 0;
	for(i = 0; i < 8; i++)
		x |= (uvlong)p[1+i] << (8*i);
	*v = x;
	return 9;
}

void
dht_addrstr(DHTAddr *a, char *buf, int len)
{
	snprint(buf, len, "%d.%d.%d.%d:%d", a->ip[0], a->ip[1], a->ip[2], a->ip[3], a->port);
}

static int
peeraddr(char *dir, DHTAddr *a, char *err, int errlen)
{
	char path[256], buf[128], *p, *ip;
	int fd, n;

	snprint(path, sizeof path, "%s/remote", dir);
	fd = open(path, OREAD);
	if(fd < 0){
		snprint(err, errlen, "open %s: %r", path);
		return -1;
	}
	n = read(fd, buf, sizeof buf - 1);
	close(fd);
	if(n <= 0){
		snprint(err, errlen, "read remote: %r");
		return -1;
	}
	buf[n] = 0;
	p = strrchr(buf, '!');
	if(p == nil){
		snprint(err, errlen, "bad remote %s", buf);
		return -1;
	}
	*p = 0;
	ip = strrchr(buf, '!');
	ip = ip == nil ? buf : ip + 1;
	if(v4parseip(a->ip, ip) == nil){
		snprint(err, errlen, "bad ip %s", ip);
		return -1;
	}
	a->port = atoi(p + 1);
	return 0;
}

static int
connectudp(char *addr, DHTAddr *to, int *fdp, char *err, int errlen)
{
	char dir[256];
	int fd, cfd;

	fd = dial(addr, nil, dir, &cfd);
	if(fd < 0){
		snprint(err, errlen, "dial %s: %r", addr);
		return -1;
	}
	close(cfd);
	if(peeraddr(dir, to, err, errlen) < 0){
		close(fd);
		return -1;
	}
	*fdp = fd;
	return 0;
}

static int
encode(u8 *b, u16 tid, DHTAddr *to, uvlong command, u8 *target,
	u8 *value, int vlen, int internal, u8 *token)
{
	int flags, o;

	flags = (internal ? DHTFlagInternal : 0)
		| (target != nil ? DHTFlagTarget : 0)
		| (value != nil ? DHTFlagValue : 0)
		| (token != nil ? DHTFlagToken : 0);
	o = 0;
	b[o++] = DHTRequest;
	b[o++] = flags;
	b[o++] = tid;
	b[o++] = tid >> 8;
	memmove(b + o, to->ip, 4);
	o += 4;
	b[o++] = to->port;
	b[o++] = to->port >> 8;
	if(token != nil){
		memmove(b + o, token, 32);
		o += 32;
	}
	o += putuint(b + o, command);
	if(target != nil){
		memmove(b + o, target, 32);
		o += 32;
	}
	if(value != nil){
		o += putuint(b + o, vlen);
		memmove(b + o, value, vlen);
		o += vlen;
	}
	return o;
}

static int
decode(u8 *b, int n, DHTReply *r, char *err, int errlen)
{
	uvlong flags, v, count;
	int m, o, i;

	memset(r, 0, sizeof *r);
	if(n < 10 || b[0] != DHTResponse){
		snprint(err, errlen, "not a DHT response");
		return -1;
	}
	o = 1;
	if((m = getuint(b + o, n - o, &flags)) < 0)
		goto bad;
	o += m;
	if(o + 8 > n)
		goto bad;
	r->tid = b[o] | b[o+1] << 8;
	o += 2;
	memmove(r->to.ip, b + o, 4);
	r->to.port = b[o+4] | b[o+5] << 8;
	o += 6;
	if(flags & DHTFlagID){
		if(o + 32 > n) goto bad;
		memmove(r->id, b + o, 32);
		r->hasid = 1;
		o += 32;
	}
	if(flags & DHTFlagToken){
		if(o + 32 > n) goto bad;
		memmove(r->token, b + o, 32);
		r->hastoken = 1;
		o += 32;
	}
	if(flags & 4){
		if((m = getuint(b + o, n - o, &count)) < 0)
			goto bad;
		o += m;
		if(count > 1024 || (uvlong)(n - o) < count * 6)
			goto bad;
		r->closer = mallocz(count * sizeof(DHTNode), 1);
		if(count > 0 && r->closer == nil)
			sysfatal("dht: %r");
		r->ncloser = count;
		for(i = 0; i < count; i++){
			memmove(r->closer[i].addr.ip, b + o, 4);
			r->closer[i].addr.port = b[o+4] | b[o+5] << 8;
			o += 6;
		}
	}
	if(flags & 8){
		if((m = getuint(b + o, n - o, &v)) < 0)
			goto bad;
		o += m;
		r->error = v;
	}
	if(flags & 16){
		if((m = getuint(b + o, n - o, &v)) < 0)
			goto bad;
		o += m;
		if(v > (uvlong)(n - o))
			goto bad;
		r->value = mallocz(v, 1);
		if(v > 0 && r->value == nil)
			sysfatal("dht: %r");
		memmove(r->value, b + o, v);
		r->vlen = v;
		o += v;
	}
	return 0;

bad:
	snprint(err, errlen, "bad DHT reply");
	dht_freereply(r);
	return -1;
}

static void (*yieldfn)(void*);
static void *yieldctx;

void
dht_setyield(void (*f)(void*), void *ctx)
{
	yieldfn = f;
	yieldctx = ctx;
}

/* Not `yield`: plan9port's thread.h maps that name to threadyield. */
static void
dhtyield(void)
{
	if(yieldfn != nil)
		yieldfn(yieldctx);
}

static int alarmnote(void*, char*);

static int
query2t(char *addr, uvlong command, int internal, u8 *target,
	u8 *value, int vlen, u8 *token, DHTReply *r, char *err, int errlen)
{
	u8 req[256], buf[4096];
	DHTAddr to;
	u16 tid;
	int fd, n, len;

	if(connectudp(addr, &to, &fd, err, errlen) < 0)
		return -1;
	randombytes((u8*)&tid, sizeof tid);
	len = encode(req, tid, &to, command, target, value, vlen, internal,
		token);
	if(write(fd, req, len) != len){
		snprint(err, errlen, "write: %r");
		close(fd);
		return -1;
	}
	dhtyield();
	hx_notify_once(alarmnote);
	alarm(4000);
	n = read(fd, buf, sizeof buf);
	alarm(0);
	if(n < 0){
		snprint(err, errlen, "timeout or read: %r");
		close(fd);
		return -1;
	}
	close(fd);
	if(decode(buf, n, r, err, errlen) < 0)
		return -1;
	r->peer = to;
	if(r->tid != tid){
		snprint(err, errlen, "tid mismatch");
		dht_freereply(r);
		return -1;
	}
	return 0;
}

static int
query2(char *addr, uvlong command, int internal, u8 *target,
	u8 *value, int vlen, DHTReply *r, char *err, int errlen)
{
	return query2t(addr, command, internal, target, value, vlen, nil,
		r, err, errlen);
}

int
dht_ping(char *addr, DHTReply *r, char *err, int errlen)
{
	return query2(addr, DHTPing, 1, nil, nil, 0, r, err, errlen);
}

int
dht_findnode(char *addr, u8 target[32], DHTReply *r, char *err, int errlen)
{
	return query2(addr, DHTFindNode, 1, target, nil, 0, r, err, errlen);
}

int
dht_request(char *addr, uvlong command, int internal, u8 *target,
	u8 *value, int vlen, DHTReply *r, char *err, int errlen)
{
	return query2(addr, command, internal, target, value, vlen, r, err, errlen);
}

int
dht_request_punch(Punch *p, DHTAddr *to, uvlong command, int internal,
	u8 *target, u8 *value, int vlen, DHTReply *r, char *err, int errlen)
{
	u8 req[2048], buf[4096];
	DHTAddr from;
	u16 tid;
	int n, len;

	randombytes((u8*)&tid, sizeof tid);
	len = encode(req, tid, to, command, target, value, vlen, internal,
		nil);
	if(punch_send(p, to, req, len) < 0){
		snprint(err, errlen, "punch send: %r");
		return -1;
	}
	for(;;){
		dhtyield();
		n = punch_recv(p, &from, buf, sizeof buf, 5000);
		if(n < 0){
			snprint(err, errlen, "punch recv: %r");
			return -1;
		}
		if(getenv("o9hxdebug") != nil)
			fprint(2, "dht: punch recv %d from %d.%d.%d.%d:%d\n",
				n, from.ip[0], from.ip[1], from.ip[2], from.ip[3],
				from.port);
		if(decode(buf, n, r, err, errlen) < 0){
			if(getenv("o9hxdebug") != nil)
				fprint(2, "dht: decode failed: %s\n", err);
			continue;	/* probe or stray datagram */
		}
		if(r->tid != tid){
			if(getenv("o9hxdebug") != nil)
				fprint(2, "dht: tid %d != %d\n", r->tid, tid);
			dht_freereply(r);
			continue;
		}
		r->peer = *to;
		return 0;
	}
}

void
dht_namespace(u8 out[32], char *name, int id)
{
	u8 seed[32], buf[33];

	crypto_blake2b(seed, 32, (u8*)name, strlen(name));
	memmove(buf, seed, 32);
	buf[32] = id;
	crypto_blake2b(out, 32, buf, 33);
}

void
dht_freereply(DHTReply *r)
{
	free(r->closer);
	free(r->value);
	r->closer = nil;
	r->value = nil;
}

void
dht_idfromaddr(u8 out[32], DHTAddr *a)
{
	u8 b[6];

	memmove(b, a->ip, 4);
	b[4] = a->port;
	b[5] = a->port >> 8;
	crypto_blake2b(out, 32, b, 6);
}

/*
 * query2() uses alarm(4000) as a read timeout.  Without a note handler an
 * expired alarm kills the process ("alarm"), so a single slow or absent
 * DHT node took the whole client down -- a topic with no announcers died
 * instead of reporting zero peers.  Catch the note: read() then returns
 * Eintr and the caller treats it as a timeout.
 */
static int
alarmnote(void *v, char *msg)
{
	USED(v);
	if(msg != nil && strcmp(msg, "alarm") == 0)
		return 1;
	return 0;
}

void
dht_init(DHT *d)
{
	memset(d, 0, sizeof *d);
	randombytes(d->id, 32);
	hx_notify_once(alarmnote);
}

static int
sameaddr(DHTAddr *a, DHTAddr *b)
{
	return memcmp(a->ip, b->ip, 4) == 0 && a->port == b->port;
}

static DHTNode*
addnode(DHT *d, DHTAddr *a, u8 *id)
{
	DHTNode *n;
	int i;

	for(i = 0; i < d->nnodes; i++)
		if(sameaddr(&d->nodes[i].addr, a)){
			n = &d->nodes[i];
			if(id != nil && !n->hasid){
				memmove(n->id, id, 32);
				n->hasid = 1;
			}
			return n;
		}
	if(d->nnodes >= (int)(sizeof d->nodes / sizeof d->nodes[0]))
		return nil;
	n = &d->nodes[d->nnodes++];
	memset(n, 0, sizeof *n);
	n->addr = *a;
	if(id != nil){
		memmove(n->id, id, 32);
		n->hasid = 1;
	} else
		dht_idfromaddr(n->id, a);
	return n;
}

static int
cmpdist(u8 *target, u8 *a, u8 *b)
{
	int i, x, y;

	for(i = 0; i < 32; i++){
		x = target[i] ^ a[i];
		y = target[i] ^ b[i];
		if(x != y)
			return x - y;
	}
	return 0;
}

static DHTNode*
closestunqueried(DHT *d, u8 *target)
{
	DHTNode *best;
	int i;

	best = nil;
	for(i = 0; i < d->nnodes; i++){
		if(d->nodes[i].queried)
			continue;
		if(best == nil || cmpdist(target, d->nodes[i].id, best->id) < 0)
			best = &d->nodes[i];
	}
	return best;
}

static void
addrstr(DHTAddr *a, char *buf, int len)
{
	snprint(buf, len, "udp!%d.%d.%d.%d!%d", a->ip[0], a->ip[1], a->ip[2], a->ip[3], a->port);
}

static void
addreply(DHT *d, DHTReply *r, u8 *target, int markpeer)
{
	DHTNode *n;
	int i;

	n = addnode(d, &r->peer, r->hasid ? r->id : nil);
	if(n != nil && markpeer)
		n->queried = 1;
	for(i = 0; i < r->ncloser; i++)
		addnode(d, &r->closer[i].addr, nil);
	USED(target);
}

int
dht_lookup(DHT *d, u8 target[32], DHTNode *out, int max, char *err, int errlen)
{
	static char *boot[] = {
		"node1.hyperdht.org!49737",
		"node2.hyperdht.org!49737",
		"node3.hyperdht.org!49737",
	};
	char addr[128], e[128];
	DHTReply r;
	DHTNode *c;
	int i, q, round, n, used[512];

	d->nnodes = 0;
	for(i = 0; i < 3; i++){
		snprint(addr, sizeof addr, "udp!%s", boot[i]);
		if(dht_findnode(addr, target, &r, e, sizeof e) < 0)
			continue;
		addreply(d, &r, target, 1);
		dht_freereply(&r);
	}
	if(d->nnodes == 0){
		snprint(err, errlen, "bootstrap failed: %s", e);
		return -1;
	}

	for(round = 0; round < 4; round++){
		for(q = 0; q < 8; q++){
			c = closestunqueried(d, target);
			if(c == nil)
				break;
			c->queried = 1;
			addrstr(&c->addr, addr, sizeof addr);
			if(dht_findnode(addr, target, &r, e, sizeof e) < 0)
				continue;
			addreply(d, &r, target, 0);
			if(r.hasid){
				memmove(c->id, r.id, 32);
				c->hasid = 1;
			}
			dht_freereply(&r);
		}
	}

	memset(used, 0, sizeof used);
	for(n = 0; n < max && n < d->nnodes; n++){
		c = nil;
		for(i = 0; i < d->nnodes; i++){
			if(used[i])
				continue;
			if(c == nil || cmpdist(target, d->nodes[i].id, c->id) < 0)
				c = &d->nodes[i];
		}
		if(c == nil)
			break;
		out[n] = *c;
		used[c - d->nodes] = 1;
	}
	return n;
}

static int
parsepeers(u8 *p, int n, DHTPeer **out, int *nout)
{
	DHTPeer *ps, *np;
	uvlong count, i, j, nrelay;
	int m, o, len;

	ps = nil;
	len = 0;
	if((m = getuint(p, n, &count)) < 0)
		return -1;
	p += m, n -= m;
	if(count > 1024)
		return -1;
	for(i = 0; i < count; i++){
		if(n < 32)
			goto bad;
		np = realloc(ps, (len + 1) * sizeof(DHTPeer));
		if(np == nil)
			sysfatal("dht: %r");
		ps = np;
		memset(&ps[len], 0, sizeof(DHTPeer));
		memmove(ps[len].publicKey, p, 32);
		p += 32, n -= 32;
		if((m = getuint(p, n, &nrelay)) < 0)
			goto bad;
		p += m, n -= m;
		if(nrelay > 256 || (uvlong)n < nrelay * 6)
			goto bad;
		ps[len].relay = mallocz(nrelay * sizeof(DHTAddr), 1);
		if(nrelay > 0 && ps[len].relay == nil)
			sysfatal("dht: %r");
		ps[len].nrelay = nrelay;
		for(j = 0; j < nrelay; j++){
			memmove(ps[len].relay[j].ip, p, 4);
			ps[len].relay[j].port = p[4] | p[5] << 8;
			p += 6, n -= 6;
		}
		len++;
	}
	*out = ps;
	*nout = len;
	return 0;

bad:
	for(i = 0; i < (uvlong)len; i++)
		free(ps[i].relay);
	free(ps);
	return -1;
}

void
dht_freepeers(DHTPeer *peers, int n)
{
	int i;

	for(i = 0; i < n; i++)
		free(peers[i].relay);
	free(peers);
}

int
dht_lookup_topic(DHT *d, u8 target[32], DHTPeer *peers, int maxpeers,
	DHTNode *nodes, int maxnodes, char *err, int errlen)
{
	char addr[128], e[128];
	DHTReply r;
	DHTPeer *found, *np;
	int i, j, k, n, nfound, total;

	n = dht_lookup(d, target, nodes, maxnodes, err, errlen);
	if(n < 0)
		return -1;
	found = nil;
	nfound = 0;
	for(i = 0; i < n; i++){
		addrstr(&nodes[i].addr, addr, sizeof addr);
		if(query2(addr, 3, 0, target, nil, 0, &r, e, sizeof e) < 0)
			continue;
		if(r.value != nil && r.vlen > 0
		&& parsepeers(r.value, r.vlen, &np, &k) == 0){
			for(j = 0; j < k; j++){
				int dup = 0;

				for(total = 0; total < nfound; total++)
					if(memcmp(found[total].publicKey, np[j].publicKey, 32) == 0){
						dup = 1;
						break;
					}
				if(dup){
					free(np[j].relay);
					continue;
				}
				if(nfound >= maxpeers){
					free(np[j].relay);
					continue;
				}
				found = realloc(found, (nfound + 1) * sizeof(DHTPeer));
				if(found == nil)
					sysfatal("dht: %r");
				found[nfound++] = np[j];
			}
			free(np);
		}
		dht_freereply(&r);
	}
	for(i = 0; i < nfound; i++)
		peers[i] = found[i];
	free(found);
	return nfound;
}


/*
 * Announce a peer under a topic.  The signature binds the record to the
 * node's id and token, so a FIND_NODE reply comes first:
 *
 *   signable = NS_ANNOUNCE || BLAKE2b(topic || id || token || peer || refresh)
 *   value    = flags(peer|signature) || peer || signature
 *
 * "peer" is publicKey, relay count, then the addresses.
 */
int
dht_announce(char *nodeaddr, u8 *topic, u8 *pk, u8 *sk,
	DHTAddr *relays, int nrelays, char *err, int errlen)
{
	u8 ns[32], peer[600], msg[1024], hash[32], signable[64];
	u8 sm[128], val[700], tok[32];
	char uaddr[192];
	DHTReply r;
	uvlong smlen;
	int o, n, i, attempt, ok;

	if(nrelays < 0 || nrelays > 32){
		snprint(err, errlen, "announce: bad relay count");
		return -1;
	}
	if(strncmp(nodeaddr, "udp!", 4) == 0)
		snprint(uaddr, sizeof uaddr, "%s", nodeaddr);
	else
		snprint(uaddr, sizeof uaddr, "udp!%s", nodeaddr);
	/* FIND_PEER (hyperdht command 2, not internal) issues the token.
	 * One-shot UDP queries fail often enough to retry. */
	ok = 0;
	memset(&r, 0, sizeof r);
	for(attempt = 0; attempt < 3 && !ok; attempt++){
		if(dht_request(uaddr, 2, 0, topic, nil, 0, &r, err, errlen) < 0)
			continue;
		if(r.hasid && r.hastoken)
			ok = 1;
		else {
			dht_freereply(&r);
			memset(&r, 0, sizeof r);
		}
	}
	if(!ok){
		snprint(err, errlen, "announce: no id or token");
		return -1;
	}

	o = 0;
	memmove(peer + o, pk, 32);
	o += 32;
	o += putuint(peer + o, nrelays);
	for(i = 0; i < nrelays; i++){
		memmove(peer + o, relays[i].ip, 4);
		peer[o+4] = relays[i].port;
		peer[o+5] = relays[i].port >> 8;
		o += 6;
	}
	n = o;

	memmove(tok, r.token, 32);
	o = 0;
	memmove(msg + o, topic, 32);
	o += 32;
	memmove(msg + o, r.id, 32);
	o += 32;
	memmove(msg + o, r.token, 32);
	o += 32;
	memmove(msg + o, peer, n);
	o += n;
	crypto_blake2b(hash, 32, msg, o);
	dht_namespace(ns, "hyperswarm/dht", 4);
	memmove(signable, ns, 32);
	memmove(signable + 32, hash, 32);
	if(crypto_sign(sm, &smlen, signable, 64, sk) != 0){
		dht_freereply(&r);
		snprint(err, errlen, "announce: signature failed");
		return -1;
	}
	dht_freereply(&r);

	o = 0;
	o += putuint(val + o, 1 | 4);	/* peer | signature */
	memmove(val + o, peer, n);
	o += n;
	memmove(val + o, sm, 64);
	o += 64;

	if(query2t(uaddr, 4, 0, topic, val, o, tok, &r, err, errlen) < 0)
		return -1;
	if(r.error != 0){
		snprint(err, errlen, "announce rejected: %llud", r.error);
		dht_freereply(&r);
		return -1;
	}
	dht_freereply(&r);
	return 0;
}


/*
 * Announce to the nodes closest to the topic: a lookup asks those nodes,
 * so a record left on a far bootstrapper is never seen.
 */
int
dht_announce_topic(DHT *d, u8 *topic, u8 *pk, u8 *sk,
	DHTAddr *relays, int nrelays, char *err, int errlen)
{
	DHTNode nodes[16];
	char addr[128], e[128];
	int n, i, ok;

	if(d == nil || topic == nil || pk == nil || sk == nil)
		return -1;
	n = dht_lookup(d, topic, nodes, nelem(nodes), err, errlen);
	if(n < 0)
		return -1;
	ok = 0;
	for(i = 0; i < n && i < 4; i++){
		addrstr(&nodes[i].addr, addr, sizeof addr);
		if(dht_announce(addr, topic, pk, sk, relays, nrelays,
			e, sizeof e) == 0)
			ok++;
		else if(err != nil && e[0] != 0 && err[0] == 0)
			snprint(err, errlen, "%s: %s", addr, e);
	}
	if(ok == 0){
		if(err[0] == 0)
			snprint(err, errlen, "announce: no node accepted");
		return -1;
	}
	return ok;
}
