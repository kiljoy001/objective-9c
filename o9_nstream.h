#ifndef HYPER9_NOISESTREAM_H
#define HYPER9_NOISESTREAM_H

#include "o9_noise.h"
#include "o9_secretstream.h"

typedef struct NStream NStream;
struct NStream {
	Noise	noise;
	SStream	tx;
	SStream	rx;
	u8	hash[64];
	u8	txid[32];
	u8	rxid[32];
	u8	idhdr[SSHeaderLen];
	int	initiator;
	int	idsent;
	int	idrecv;
};

void	ns_namespace(u8 ns_initiator[32], u8 ns_responder[32], u8 ns_send[32]);
void	ns_streamid(u8 out[32], u8 hash[64], int initiator);

void	ns_init(NStream*, int initiator, u8 *static_seed, u8 *remote_static);
int	ns_write_handshake(NStream*, u8 *out, int *outlen);
int	ns_read_handshake(NStream*, u8 *msg, int len);
int	ns_write_id(NStream*, u8 *out, int *outlen);
int	ns_read_id(NStream*, u8 *msg, int len);
int	ns_write(NStream*, u8 *out, u8 *data, int len);
int	ns_read(NStream*, u8 *out, u8 *msg, int len, int *tag);

#endif
