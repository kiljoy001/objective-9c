#ifndef O9_PUNCH_H
#define O9_PUNCH_H

#include "o9_dht.h"
#include "o9_udx9.h"

/*
 * A holepunch socket: one announced UDP port in 9front "headers"
 * mode, so every datagram can carry a different remote address and
 * all replies arrive on the same file descriptor.
 */
typedef struct Punch Punch;
struct Punch {
	int	ctl;
	int	data;
	char	dir[64];
	DHTAddr	local;
	DHTAddr	peer;
	int	haspeer;
	void	*udx;		/* attached Udx, so recv can stop on close */
};

Punch*	punch_open(char *addr, char *err, int errlen);
void	punch_close(Punch*);
void	punch_free(Punch*);
int	punch_send(Punch*, DHTAddr*, void*, int);
int	punch_recv(Punch*, DHTAddr*, void*, int, int ms);
int	punch_sameaddr(DHTAddr*, DHTAddr*);

/* Attach a UDX stream to the punched peer over this socket. */
void	punch_attach_udx(Punch*, Udx*, uint localid, uint remoteid);

#endif
