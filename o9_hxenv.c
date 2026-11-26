#include <u.h>
#include <libc.h>
#include "o9_hxenv.h"

static HXEnv env;

void
hx_setenv(HXEnv *e)
{
	if(e == nil)
		memset(&env, 0, sizeof env);
	else
		env = *e;
}

/*
 * Default host: a plain process.  A proc that shares the data segment is
 * enough, and atnotify covers the whole process, which is what the alarm
 * waits in the DHT and punch code expect.
 */
int
hx_spawn(void (*fn)(void*), void *arg, uint stack, int *pid)
{
	int p;

	USED(stack);
	if(env.spawn != nil)
		return env.spawn(fn, arg, stack, pid);
	switch(p = rfork(RFPROC|RFMEM|RFNOTEG)){
	case -1:
		return -1;
	case 0:
		fn(arg);
		exits(nil);
	default:
		if(pid != nil)
			*pid = p;
		return 0;
	}
}

int
hx_notify(int (*f)(void*, char*))
{
	if(env.notify != nil)
		return env.notify(f);
	return atnotify(f, 1);
}
