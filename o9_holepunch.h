#ifndef O9_HOLEPUNCH_H
#define O9_HOLEPUNCH_H

#include "o9_dht.h"

enum {
	HPConnected	= 1,
	HPPunching	= 2,
	HPAddresses	= 4,
	HPRemoteAddress	= 8,
	HPToken		= 16,
	HPRemoteToken	= 32,
};

typedef struct HPPayload HPPayload;
struct HPPayload {
	int	connected;
	int	punching;
	int	error;
	int	firewall;
	int	round;
	DHTAddr	*addrs;
	int	naddrs;
	DHTAddr	remote;
	int	hasremote;
	u8	token[32];
	int	hastoken;
	u8	remtoken[32];
	int	hasremtoken;
};

void	hp_namespace(u8 out[32]);
void	hp_secret(u8 out[32], u8 hash[64]);
void	hp_token(u8 out[32], u8 *localSecret, char *host);

int	hp_payload_encode(u8 *out, int cap, HPPayload*);
int	hp_payload_decode(u8 *in, int len, HPPayload*);

int	hp_encrypt_nonce(u8 *out, int cap, u8 *plain, int len, u8 *secret, u8 *nonce);
int	hp_encrypt(u8 *out, int cap, u8 *plain, int len, u8 *secret);
int	hp_decrypt(u8 *out, int cap, u8 *data, int len, u8 *secret);

int	hp_message_encode(u8 *out, int cap, int mode, uvlong id, u8 *payload,
		int plen, DHTAddr *peer);
int	hp_message_decode(u8 *in, int len, int *mode, uvlong *id, u8 **payload,
		int *plen, DHTAddr *peer, int *haspeer);

#endif
