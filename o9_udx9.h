#ifndef O9_UDX9_H
#define O9_UDX9_H

#include "tweetnacl_p9.h"

enum {
	UdxData		= 0x01,
	UdxEnd		= 0x02,
	UdxSack		= 0x04,
	UdxMessage	= 0x08,
	UdxDestroy	= 0x10,
	UdxHeartbeat	= 0x20,

	UdxHeader	= 20,
	/* Node/libudx MTU is the whole IPv4 packet; our fd carries UDP payload. */
	UdxMtuBase	= 1200,
	UdxMtuMax	= 1500,
	UdxMtuStep	= 32,
	UdxMtuProbes	= 3,
	UdxIpOverhead	= 20 + 8,
	UdxPacketMax	= UdxMtuMax - UdxIpOverhead,
	UdxMaxFlight	= 32,
};

enum {
	UdxMtuBaseState	= 0,
	UdxMtuSearch	= 1,
	UdxMtuComplete	= 2,
};

typedef struct UdxPkt UdxPkt;
struct UdxPkt {
	uint	seq;
	u8	*data;
	int	len;
	int	flags;
	int	sent;
	int	acked;
	uvlong	sentms;
	uvlong	rto;
	int	probe;
	int	probe_size;
};

typedef struct UdxOoo UdxOoo;
struct UdxOoo {
	uint	seq;
	u8	*data;
	int	len;
	int	flags;
};

typedef struct UdxRaw UdxRaw;
struct UdxRaw {
	u8	data[2048];
	int	len;
};

typedef int (*UdxXfer)(void*, u8*, int);

typedef struct Udx Udx;
struct Udx {
	int	fd;
	UdxXfer	xsend;
	UdxXfer	xrecv;
	void	*xctx;
	uint	localid;
	uint	remoteid;
	uint	seq;
	uint	ack;
	uint	rwnd;
	uint	peerRwnd;
	int	mtu;		/* current whole-packet MTU */
	int	mtu_max;
	int	mtu_probe;	/* next probe size */
	int	mtu_probes;	/* attempts at this size */
	int	mtu_state;
	int	mtu_want;
	uvlong	inflightBytes;

	int	ended;
	int	remoteEnded;
	uint	remoteEndSeq;

	UdxPkt	*out;
	int	nout;
	int	cout;

	UdxOoo	*ooo;
	int	nooo;
	int	cooo;

	u8	*rbuf;
	int	rlen;
	int	rcap;

	int	rpid;
	int	rdead;
	int	closed;
	uvlong	nrx;
	uvlong	nprobe;
	int	writeEnded;
	int	endSent;
	Lock	lk;
	UdxRaw	raw[64];
	int	rawh;
	int	rawt;
	uvlong	startms;
};

int	udx_open(Udx*, char *remote, char *local, uint localid, uint remoteid,
		char *err, int errlen);
int	udx_attach(Udx*, int fd, uint localid, uint remoteid, char *err, int errlen);
void	udx_attach_io(Udx*, UdxXfer send, UdxXfer recv, void *ctx,
		uint localid, uint remoteid);
void	udx_inject(Udx*, u8 *data, int len);
int	udx_write(Udx*, u8 *data, int len);
int	udx_read(Udx*, u8 *buf, int cap, int timeoutms);
void	udx_probe(Udx*);
void	udx_tick(Udx*);
void	udx_end(Udx*);
void	udx_close(Udx*);

#endif
