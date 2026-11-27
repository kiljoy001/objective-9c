#ifndef O9_HCLIENT_H
#define O9_HCLIENT_H

#include "o9_nstream.h"
#include "o9_protomux.h"
#include "o9_hdrive.h"

typedef struct HXHyper HXHyper;
struct HXHyper {
	NStream	ns;
	PM	pm;
	HXDrive	drive;
	int	fd;
	int	attached;
	u8	drivekey[32];
	u8	contentkey[32];
	char	err[256];
	u8	buf[262144];
	u8	msg[262144];
};

int	hcx_dial(HXHyper*, char *addr);
int	hcx_attach(HXHyper*, u8 *drivekey);
int	hcx_attach_enc(HXHyper*, u8 *drivekey, u8 *enckey);
int	hcx_attach_enc_version(HXHyper*, u8 *drivekey, u8 *enckey,
		uvlong version);
int	hcx_pump(HXHyper*);
int	hcx_read(HXHyper*, char *path, u8 **data, int *len);
int	hcx_readdir(HXHyper*, char *path, void (*cb)(void*,char*,int), void*);
void	hcx_close(HXHyper*);

#endif
