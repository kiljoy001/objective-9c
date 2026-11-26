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
	int r;

	if(env.notify != nil)
		r = env.notify(f);
	else
		r = atnotify(f, 1);
	if(getenv("o9hxdebug") != nil)
		fprint(2, "hx_notify pid %d %s -> %d\n", getpid(),
			env.notify != nil ? "threadnotify" : "atnotify", r);
	return r;
}

enum { MaxNoteFns = 4, MaxNotePids = 8 };

typedef struct NoteReg NoteReg;
struct NoteReg {
	int	(*f)(void*, char*);
	int	pid[MaxNotePids];
	int	n;
};

static NoteReg noteregs[MaxNoteFns];
static QLock notelk;

void
hx_notify_once(int (*f)(void*, char*))
{
	NoteReg *r, *end;
	int pid, i;

	pid = getpid();
	end = noteregs + nelem(noteregs);
	qlock(&notelk);
	for(r = noteregs; r < end; r++){
		if(r->f == f)
			break;
		if(r->f == nil){
			r->f = f;
			break;
		}
	}
	if(r < end){
		for(i = 0; i < r->n; i++)
			if(r->pid[i] == pid){
				qunlock(&notelk);
				return;
			}
		if(r->n < nelem(r->pid))
			r->pid[r->n++] = pid;
	}
	qunlock(&notelk);
	hx_notify(f);
}
