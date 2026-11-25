#ifndef O9_SWARMPROC_H
#define O9_SWARMPROC_H

int	spawn_swarm(uchar *key, char *err, int errlen);
int	swarm_pipe_read(int fd, char *path, uchar **data, int *len);
int	swarm_pipe_list(int fd, char *path, char **out, int *outlen);
void	swarm_pipe_close(int fd);

#endif
