#ifndef O9_DHT_H
#define O9_DHT_H

#include "tweetnacl_p9.h"

typedef unsigned short u16;

enum {
	DHTRequest	= 0x03,
	DHTResponse	= 0x13,

	DHTPing		= 0,
	DHTPingNat	= 1,
	DHTFindNode	= 2,
	DHTDownHint	= 3,
	DHTDelayedPing	= 4,

	DHTFlagID	= 1,
	DHTFlagToken	= 2,
	DHTFlagInternal	= 4,
	DHTFlagTarget	= 8,
	DHTFlagValue	= 16,
};

typedef struct DHTAddr DHTAddr;
struct DHTAddr {
	u8	ip[4];
	u16	port;
};

typedef struct DHTNode DHTNode;
struct DHTNode {
	DHTAddr	addr;
	u8	id[32];
	int	hasid;
	int	queried;
};

struct Punch;
typedef struct DHT DHT;
struct DHT {
	u8	id[32];
	DHTNode	nodes[512];
	int	nnodes;
};

typedef struct DHTPeer DHTPeer;
struct DHTPeer {
	u8	publicKey[32];
	DHTAddr	*relay;
	int	nrelay;
};

typedef struct DHTReply DHTReply;
struct DHTReply {
	u16	tid;
	DHTAddr	peer;	/* the node that answered */
	DHTAddr	to;	/* our address as seen by it */
	u8	id[32];
	int	hasid;
	u8	token[32];
	int	hastoken;
	DHTNode	*closer;
	int	ncloser;
	u64	error;
	u8	*value;
	int	vlen;
};

int	dht_ping(char *addr, DHTReply*, char *err, int errlen);
int	dht_findnode(char *addr, u8 target[32], DHTReply*, char *err, int errlen);
int	dht_request(char *addr, uvlong command, int internal, u8 *target,
		u8 *value, int vlen, DHTReply*, char *err, int errlen);
int	dht_request_punch(struct Punch *p, DHTAddr *to, uvlong command,
		int internal, u8 *target, u8 *value, int vlen, DHTReply*,
		char *err, int errlen);
void	dht_namespace(u8 out[32], char *name, int id);
void	dht_freereply(DHTReply*);
void	dht_init(DHT*);
void	dht_setyield(void (*)(void*), void*);
void	dht_idfromaddr(u8 out[32], DHTAddr*);
int	dht_lookup(DHT*, u8 target[32], DHTNode *out, int max, char *err, int errlen);
int	dht_announce(char *nodeaddr, u8 *topic, u8 *pk, u8 *sk,
		DHTAddr *relays, int nrelays, char *err, int errlen);
int	dht_announce_topic(DHT*, u8 *topic, u8 *pk, u8 *sk,
		DHTAddr *relays, int nrelays, char *err, int errlen);
int	dht_lookup_topic(DHT*, u8 target[32], DHTPeer *peers, int maxpeers,
		DHTNode *nodes, int maxnodes, char *err, int errlen);
void	dht_freepeers(DHTPeer *peers, int n);
void	dht_addrstr(DHTAddr*, char *buf, int len);

#endif
