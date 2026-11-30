#ifndef O9_HDRIVE_H
#define O9_HDRIVE_H

#include "o9_hcwire.h"

typedef struct HXDrive HXDrive;
struct HXDrive {
	HXCore	meta;
	HXCore	blob;
	u8	enckey[32];
	int	enc;
	int	checkout;
	uvlong	version;
	uvlong	blobversion;
};

typedef struct HXStat HXStat;
struct HXStat {
	int	isdir;
	uvlong	size;
	uvlong	mtime;
	ulong	mode;
};

void	hdv_setup(HXDrive*, PM*, u8 *key, u8 *blobkey, u8 hash[64]);
void	hdv_setup_enc(HXDrive*, PM*, u8 *key, u8 *blobkey, u8 hash[64],
		u8 *enckey);
void	hdv_setupblob(HXDrive*, PM*, u8 *blobkey, u8 hash[64]);
void	hdv_checkout(HXDrive*, uvlong version);
void	hdv_checkoutblob(HXDrive*, uvlong blobversion);
int	hdv_blobversion(HXDrive*, uvlong *n);
void	hdv_open(HXDrive*);
int	hdv_get(HXDrive*, char *path, u8 **data, int *len);
int	hdv_readrange(HXDrive*, char *path, uvlong off, int len, u8 *out,
		int *got);
int	hdv_stat(HXDrive*, char *path, HXStat*);
int	hdv_list(HXDrive*, char *path, void (*cb)(void*,char*,int), void*);

#endif
