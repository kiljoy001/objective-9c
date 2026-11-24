#ifndef HYPER9_SECRETSTREAM_H
#define HYPER9_SECRETSTREAM_H

#include "tweetnacl_p9.h"

enum {
	SSKeyLen = 32,
	SSHeaderLen = 24,
	SSABytes = 17,
	SSMessage = 0,
	SSPush = 1,
	SSRekey = 2,
	SSFinal = 3,
};

typedef struct SStream SStream;
struct SStream {
	u8	k[SSKeyLen];
	u8	nonce[12];	/* 4-byte counter then 8-byte inonce */
};

void	ss_init(SStream*, u8 header[SSHeaderLen], u8 key[SSKeyLen]);
int	ss_push(SStream*, u8 *out, u8 *msg, int mlen, int tag);
int	ss_pull(SStream*, u8 *msg, u8 *in, int inlen, int *tag);
void	ss_rekey(SStream*);

#endif
