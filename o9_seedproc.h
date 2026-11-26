#ifndef O9_SEEDPROC_H
#define O9_SEEDPROC_H

int	seed_spawn(char *feeddir, char *blobdir, char *addr, char *outaddr, int outlen, int *pid);
int	seed_spawn_dht(char *feeddir, char *blobdir, char *outaddr, int outlen, int *pid);
void	seed_stop(int fd, int pid);

#endif
