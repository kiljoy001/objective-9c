#ifndef O9_HXSEEDNET_H
#define O9_HXSEEDNET_H

struct HCFeed;

int	seednet_serve(struct HCFeed **feeds, int nfeeds, int *stop,
		char *err, int errlen);

#endif
