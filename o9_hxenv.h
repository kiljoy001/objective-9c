/* The two process primitives the wire stack needs, supplied by its host.
 *
 * The DHT, punch and UDX layers wait on a socket with alarm(2) (Plan 9 has
 * no non-blocking UDP) and the UDX transport reads the socket in a separate
 * proc that shares the connection state.  Both are legal in a plain process
 * and illegal inside a libthread program driven by rfork(2):
 *
 *   - a note handler must be installed with threadnotify, not atnotify,
 *     or the runtime's own handler (_threadnote) sees the alarm, finds no
 *     handler for that proc and calls threadexitsall;
 *   - a new proc must come from proccreate, not a bare
 *     rfork(RFPROC|RFMEM), so the new proc has a libthread Proc behind it.
 *
 * So libo9 does not call rfork/atnotify itself.  It calls hx_spawn and
 * hx_notify; the O9 runtime installs implementations built on proccreate
 * and threadnotify, and a plain program (hyperfs, o9hxseed) leaves the
 * defaults that use rfork and atnotify.  Nothing in libo9 references
 * libthread, so it still links into a plain program.
 */
typedef struct HXEnv HXEnv;

struct HXEnv {
	/* Start fn(arg) in a proc that shares this address space.  *pid may
	 * be set for postnote; it may be left 0 when the host cannot name
	 * the proc.  Returns 0 or -1. */
	int	(*spawn)(void (*fn)(void*), void *arg, uint stack, int *pid);
	/* Install f as the handler for this proc's notes ("alarm"). */
	int	(*notify)(int (*f)(void*, char*));
};

void	hx_setenv(HXEnv*);
int	hx_spawn(void (*fn)(void*), void *arg, uint stack, int *pid);
int	hx_notify(int (*f)(void*, char*));
/* Register once per proc: threadnotify(2) allocates a fresh slot on every
 * call and libthread has only NFN (33) of them, so re-registering on every
 * read silently stops working part way through a connect. */
void	hx_notify_once(int (*f)(void*, char*));
