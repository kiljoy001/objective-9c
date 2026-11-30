#ifndef HYPER9_PROTOMUX_H
#define HYPER9_PROTOMUX_H

#include "tweetnacl_p9.h"

enum {
	PMMaxChans = 256,
	PMProtocolLen = 64,
	PMIDLen = 32,
};

typedef struct PM PM;
typedef struct PMChan PMChan;

struct PMChan {
	PM	*pm;
	int	localid;	/* 1-based, 0 until we send an open */
	int	remoteid;	/* peer's id for this channel, 0 until paired */
	char	protocol[PMProtocolLen];
	u8	id[PMIDLen];
	int	idlen;
	void	*userdata;
	int	opened;
	int	closed;
	u8	*hs;		/* pending peer handshake */
	int	hslen;
};

/* Called when a channel finishes its open handshake.  hs/hslen is the
 * peer's handshake payload; the application may call pm_accept() for a
 * channel that arrived without a local open. */
typedef void (*PMOpen)(void *ctx, PMChan*, u8 *hs, int hslen);
typedef void (*PMMsg)(void *ctx, PMChan*, int type, u8 *buf, int len);
typedef void (*PMClose)(void *ctx, PMChan*);

struct PM {
	PMChan	chans[PMMaxChans];
	PMChan	*local[PMMaxChans];	/* localid-1 */
	PMChan	*remote[PMMaxChans];	/* remoteid-1 */
	int	nlocal;
	void	(*write)(void *ctx, u8 *buf, int len);
	void	*ctx;
	PMOpen	onopen;
	PMMsg	onmsg;
	PMClose	onclose;
};

void	pm_init(PM*, void (*write)(void*,u8*,int), void *ctx,
		PMOpen, PMMsg, PMClose);
PMChan*	pm_open(PM*, char *protocol, u8 *id, int idlen,
		u8 *hs, int hslen, void *userdata);
int	pm_accept(PMChan*, u8 *hs, int hslen);
int	pm_send(PMChan*, int type, u8 *body, int len);
PMChan*	pm_pending(PM*, u8 *id, int idlen);
void	pm_reject(PMChan*);
void	pm_close(PMChan*);
int	pm_recv(PM*, u8 *buf, int len);

#endif
