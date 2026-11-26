#ifndef O9_SEEDLIB_H
#define O9_SEEDLIB_H

/* Serving from a class, not a program: Seed.serve/serveDrive/serveDriveNet
 * start one of these in a proc of the program itself.  The job opens the
 * feed, announces it (TCP or DHT), reports what it bound, then serves
 * until seed_stop. */
typedef struct SeedJob SeedJob;

/* addr is the announce address for a TCP seed; "dht" (or nil) for the
 * DHT.  Returns nil and fills err on failure. */
SeedJob*	seed_start(char *metadir, char *blobdir, char *addr,
			char *err, int errlen);
void		seed_stop(SeedJob*);
char*		seed_addr(SeedJob*);

#endif
