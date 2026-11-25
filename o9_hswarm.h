#ifndef O9_HSWARM_H
#define O9_HSWARM_H

#include <u.h>

/* A drive reached through the hyperswarm: DHT lookup, holepunch, UDX,
 * Noise, protomux and the hypercore sync protocol.  Opaque handle. */
void*	swarm_connect(u8 *drivekey, char *err, int errlen);
int	swarm_read(void *c, char *path, u8 **data, int *len);
int	swarm_list(void *c, char *path, void (*cb)(void*,char*,int), void *ctx);
void	swarm_close(void *c);

#endif
