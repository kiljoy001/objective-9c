#ifndef HYPER9_NOISE_H
#define HYPER9_NOISE_H

#include "tweetnacl_p9.h"

enum {
	NoiseHashLen = 64,
	NoiseKeyLen = 32,
	NoiseTagLen = 16,
};

typedef struct Noise Noise;
struct Noise {
	int	initiator;
	int	step;
	int	complete;
	u8	s_pub[32];
	u8	s_sec[64];
	u8	e_pub[32];
	u8	e_sec[64];
	u8	re[32];
	u8	rs[32];
	u8	ck[NoiseHashLen];
	u8	h[NoiseHashLen];
	u8	k[NoiseKeyLen];
	u64	nonce;
	int	hask;
	u8	tx[NoiseKeyLen];
	u8	rx[NoiseKeyLen];
	int	eseedset;
	u8	eseed[32];
};

void	noise_init(Noise*, int, u8*, u8*);
void	noise_init_ik(Noise*, int, u8*, u8*, u8*, int);
int	noise_ik_write(Noise*, u8*, int, u8*, int*);
int	noise_ik_read(Noise*, u8*, int, u8*, int, int*);
void	noise_set_ephemeral(Noise*, u8*);
int	noise_write(Noise*, u8*, int, u8*, int*);
int	noise_read(Noise*, u8*, int, u8*, int, int*);

#endif
