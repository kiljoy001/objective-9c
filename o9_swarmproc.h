#ifndef O9_SWARMPROC_H
#define O9_SWARMPROC_H

int	swarm_helper(void);
int	swarm_helper_fd(void);
int	swarm_epoch(void);
void	swarm_helper_hangup(void);
int	swarm_pipe_open(int fd, char *keyhex, char *err, int errlen);
int	swarm_pipe_read(int fd, int slot, char *path, uchar **data, int *len);
int	swarm_pipe_list(int fd, int slot, char *path, char **out, int *outlen);
int	swarm_pipe_stat(int fd, int slot, char *path, char *out, int outlen);
int	swarm_pipe_range(int fd, int slot, char *path, uvlong off, int len, uchar **data, int *got);
void	swarm_pipe_close(int fd, int slot);

#endif
