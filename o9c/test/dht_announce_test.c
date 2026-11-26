/*
 * Announce a topic on the public DHT, then look it up from the same
 * process: the peer record we stored must come back with our key and
 * relay address.
 */
#include <u.h>
#include <libc.h>
#include "monocypher.h"
#include "o9_dht.h"
#include "o9_hypercore.h"

void randombytes(u8*, u64);

void
main(void)
{
	HCFeed *f;
	DHT *d;
	DHTPeer peers[32];
	DHTNode nodes[16];
	DHTAddr relay;
	u8 seed[32], pk[32], sk[64], key[32], disc[32];
	char *kh;
	char root[64], err[256];
	int i, n, found;

	fmtinstall('H', encodefmt);
	randombytes(seed, sizeof seed);
	snprint(root, sizeof root, "/tmp/dhtann-%d", getpid());
	if(hc_create_seed(&f, root, seed) < 0){
		fprint(2, "create: %r\n");
		exits("create");
	}
	memmove(key, f->key, 32);
	memmove(disc, f->discovery, 32);
	kh = hc_discoveryhex(f);
	hc_close(f);
	USED(key);
	print("feed discovery %s\n", kh);
	free(kh);

	randombytes(seed, sizeof seed);
	crypto_sign_seed_keypair(pk, sk, seed);
	USED(pk);

	memset(&relay, 0, sizeof relay);
	relay.ip[0] = 192;
	relay.ip[1] = 168;
	relay.ip[2] = 2;
	relay.ip[3] = 202;
	relay.port = 9999;

	d = mallocz(sizeof *d, 1);
	if(d == nil)
		exits("mem");
	dht_init(d);		/* installs the alarm note handler */
	{
		static char *boot[] = {
			"node1.hyperdht.org!49737",
			"node2.hyperdht.org!49737",
			"node3.hyperdht.org!49737",
		};
		int ok = 0;

		for(i = 0; i < 3 && !ok; i++){
			if(dht_announce(boot[i], disc, pk, sk, &relay, 1,
				err, sizeof err) == 0)
				ok = 1;
			else
				print("announce %s: %s\n", boot[i], err);
		}
		if(!ok)
			exits("announce");
	}
	print("announced\n");

	n = dht_lookup_topic(d, disc, peers, 32, nodes, 16,
		err, sizeof err);
	if(n < 0){
		print("lookup failed: %s\n", err);
		exits("lookup");
	}
	print("lookup: %d peer(s)\n", n);
	found = 0;
	for(i = 0; i < n; i++){
		print("peer %d relays %d\n", i, peers[i].nrelay);
		if(memcmp(peers[i].publicKey, pk, 32) == 0)
			found = 1;
		if(peers[i].nrelay > 0)
			print("  relay %d.%d.%d.%d:%d\n", peers[i].relay[0].ip[0],
				peers[i].relay[0].ip[1], peers[i].relay[0].ip[2],
				peers[i].relay[0].ip[3], peers[i].relay[0].port);
	}
	print("found self: %d\n", found);
	dht_freepeers(peers, n);
	exits(nil);
}
