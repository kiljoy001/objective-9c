#ifndef O9_HYPERBEE_H
#define O9_HYPERBEE_H

#include "o9_hcwire.h"

int	hb_get(HXCore*, u8 *key, int klen, u8 **val, int *vlen);
int	hb_getv(HXCore*, u8 *key, int klen, uvlong version, u8 **val, int *vlen);
int	hb_iterate(HXCore*, int (*cb)(void*,u8*,int,u8*,int), void*);
int	hb_iterate_version(HXCore*, uvlong version,
		int (*cb)(void*,u8*,int,u8*,int), void*);
int	hb_content_feed(HXCore*, u8 out[32]);

#endif
