/* What do the public DHT nodes put in their replies? */
#include <u.h>
#include <libc.h>
#include "monocypher.h"
#include "o9_dht.h"

void randombytes(u8*, u64);

static void
show(char *what, DHTReply *r)
{
	print("%s: id %d token %d closer %d error %llud value %d\n",
		what, r->hasid, r->hastoken, r->ncloser, r->error, r->vlen);
}

void
main(void)
{
	DHT *d;
	DHTReply r;
	u8 target[32];
	char err[256];

	d = mallocz(sizeof *d, 1);
	if(d == nil)
		exits("mem");
	dht_init(d);
	randombytes(target, 32);

	if(dht_ping("udp!node1.hyperdht.org!49737", &r, err, sizeof err) < 0)
		print("ping: %s\n", err);
	else {
		show("ping", &r);
		dht_freereply(&r);
	}
	if(dht_findnode("udp!node1.hyperdht.org!49737", target, &r, err, sizeof err) < 0)
		print("findnode: %s\n", err);
	else {
		show("findnode", &r);
		dht_freereply(&r);
	}
	if(dht_request("udp!node1.hyperdht.org!49737", 2, 0, target, nil, 0, &r,
		err, sizeof err) < 0)
		print("findpeer: %s\n", err);
	else {
		show("findpeer", &r);
		dht_freereply(&r);
	}
	exits(nil);
}
