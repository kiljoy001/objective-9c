#ifndef O9_HSWARM_H
#define O9_HSWARM_H

/* A drive reached through the hyperswarm: DHT lookup, holepunch, UDX,
 * Noise, protomux and the hypercore sync protocol.  Opaque handle. */
void*	swarm_connect(uchar *drivekey, char *err, int errlen);
void*	swarm_connect_enc(uchar *drivekey, uchar *enckey, char *err, int errlen);
/* A separate connection for the same key, starting at peer `first` in the
 * lookup result (wrapping).  Lets a caller hold several peers at once. */
void*	swarm_connect_at(uchar *drivekey, int first, char *err, int errlen);
void*	swarm_connect_at_enc(uchar *drivekey, uchar *enckey, int first,
		char *err, int errlen);
void*	swarm_connect_version(uchar *drivekey, uchar *enckey, uvlong version,
		char *err, int errlen);
void*	swarm_connect_at_version(uchar *drivekey, uchar *enckey, int first,
		uvlong version, char *err, int errlen);
struct HXStat;
int	swarm_read(void *c, char *path, uchar **data, int *len);
int	swarm_stat(void *c, char *path, struct HXStat *st);
char*	swarm_err(void *c);
void	swarm_stats(void *c, char *buf, int len);
void	swarm_tick(void *c);
int	swarm_pump(void *c);
void	swarm_setyield(void (*)(void*), void*);
int	swarm_range(void *c, char *path, uvlong off, int len, uchar *out, int *got);
int	swarm_list(void *c, char *path, void (*cb)(void*,char*,int), void *ctx);
void	swarm_close(void *c);

#endif
