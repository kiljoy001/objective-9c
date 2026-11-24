/*
 * randombytes for purely host-side links: the native runtime provides it
 * from o9_hypercore.c, which the host gate does not build.
 */
#include <u.h>
#include <libc.h>
void
randombytes(uchar *p, uvlong n)
{
	int fd;
	long r;

	if(p == nil)
		return;
	if((fd = open("/dev/urandom", OREAD)) < 0)
		fd = open("/dev/random", OREAD);
	if(fd < 0){
		memset(p, 0x5a, n);
		return;
	}
	for(uvlong got = 0; got < n; got += r){
		r = read(fd, p + got, n - got);
		if(r <= 0)
			break;
	}
	close(fd);
}
