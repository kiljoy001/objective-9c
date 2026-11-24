#ifndef O9_HDRIVE_H
#define O9_HDRIVE_H

#include "o9_hcwire.h"

typedef struct HXDrive HXDrive;
struct HXDrive {
	HXCore	meta;
	HXCore	blob;
};

typedef struct HXStat HXStat;
struct HXStat {
	int	isdir;
	uvlong	size;
	uvlong	mtime;
	ulong	mode;
};

void	hdv_setup(HXDrive*, PM*, u8 *key, u8 *blobkey, u8 hash[64]);
void	hdv_open(HXDrive*);
int	hdv_get(HXDrive*, char *path, u8 **data, int *len);
int	hdv_readrange(HXDrive*, char *path, uvlong off, int len, u8 *out,
		int *got);
int	hdv_stat(HXDrive*, char *path, HXStat*);
int	hdv_list(HXDrive*, char *path, void (*cb)(void*,char*,int), void*);

#endif
