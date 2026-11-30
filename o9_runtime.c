#include <u.h>
#include <libc.h>
#include <bio.h>
#include <thread.h>
#include "o9.h"
#include "libtab.h"
#include "o9_hxenv.h"

#ifndef OAPPEND
#define OAPPEND 0x80	/* or'ed in, each write appends atomically (absent from some libc.h) */
#endif

/* tab_serialize is a real libtab export declared in tab_internal.h (the
 * header split is packaging, not a privacy boundary); we use it to write
 * an in-memory state tab to a program-chosen path on explicit flush. */
extern char *tab_serialize(Tab *t, int *outlen);
extern void o9_tab_discard(Tab *t);

static int
o9_tab_serialize_into(Tab *tab, char *out, int nout)
{
	char *buf;
	int n;

	if(out == nil || nout <= 0)
		return 0;
	out[0] = '\0';
	if(tab == nil)
		return 0;
	buf = tab_serialize(tab, &n);
	if(buf == nil)
		return 0;
	if(n >= nout)
		n = nout - 1;
	memmove(out, buf, n);
	out[n] = '\0';
	free(buf);
	return n;
}

/* 9P encoding helpers — little-endian */
#define PUT2(p, v) do{ (p)[0]=(v)&0xff; (p)[1]=((v)>>8)&0xff; }while(0)
#define PUT4(p, v) do{ (p)[0]=(v)&0xff; (p)[1]=((v)>>8)&0xff; (p)[2]=((v)>>16)&0xff; (p)[3]=((v)>>24)&0xff; }while(0)
#define GET2(p) ((u16int)(p)[0] | ((u16int)(p)[1]<<8))
#define GET4(p) ((u32int)(p)[0] | ((u32int)(p)[1]<<8) | ((u32int)(p)[2]<<16) | ((u32int)(p)[3]<<24))
#define NOFID 0xFFFFFFFFu

/*
 * o9_runtime.c -- 9front native runtime for o9 objects.
 * Supports Tiered Performance Model:
 *   Tier 1: SHM direct pointer (segattach) via /cache d:<hash>:<offset>
 *   Tier 2: CSP channel dispatch (obj9_msgSend)
 *   Tier 3: 9P network dispatch (fid aux readback)
 */

/* Atomic helpers — 9front has ainc/adec in libc, no portable fallback needed */
static long
o9_atomic_inc(long *p)
{
#ifdef __GNUC__
	return __sync_add_and_fetch(p, 1);
#else
	return ainc(p);
#endif
}

static long
o9_atomic_dec(long *p)
{
#ifdef __GNUC__
	return __sync_sub_and_fetch(p, 1);
#else
	return adec(p);
#endif
}
void o9_cache_fill(void *client, ulong hash, int is_ctrl);

typedef struct O9ProcCtx O9ProcCtx;
struct O9ProcCtx {
	char *err;
	char errbuf[192];
	void *actor_chan;
	int actor_active;
	char actor_oid[64];
	char userbuf[64];
	char *caller;
	int blessed;
	O9DataStack *dstack;
};

static O9ProcCtx*
o9_proc_ctx(void)
{
	O9ProcCtx **pp, *ctx;

	pp = (O9ProcCtx**)threaddata();
	if(pp == nil)
		pp = (O9ProcCtx**)procdata();
	if(pp == nil)
		sysfatal("o9_proc_ctx: no thread/proc context");
	if(*pp == nil){
		ctx = mallocz(sizeof(O9ProcCtx), 1);
		if(ctx == nil)
			sysfatal("o9_proc_ctx: malloc");
		*pp = ctx;
	}
	return *pp;
}

void
o9_proc_ctx_clear(void)
{
	O9ProcCtx **pp;

	pp = (O9ProcCtx**)threaddata();
	if(pp != nil && *pp != nil){
		if((*pp)->dstack != nil)
			o9_datastack_destroy((*pp)->dstack);
		free(*pp);
		*pp = nil;
	}
	pp = (O9ProcCtx**)procdata();
	if(pp != nil && *pp != nil){
		if((*pp)->dstack != nil)
			o9_datastack_destroy((*pp)->dstack);
		free(*pp);
		*pp = nil;
	}
}

/* Last-call error signal for `try`: set non-nil by a failed dispatch,
 * nil on success.  try checks it right after a call to decide whether to
 * propagate.  PER-PROC (via procdata()), NOT a global: every object is
 * its own proc (proccreate) and they run in PARALLEL on SMP 9front, so a
 * global would let two parallel actors' `try` clobber each other's error
 * signal.  The same proc context also records the current actor identity
 * so synchronous handle sends can reject same-actor deadlocks. */
void
o9_set_call_err(char *e)
{
	o9_proc_ctx()->err = e;
}

char*
o9_get_call_err(void)
{
	return o9_proc_ctx()->err;
}

/* Dispatch channel -> libthread tid.  The exit reaper needs a tid to test
 * liveness for calls whose message only carries the target channel. */
#define O9_MAX_ACTOR_TIDS 512
typedef struct O9ActorTid O9ActorTid;
struct O9ActorTid {
	void *chan;
	int tid;
};
static O9ActorTid o9_actor_tids[O9_MAX_ACTOR_TIDS];
static Lock o9_actor_tids_lock;

static void
o9_actor_tid_put(void *chan, int tid)
{
	int i, slot;

	if(chan == nil)
		return;
	slot = -1;
	lock(&o9_actor_tids_lock);
	for(i = 0; i < O9_MAX_ACTOR_TIDS; i++){
		if(o9_actor_tids[i].chan == chan){
			slot = i;
			break;
		}
		if(slot < 0 && o9_actor_tids[i].chan == nil)
			slot = i;
	}
	if(slot < 0)
		slot = 0;
	o9_actor_tids[slot].chan = chan;
	o9_actor_tids[slot].tid = tid;
	unlock(&o9_actor_tids_lock);
}

static void
o9_actor_tid_remove(void *chan)
{
	int i;

	if(chan == nil)
		return;
	lock(&o9_actor_tids_lock);
	for(i = 0; i < O9_MAX_ACTOR_TIDS; i++){
		if(o9_actor_tids[i].chan == chan){
			o9_actor_tids[i].chan = nil;
			o9_actor_tids[i].tid = 0;
			break;
		}
	}
	unlock(&o9_actor_tids_lock);
}

static int
o9_tid_for_chan(void *chan)
{
	int i, tid;

	if(chan == nil)
		return 0;
	tid = 0;
	lock(&o9_actor_tids_lock);
	for(i = 0; i < O9_MAX_ACTOR_TIDS; i++){
		if(o9_actor_tids[i].chan == chan){
			tid = o9_actor_tids[i].tid;
			break;
		}
	}
	unlock(&o9_actor_tids_lock);
	return tid;
}

void
o9_actor_enter(void *dispatch_chan, char *oid)
{
	O9ProcCtx *ctx;

	ctx = o9_proc_ctx();
	ctx->actor_chan = dispatch_chan;
	ctx->actor_active = dispatch_chan != nil;
	if(oid != nil)
		snprint(ctx->actor_oid, sizeof ctx->actor_oid, "%s", oid);
	else
		ctx->actor_oid[0] = '\0';
	o9_actor_tid_put(dispatch_chan, threadid());
}

void*
o9_actor_channel(void)
{
	return o9_proc_ctx()->actor_chan;
}

/* CSP ownership check for the generated direct-call fast path.  A method
 * body may run synchronously only on the actor that owns the object.  Every
 * other caller must use the channel path (obj9_msgSendN), which preserves
 * actor serialization.  There is no nil-channel exemption: an object without
 * a dispatch channel is not an actor and must not be reached through the
 * generated method-call path. */
/* Internal fast primitive (asm on native).  Not part of the public o9.h
 * surface: generated code is emitted against the ownership-checked wrapper
 * below, so there is no unguarded dispatch API for callers to reach. */
extern void* o9_dispatch_call(void *client, ulong hash, void *args);

static vlong o9_lat_t0;

void
o9_lat_begin(void)
{
	o9_lat_t0 = nsec();
}

vlong
o9_lat_end(void)
{
	return nsec() - o9_lat_t0;
}

void*
o9_dispatch_call_checked(void *client, ulong hash, void *args)
{
	o9_Object *obj;

	if(client == nil)
		return nil;
	obj = client;
	if(obj->dispatch_chan == nil)
		return nil;
	/* actor_active is explicit: a main thread with a stale/garbage
	 * procdata channel must not be mistaken for the owning actor. */
	if(!o9_proc_ctx()->actor_active ||
	   o9_proc_ctx()->actor_chan != obj->dispatch_chan)
		return nil;
	return o9_dispatch_call(client, hash, args);
}

void
o9_set_current_request(char *user, int blessed)
{
	O9ProcCtx *ctx;

	ctx = o9_proc_ctx();
	ctx->blessed = blessed ? 1 : 0;
	if(user == nil || user[0] == '\0'){
		ctx->caller = nil;
		ctx->userbuf[0] = '\0';
		return;
	}
	snprint(ctx->userbuf, sizeof ctx->userbuf, "%s", user);
	ctx->caller = ctx->userbuf;
}

void
o9_set_current_user(char *user)
{
	o9_set_current_request(user, 0);
}

char*
o9_current_user_c(void)
{
	O9ProcCtx *ctx;
	char *u;

	ctx = o9_proc_ctx();
	if(ctx->caller != nil && ctx->caller[0] != '\0')
		return ctx->caller;
	u = getuser();
	return u != nil ? u : "";
}

O9String*
o9_current_user(void)
{
	return o9_string_from_c(o9_current_user_c());
}

int
o9_current_user_blessed(void)
{
	return o9_proc_ctx()->blessed;
}

int
o9_current_user_is(O9String *user)
{
	char *u;
	int ok;

	if(user == nil)
		return 0;
	u = o9_string_cstr(user);
	if(u == nil)
		return 0;
	ok = strcmp(o9_current_user_c(), u) == 0;
	free(u);
	return ok;
}

int
o9_proc_dead(int pid)
{
	char path[32];
	int fd;

	if(pid <= 0)
		return 0;
	snprint(path, sizeof path, "/proc/%d/status", pid);
	fd = open(path, OREAD);
	if(fd < 0)
		return 1;
	close(fd);
	return 0;
}

#define O9_MAX_CALL_EDGES 1024

typedef struct O9CallEdge O9CallEdge;
struct O9CallEdge {
	void *caller;	/* dispatch_chan of caller actor */
	void *callee;	/* dispatch_chan of callee actor */
	char caller_oid[64];
	char callee_oid[64];
	char method[64];
};

static O9CallEdge o9_call_edges[O9_MAX_CALL_EDGES];
static int o9_ncall_edges = 0;
static Lock o9_dag_lock;

/* Path reachability check on wait-for graph. Caller must hold o9_dag_lock. */
static int
o9_path_exists_locked(void *start, void *target)
{
	void *curr;
	int i, hops, found;

	if(start == nil || target == nil)
		return 0;
	if(start == target)
		return 1;

	curr = start;
	for(hops = 0; hops < o9_ncall_edges; hops++){
		found = 0;
		for(i = 0; i < o9_ncall_edges; i++){
			if(o9_call_edges[i].caller == curr){
				curr = o9_call_edges[i].callee;
				if(curr == target)
					return 1;
				found = 1;
				break;
			}
		}
		if(!found)
			break;
	}
	return 0;
}

/*
 * Check if caller -> callee creates a cycle in the actor call graph.
 * If safe, records the edge and returns 0.
 * If cycle detected, sets werrstr and call error and returns -1.
 */
static int
o9_dag_call_begin(void *callee_chan, char *callee_oid, char *method)
{
	O9ProcCtx *ctx;
	void *caller_chan;
	char err[192];

	if(callee_chan == nil)
		return 0;
	ctx = o9_proc_ctx();
	caller_chan = ctx->actor_chan;
	if(caller_chan == nil)
		return 0;	/* non-actor callers cannot form actor cycles */

	lock(&o9_dag_lock);

	/* 1-hop: direct self-send */
	if(caller_chan == callee_chan){
		unlock(&o9_dag_lock);
		snprint(err, sizeof err,
			"sync actor call to self%s%s%s; use a direct method call",
			method != nil ? " for " : "",
			method != nil ? method : "",
			method != nil ? "()" : "");
		werrstr("%s", err);
		snprint(ctx->errbuf, sizeof ctx->errbuf, "%s", err);
		ctx->err = ctx->errbuf;
		return -1;
	}

	/* Multi-hop: check if callee already has a path to caller */
	if(o9_path_exists_locked(callee_chan, caller_chan)){
		unlock(&o9_dag_lock);
		snprint(err, sizeof err,
			"actor call cycle detected%s%s%s",
			method != nil ? " on " : "",
			method != nil ? method : "",
			method != nil ? "()" : "");
		werrstr("%s", err);
		snprint(ctx->errbuf, sizeof ctx->errbuf, "%s", err);
		ctx->err = ctx->errbuf;
		return -1;
	}

	/* Record edge */
	if(o9_ncall_edges < O9_MAX_CALL_EDGES){
		o9_call_edges[o9_ncall_edges].caller = caller_chan;
		o9_call_edges[o9_ncall_edges].callee = callee_chan;
		if(ctx->actor_oid[0] != '\0')
			snprint(o9_call_edges[o9_ncall_edges].caller_oid, sizeof o9_call_edges[o9_ncall_edges].caller_oid, "%s", ctx->actor_oid);
		else
			snprint(o9_call_edges[o9_ncall_edges].caller_oid, sizeof o9_call_edges[o9_ncall_edges].caller_oid, "%p", caller_chan);
		if(callee_oid != nil && callee_oid[0] != '\0')
			snprint(o9_call_edges[o9_ncall_edges].callee_oid, sizeof o9_call_edges[o9_ncall_edges].callee_oid, "%s", callee_oid);
		else
			snprint(o9_call_edges[o9_ncall_edges].callee_oid, sizeof o9_call_edges[o9_ncall_edges].callee_oid, "%p", callee_chan);
		if(method != nil)
			snprint(o9_call_edges[o9_ncall_edges].method, sizeof o9_call_edges[o9_ncall_edges].method, "%s", method);
		else
			o9_call_edges[o9_ncall_edges].method[0] = '\0';
		o9_ncall_edges++;
	}
	unlock(&o9_dag_lock);
	return 0;
}

static void
o9_dag_call_end(void *callee_chan)
{
	O9ProcCtx *ctx;
	void *caller_chan;
	int i;

	if(callee_chan == nil)
		return;
	ctx = o9_proc_ctx();
	caller_chan = ctx->actor_chan;
	if(caller_chan == nil)
		return;

	lock(&o9_dag_lock);
	for(i = 0; i < o9_ncall_edges; i++){
		if(o9_call_edges[i].caller == caller_chan &&
		   o9_call_edges[i].callee == callee_chan){
			o9_call_edges[i] = o9_call_edges[o9_ncall_edges - 1];
			o9_ncall_edges--;
			break;
		}
	}
	unlock(&o9_dag_lock);
}

void
o9_dag_actor_exit(void *actor_chan)
{
	int i;

	if(actor_chan == nil)
		return;
	lock(&o9_dag_lock);
	for(i = 0; i < o9_ncall_edges; ){
		if(o9_call_edges[i].caller == actor_chan ||
		   o9_call_edges[i].callee == actor_chan){
			o9_call_edges[i] = o9_call_edges[o9_ncall_edges - 1];
			o9_ncall_edges--;
		} else {
			i++;
		}
	}
	unlock(&o9_dag_lock);
	o9_actor_tid_remove(actor_chan);
}

int
o9_dag_dump(char *buf, int nbuf)
{
	char *p, *ep;
	int i;

	if(buf == nil || nbuf <= 0)
		return 0;
	p = buf;
	ep = buf + nbuf;
	lock(&o9_dag_lock);
	p = seprint(p, ep, "# caller\tcallee\tmethod\n");
	for(i = 0; i < o9_ncall_edges && p < ep; i++){
		p = seprint(p, ep, "%s\t%s\t%s\n",
			o9_call_edges[i].caller_oid,
			o9_call_edges[i].callee_oid,
			o9_call_edges[i].method);
	}
	unlock(&o9_dag_lock);
	return (int)(p - buf);
}

int
o9_dag_waiting_for(void *caller_chan, char *callee_out, int ncallee, char *method_out, int nmeth)
{
	int i, found;

	if(caller_chan == nil)
		return 0;
	found = 0;
	lock(&o9_dag_lock);
	for(i = 0; i < o9_ncall_edges; i++){
		if(o9_call_edges[i].caller == caller_chan){
			if(callee_out != nil && ncallee > 0)
				snprint(callee_out, ncallee, "%s", o9_call_edges[i].callee_oid);
			if(method_out != nil && nmeth > 0)
				snprint(method_out, nmeth, "%s", o9_call_edges[i].method);
			found = 1;
			break;
		}
	}
	unlock(&o9_dag_lock);
	return found;
}

ulong
o9_hash(char *s)
{
	ulong hash;
	int c;

	hash = 5381;
	while((c = *s++) != 0)
		hash = ((hash << 5) + hash) + c;
	return hash & 0xFFFFFFFFul;
}

/* Per-process monotonic event sequence (one origin per grid process, so
 * per-process == per-origin). Only the O9Mut actor proc emits journal events
 * in a given process, so the increment needs no lock. */
static int o9_event_seq = 0;

void
o9_append_event(const char *path, const char *origin, const char *type,
                const char *entity_kind, const char *entity_id,
                const char *detail)
{
	char line[2048];
	int fd, n;
	if(path == nil || path[0] == '\0' || origin == nil || type == nil)
		return;
	fd = open(path, OWRITE|OAPPEND);
	if(fd < 0){
		/* OAPPEND not honored by this file server (e.g. a foreign 9P
		 * export such as a drawterm host mount): open for write and seek
		 * to end instead.  Less atomic under concurrent writers than a
		 * native OAPPEND, but — unlike create() — it never truncates
		 * events already on disk. */
		fd = open(path, OWRITE);
		if(fd >= 0)
			seek(fd, 0, 2);
		else
			fd = create(path, OWRITE, 0644);	/* first emit, file absent */
	}
	if(fd < 0)
		return;
	if(detail == nil)
		detail = "";
	n = snprint(line, sizeof line, "%d\t%lld\t%s\t%s\t%s\t%s",
	            ++o9_event_seq, nsec()/1000000LL, origin, type,
	            entity_kind != nil ? entity_kind : "",
	            entity_id != nil ? entity_id : "");
	if(detail[0] != '\0' && n < (int)sizeof line - 4)
		n += snprint(line + n, sizeof line - n, "\t%s", detail);
	if(n < (int)sizeof line - 1)
		line[n++] = '\n';
	write(fd, line, n);
	close(fd);
}

long
o9_kv_int(const char *path, const char *key, long def)
{
	char buf[1024], *line, *next, *tab;
	int fd, n;
	if(path == nil || key == nil)
		return def;
	fd = open(path, OREAD);
	if(fd < 0)
		return def;
	n = read(fd, buf, sizeof buf - 1);
	close(fd);
	if(n < 0)
		return def;
	buf[n] = '\0';
	for(line = buf; line != nil && *line != '\0'; line = next){
		next = strchr(line, '\n');
		if(next != nil)
			*next++ = '\0';
		tab = strchr(line, '\t');
		if(tab == nil)
			continue;
		*tab = '\0';
		if(strcmp(line, key) == 0)
			return strtol(tab + 1, nil, 10);
	}
	return def;
}

int
o9_has_suffix(const char *name, const char *suffix)
{
	int n, s;

	if(name == nil || suffix == nil)
		return 0;
	n = strlen(name);
	s = strlen(suffix);
	if(n < s)
		return 0;
	return strcmp(name + n - s, suffix) == 0;
}

long
o9_count_dir(const char *path, int dirs_only, const char *suffix)
{
	Dir *dirs;
	int fd, n, i;
	long count;

	if(path == nil)
		return 0;
	fd = open(path, OREAD);
	if(fd < 0)
		return 0;
	dirs = nil;
	n = dirreadall(fd, &dirs);
	close(fd);
	count = 0;
	for(i = 0; i < n; i++){
		if(dirs_only && (dirs[i].mode & DMDIR) == 0)
			continue;
		if(!dirs_only && (dirs[i].mode & DMDIR) != 0)
			continue;
		if(suffix != nil && suffix[0] != '\0' && !o9_has_suffix(dirs[i].name, suffix))
			continue;
		count++;
	}
	free(dirs);
	return count;
}

char*
o9_read_file_c(const char *path, vlong *outlen, long max)
{
	Dir *st;
	char *buf;
	vlong len, off;
	int fd, want, n;

	if(outlen != nil)
		*outlen = 0;
	if(path == nil || path[0] == '\0')
		return nil;
	st = dirstat(path);
	if(st == nil)
		return nil;
	len = st->length;
	free(st);
	if(max > 0 && len > max)
		len = max;
	buf = malloc(len + 1);
	if(buf == nil)
		return nil;
	fd = open(path, OREAD);
	if(fd < 0){
		free(buf);
		return nil;
	}
	off = 0;
	while(off < len){
		want = (int)(len - off);
		if(want > 8192)
			want = 8192;
		n = read(fd, buf + off, want);
		if(n <= 0)
			break;
		off += n;
	}
	close(fd);
	buf[off] = '\0';
	if(outlen != nil)
		*outlen = off;
	return buf;
}

const char*
o9_basename_c(const char *path)
{
	const char *p, *base;

	if(path == nil)
		return "";
	base = path;
	for(p = path; *p != '\0'; p++)
		if(*p == '/')
			base = p + 1;
	return base;
}

void
o9_strip_repo_prefix(char *path, const char *repo)
{
	char *trim, *match;
	int n;

	if(path == nil || repo == nil || repo[0] == '\0')
		return;
	n = strlen(repo);
	if(strncmp(path, repo, n) == 0)
		match = path;
	else {
		match = strstr(path, repo);
		if(match == nil)
			return;
	}
	trim = match + n;
	if(*trim == '/')
		trim++;
	memmove(path, trim, strlen(trim) + 1);
}

static int
o9_split_tabs(char *line, char **fields, int max)
{
	char *p;
	int n;

	if(line == nil || fields == nil || max <= 0)
		return 0;
	n = 0;
	fields[n++] = line;
	for(p = line; *p != '\0' && n < max; p++){
		if(*p == '\t'){
			*p = '\0';
			fields[n++] = p + 1;
		}else if(*p == '\n' || *p == '\r'){
			*p = '\0';
			break;
		}
	}
	return n;
}

int
o9_journal_split(char *line, char **fields, int nfields, char **detail)
{
	char *p, *start;
	int i, n;

	if(fields != nil)
		for(i = 0; i < nfields; i++)
			fields[i] = "";
	if(detail != nil)
		*detail = "";
	if(line == nil || fields == nil || nfields <= 0)
		return 0;
	start = line;
	n = 0;
	for(p = line; *p != '\0'; p++){
		if(*p != '\t')
			continue;
		*p = '\0';
		if(n < nfields)
			fields[n] = start;
		n++;
		start = p + 1;
		if(n == nfields){
			if(detail != nil)
				*detail = start;
			return n;
		}
	}
	if(n < nfields)
		fields[n++] = start;
	if(detail != nil)
		*detail = "";
	return n;
}

int
o9_tsv_get_cols(const char *path, const char **names, char **outs, int *outsz, int nout)
{
	char buf[8192], *header, *row, *end;
	char *cols[64], *vals[64];
	int fd, n, ncols, nvals, i, j, found, len;

	if(path == nil || names == nil || outs == nil || outsz == nil || nout <= 0)
		return 0;
	for(i = 0; i < nout; i++)
		if(outs[i] != nil && outsz[i] > 0)
			outs[i][0] = '\0';
	fd = open(path, OREAD);
	if(fd < 0)
		return 0;
	n = read(fd, buf, sizeof buf - 1);
	close(fd);
	if(n <= 0)
		return 0;
	buf[n] = '\0';
	header = buf;
	row = strchr(header, '\n');
	if(row == nil)
		return 0;
	*row++ = '\0';
	end = strchr(row, '\n');
	if(end != nil)
		*end = '\0';
	end = strchr(row, '\r');
	if(end != nil)
		*end = '\0';
	ncols = o9_split_tabs(header, cols, nelem(cols));
	nvals = o9_split_tabs(row, vals, nelem(vals));
	found = 0;
	for(i = 0; i < nout; i++){
		if(names[i] == nil || outs[i] == nil || outsz[i] <= 0)
			continue;
		for(j = 0; j < ncols; j++){
			if(strcmp(cols[j], names[i]) != 0)
				continue;
			if(j >= nvals)
				break;
			len = strlen(vals[j]);
			if(len >= outsz[i])
				len = outsz[i] - 1;
			memmove(outs[i], vals[j], len);
			outs[i][len] = '\0';
			found++;
			break;
		}
	}
	return found;
}

int
o9_tsv_get_col(const char *path, const char *name, char *out, int outsz)
{
	const char *names[1];
	char *outs[1];
	int sizes[1];

	names[0] = name;
	outs[0] = out;
	sizes[0] = outsz;
	return o9_tsv_get_cols(path, names, outs, sizes, 1);
}

int
o9_equiv_ledger_lookup(const char *path, const char *source, const char *mutant, char *reason, int rsz)
{
	char *buf, *line, *next;
	char *cols[4];
	const char *mbase;
	int ncols, found;
	vlong len;

	if(reason != nil && rsz > 0)
		reason[0] = '\0';
	if(path == nil || source == nil || mutant == nil)
		return 0;
	buf = o9_read_file_c(path, &len, 1024 * 1024);
	if(buf == nil)
		return 0;
	mbase = o9_basename_c(mutant);
	found = 0;
	for(line = buf; line != nil && *line != '\0'; line = next){
		next = strchr(line, '\n');
		if(next != nil)
			*next++ = '\0';
		if(line[0] == '\0' || line[0] == '#')
			continue;
		ncols = o9_split_tabs(line, cols, nelem(cols));
		if(ncols < 3)
			continue;
		if(strcmp(cols[0], source) != 0)
			continue;
		if(strcmp(cols[1], mbase) != 0 && strcmp(cols[1], mutant) != 0)
			continue;
		if(reason != nil && rsz > 0)
			snprint(reason, rsz, "%s", cols[2]);
		found = 1;
		break;
	}
	free(buf);
	return found;
}

static int
o9_c_word_char(int c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
	       (c >= '0' && c <= '9') || c == '_';
}

static int
o9_c_token_join(int a, int b)
{
	if(o9_c_word_char(a) && o9_c_word_char(b))
		return 1;
	if((a == '.' && (b == '.' || (b >= '0' && b <= '9'))) ||
	   ((a >= '0' && a <= '9') && b == '.'))
		return 1;
	if((a == '+' && (b == '+' || b == '=')) ||
	   (a == '-' && (b == '-' || b == '=' || b == '>')) ||
	   (a == '<' && (b == '<' || b == '=' || b == ':' || b == '%')) ||
	   (a == '>' && (b == '>' || b == '=')) ||
	   (a == '=' && b == '=') || (a == '!' && b == '=') ||
	   (a == '&' && (b == '&' || b == '=')) ||
	   (a == '|' && (b == '|' || b == '=')) ||
	   (a == '*' && b == '=') || (a == '/' && (b == '=' || b == '*')) ||
	   (a == '%' && (b == '=' || b == '>' || b == ':')) ||
	   (a == '^' && b == '=') || (a == '#' && b == '#') ||
	   (a == ':' && b == '>'))
		return 1;
	if(o9_c_word_char(a) && (b == '"' || b == '\''))
		return 1;
	return 0;
}

static char*
o9_c_without_ws_comments(const char *in)
{
	char *out;
	int i, o, inquote, quote, esc, gap;

	if(in == nil)
		return nil;
	out = malloc(strlen(in) + 1);
	if(out == nil)
		return nil;
	o = 0;
	inquote = 0;
	quote = 0;
	esc = 0;
	gap = 0;
	for(i = 0; in[i] != '\0'; i++){
		if(inquote){
			out[o++] = in[i];
			if(esc)
				esc = 0;
			else if(in[i] == '\\')
				esc = 1;
			else if(in[i] == quote)
				inquote = 0;
			continue;
		}
		if(in[i] == '"' || in[i] == '\''){
		if(gap && o > 0 && o9_c_token_join(out[o-1], in[i]))
			out[o++] = ' ';
		gap = 0;
			inquote = 1;
			quote = in[i];
			out[o++] = in[i];
			continue;
		}
		if(in[i] == '/' && in[i+1] == '*'){
			gap = 1;
			i += 2;
			while(in[i] != '\0' && !(in[i] == '*' && in[i+1] == '/'))
				i++;
			if(in[i] != '\0')
				i++;
			continue;
		}
		if(in[i] == '/' && in[i+1] == '/'){
			gap = 1;
			i += 2;
			while(in[i] != '\0' && in[i] != '\n')
				i++;
			continue;
		}
		if(in[i] == ' ' || in[i] == '\t' || in[i] == '\n' ||
		   in[i] == '\r' || in[i] == '\v' || in[i] == '\f')
		{
			gap = 1;
			continue;
		}
		if(gap && o > 0 && o9_c_token_join(out[o-1], in[i]))
			out[o++] = ' ';
		gap = 0;
		out[o++] = in[i];
	}
	out[o] = '\0';
	return out;
}

int
o9_c_lexical_whitespace_equiv(const char *source_path, const char *mutant_path)
{
	char *src, *mut, *sn, *mn;
	int ok;

	src = o9_read_file_c(source_path, nil, 2 * 1024 * 1024);
	mut = o9_read_file_c(mutant_path, nil, 2 * 1024 * 1024);
	if(src == nil || mut == nil){
		free(src);
		free(mut);
		return 0;
	}
	ok = 0;
	if(strcmp(src, mut) != 0){
		sn = o9_c_without_ws_comments(src);
		mn = o9_c_without_ws_comments(mut);
		if(sn != nil && mn != nil && strcmp(sn, mn) == 0)
			ok = 1;
		free(sn);
		free(mn);
	}
	free(src);
	free(mut);
	return ok;
}

int
o9_equiv_candidate_reason(const char *source_path, const char *mutant_path, char *reason, int rsz)
{
	char *src, *mut;
	int ok;

	if(reason != nil && rsz > 0)
		reason[0] = '\0';
	src = o9_read_file_c(source_path, nil, 2 * 1024 * 1024);
	mut = o9_read_file_c(mutant_path, nil, 2 * 1024 * 1024);
	if(src == nil || mut == nil){
		free(src);
		free(mut);
		return 0;
	}
	ok = 0;
	if((strstr(src, "== nil") != nil && strstr(mut, "<= nil") != nil) ||
	   (strstr(src, "!= nil") != nil && strstr(mut, "> nil") != nil)){
		if(reason != nil && rsz > 0)
			snprint(reason, rsz, "pointer-domain comparison candidate");
		ok = 1;
	}else if((strstr(src, "= 1") != nil &&
	          (strstr(mut, "= -1") != nil || strstr(mut, "= (1+1)") != nil || strstr(mut, "= 2") != nil)) ||
	         (strstr(src, ", 1") != nil &&
	          (strstr(mut, ", -1") != nil || strstr(mut, ", (1+1)") != nil || strstr(mut, ", 2") != nil))){
		if(reason != nil && rsz > 0)
			snprint(reason, rsz, "truthy value changed to another truthy value candidate");
		ok = 1;
	}
	free(src);
	free(mut);
	return ok;
}

int
o9_ns_app_root(char *buf, int nbuf, char *app)
{
	if(buf == nil || nbuf <= 0 || app == nil || app[0] == '\0')
		return -1;
	snprint(buf, nbuf, "/mnt/o9/%s", app);
	return 0;
}

int
o9_ns_service_name(char *buf, int nbuf, char *app, char *type, char *inst)
{
	USED(type);
	USED(inst);
	if(buf == nil || nbuf <= 0 || app == nil || app[0] == '\0')
		return -1;
	snprint(buf, nbuf, "%s", app);
	return 0;
}

int
o9_ns_object_path(char *buf, int nbuf, char *root, char *inst)
{
	if(buf == nil || nbuf <= 0 || root == nil || inst == nil)
		return -1;
	if(root[0] == '\0' || inst[0] == '\0')
		return -1;
	snprint(buf, nbuf, "%s/obj/%s", root, inst);
	return 0;
}

int
o9_ns_class_path(char *buf, int nbuf, char *root, char *type)
{
	if(buf == nil || nbuf <= 0 || root == nil || type == nil)
		return -1;
	if(root[0] == '\0' || type[0] == '\0')
		return -1;
	snprint(buf, nbuf, "%s/class/%s", root, type);
	return 0;
}

int
o9_ns_ensure_dir(char *path)
{
	int fd;

	if(path == nil || path[0] == '\0')
		return -1;
	fd = open(path, OREAD);
	if(fd >= 0){
		close(fd);
		return 0;
	}
	fd = create(path, OREAD, DMDIR|0755);
	if(fd < 0)
		return -1;
	close(fd);
	return 0;
}

int
o9_ns_ensure_app(char *root)
{
	char path[256];

	if(root == nil || root[0] == '\0')
		return -1;
	if(o9_ns_ensure_dir("/mnt/o9") < 0)
		return -1;
	if(o9_ns_ensure_dir(root) < 0)
		return -1;
	snprint(path, sizeof path, "%s/obj", root);
	if(o9_ns_ensure_dir(path) < 0)
		return -1;
	snprint(path, sizeof path, "%s/class", root);
	if(o9_ns_ensure_dir(path) < 0)
		return -1;
	snprint(path, sizeof path, "%s/lib", root);
	if(o9_ns_ensure_dir(path) < 0)
		return -1;
	snprint(path, sizeof path, "%s/types", root);
	if(o9_ns_ensure_dir(path) < 0)
		return -1;
	snprint(path, sizeof path, "%s/state", root);
	if(o9_ns_ensure_dir(path) < 0)
		return -1;
	return 0;
}

struct O9ObjectStore {
	Tab *tab;
	char *path;
};

static char *o9_object_cols[] = {
	"oid",
	"typename",
	"class",
	"state",
	"value",
	"addr",
	"gen",
	"ns",
	"path",
	"dial",
	"locality",
	"owner",
	"flags",
};

static TabRow*
o9_object_find_row(O9ObjectStore *s, char *oid)
{
	TabIter *it;
	TabRow *row;

	if(s == nil || s->tab == nil || oid == nil)
		return nil;
	it = tab_search(s->tab, "oid", oid);
	if(it == nil)
		return nil;
	row = tab_iter_next(it);
	tab_iter_close(it);
	return row;
}

static TabRow*
o9_object_ensure_row(O9ObjectStore *s, char *oid)
{
	TabRow *row;

	row = o9_object_find_row(s, oid);
	if(row != nil)
		return row;
	if(s == nil || s->tab == nil || oid == nil || oid[0] == '\0')
		return nil;
	return tab_add_row(s->tab, "oid", oid);
}

static int
o9_object_set_col(O9ObjectStore *s, TabRow *row, char *col, char *val)
{
	if(s == nil || s->tab == nil || row == nil || col == nil)
		return -1;
	if(val == nil)
		val = "";
	return tab_set(s->tab, row, col, val);
}

static void
o9_object_addr_text(char *buf, int nbuf, void *addr)
{
	if(buf == nil || nbuf <= 0)
		return;
	if(addr == nil)
		buf[0] = '\0';
	else
		snprint(buf, nbuf, "0x%llux", (uvlong)(uintptr)addr);
}

static uintptr
o9_object_parse_addr(char *s)
{
	uintptr v;
	int c;

	if(s == nil)
		return 0;
	if(s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
		s += 2;
	v = 0;
	while((c = *s++) != 0){
		if(c >= '0' && c <= '9')
			c -= '0';
		else if(c >= 'a' && c <= 'f')
			c = c - 'a' + 10;
		else if(c >= 'A' && c <= 'F')
			c = c - 'A' + 10;
		else
			break;
		v = (v << 4) | c;
	}
	return v;
}

O9ObjectStore*
o9_object_store_create(char *path)
{
	O9ObjectStore *s;
	TabColSpec spec[nelem(o9_object_cols)];
	int i;

	if(path == nil || path[0] == '\0')
		return nil;
	s = mallocz(sizeof *s, 1);
	if(s == nil)
		return nil;
	s->path = strdup(path);
	if(s->path == nil){
		free(s);
		return nil;
	}
	memset(spec, 0, sizeof spec);
	for(i = 0; i < nelem(o9_object_cols); i++)
		spec[i].name = o9_object_cols[i];
	s->tab = tab_create(s->path, "o9objects", spec, nelem(spec));
	if(s->tab == nil){
		free(s->path);
		free(s);
		return nil;
	}
	return s;
}

O9ObjectStore*
o9_object_store_create_path(char *root, char *app)
{
	char path[256];

	if(root == nil || root[0] == '\0')
		return nil;
	if(app == nil || app[0] == '\0')
		app = "app";
	USED(root);
	snprint(path, sizeof path, "/dev/null/o9.%s.objects.tab", app);
	return o9_object_store_create(path);
}

void
o9_object_store_close(O9ObjectStore *s)
{
	if(s == nil)
		return;
	o9_tab_discard(s->tab);
	tab_close(s->tab);
	free(s->path);
	free(s);
}

int
o9_object_record(O9ObjectStore *s, char *oid, char *typename, char *class,
	char *state, char *value, void *addr, vlong gen, char *ns, char *path,
	char *dial, char *locality, char *owner, char *flags)
{
	TabRow *row;
	char buf[64];

	if(s == nil || oid == nil || oid[0] == '\0')
		return -1;
	row = o9_object_ensure_row(s, oid);
	if(row == nil)
		return -1;
	if(o9_object_set_col(s, row, "typename", typename) < 0 ||
	   o9_object_set_col(s, row, "class", class) < 0 ||
	   o9_object_set_col(s, row, "state", state != nil ? state : "live") < 0 ||
	   o9_object_set_col(s, row, "value", value) < 0 ||
	   o9_object_set_col(s, row, "ns", ns) < 0 ||
	   o9_object_set_col(s, row, "path", path) < 0 ||
	   o9_object_set_col(s, row, "dial", dial) < 0 ||
	   o9_object_set_col(s, row, "locality", locality != nil ? locality : "same") < 0 ||
	   o9_object_set_col(s, row, "owner", owner) < 0 ||
	   o9_object_set_col(s, row, "flags", flags) < 0)
		return -1;
	o9_object_addr_text(buf, sizeof buf, addr);
	if(o9_object_set_col(s, row, "addr", buf) < 0)
		return -1;
	snprint(buf, sizeof buf, "%lld", gen);
	if(o9_object_set_col(s, row, "gen", buf) < 0)
		return -1;
	return 0;
}

int
o9_object_register_local(O9ObjectStore *s, char *oid, char *typename,
	char *class, void *addr, char *ns, char *path)
{
	char owner[64];
	vlong gen;

	if(s == nil || oid == nil)
		return -1;
	gen = o9_object_generation(s, oid) + 1;
	snprint(owner, sizeof owner, "%ld", (long)getpid());
	return o9_object_record(s, oid, typename, class, "live", nil, addr,
		gen, ns, path, nil, "same", owner, "local");
}

int
o9_object_set_value(O9ObjectStore *s, char *oid, char *value)
{
	TabRow *row;

	row = o9_object_find_row(s, oid);
	if(row == nil)
		return -1;
	if(o9_object_set_col(s, row, "value", value) < 0)
		return -1;
	return 0;
}

/* Reap tombstone: libtab is append-only, so a reaped object marks its
 * node row state=reaped rather than deleting it (auditable history).
 * Graph views filter state=live; the object's tree dir is removed
 * separately by the facade. */
int
o9_object_set_state(O9ObjectStore *s, char *oid, char *state)
{
	TabRow *row;

	row = o9_object_find_row(s, oid);
	if(row == nil)
		return -1;
	if(o9_object_set_col(s, row, "state", state) < 0)
		return -1;
	return 0;
}

char*
o9_object_get(O9ObjectStore *s, char *oid, char *col)
{
	TabRow *row;
	const char *v;

	if(s == nil || oid == nil || col == nil)
		return nil;
	row = o9_object_find_row(s, oid);
	if(row == nil)
		return nil;
	v = tab_get(row, col);
	if(v == nil)
		return nil;
	return (char *)v;
}

int
o9_object_store_serialize(O9ObjectStore *s, char *out, int nout)
{
	if(s == nil)
		return o9_tab_serialize_into(nil, out, nout);
	return o9_tab_serialize_into(s->tab, out, nout);
}

vlong
o9_object_generation(O9ObjectStore *s, char *oid)
{
	char *v;

	v = o9_object_get(s, oid, "gen");
	if(v == nil || v[0] == '\0')
		return 0;
	return strtoll(v, nil, 0);
}

void*
o9_object_addr(O9ObjectStore *s, char *oid, vlong gen)
{
	char *v;

	if(gen != 0 && o9_object_generation(s, oid) != gen)
		return nil;
	v = o9_object_get(s, oid, "addr");
	if(v == nil || v[0] == '\0')
		return nil;
	return (void*)o9_object_parse_addr(v);
}

/* Registry actor — the intra-program bus hub (docs/ARCHITECTURE.md).
 * One proc per app process owns the live handle table: single-writer by
 * construction, no locks. Handles are CSP values; the object store is the
 * private runtime view. Public access goes through the app facade. */

enum { O9RegRegister, O9RegLookup, O9RegUnregister };

typedef struct O9RegReq O9RegReq;
struct O9RegReq {
	int op;
	O9Handle h;
	O9Handle result;
	int ok;
	Channel *replyc;	/* carries O9Handle* into caller storage, or nil */
};

static Channel *o9_regchan;
static O9Handle o9_reg_tab[256];
static int o9_reg_n;

static void
o9_registry_proc(void *v)
{
	O9RegReq *r;
	O9Handle *found, *freep;
	vlong oldgen;
	int i;

	USED(v);
	for(;;){
		r = recvp(o9_regchan);
		if(r == nil)
			continue;
		found = nil;
		freep = nil;
		for(i = 0; i < o9_reg_n; i++)
			if(strcmp(o9_reg_tab[i].oid, r->h.oid) == 0){
				found = &o9_reg_tab[i];
				break;
			}else if(freep == nil && o9_reg_tab[i].chan == nil)
				freep = &o9_reg_tab[i];
		switch(r->op){
		case O9RegRegister:
			if(found == nil && o9_reg_n < nelem(o9_reg_tab))
				found = &o9_reg_tab[o9_reg_n++];
			else if(found == nil)
				found = freep;
			if(found != nil){
				oldgen = found->gen;
				*found = r->h;
				found->gen = oldgen + 1;
				r->result = *found;
				r->ok = 1;
			}
			break;
		case O9RegLookup:
			if(found != nil && found->chan != nil){
				r->result = *found;
				r->ok = 1;
			}
			break;
		case O9RegUnregister:
			if(found != nil){
				found->class[0] = '\0';
				found->chan = nil;
				found->addr = nil;
				found = nil;
			}
			break;
		}
		sendp(r->replyc, r->ok ? &r->result : nil);
	}
}

/*
 * The wire stack needs a proc and a note handler.  Inside the runtime both
 * must go through libthread (proccreate, threadnotify): a bare rfork proc
 * has no libthread Proc behind it, and an alarm note the library did not
 * register for ends up in _threadnote, which finds no handler and calls
 * threadexitsall.
 */
typedef struct HXSpawn HXSpawn;
struct HXSpawn {
	void	(*fn)(void*);
	void	*arg;
	int	pid;
};

static void
hxspawnproc(void *v)
{
	HXSpawn *j;
	void (*fn)(void*);
	void *arg;

	j = v;
	fn = j->fn;
	arg = j->arg;
	j->pid = getpid();
	fn(arg);
	threadexits(nil);
}

static int
hxrt_spawn(void (*fn)(void*), void *arg, uint stack, int *pid)
{
	HXSpawn *j;
	int i;

	j = mallocz(sizeof *j, 1);
	if(j == nil)
		return -1;
	j->fn = fn;
	j->arg = arg;
	if(proccreate(hxspawnproc, j, stack) < 0){
		free(j);
		return -1;
	}
	/* The child copies fn/arg before it publishes its pid, so once the
	 * pid is visible this struct can go. */
	for(i = 0; i < 500 && j->pid == 0; i++)
		sleep(1);
	if(pid != nil)
		*pid = j->pid;
	free(j);
	return 0;
}

static int
hxrt_notify(int (*f)(void*, char*))
{
	/*
	 * plan9port declares threadnotify as returning void while 9front
	 * returns whether it found a slot.  The value is advisory here --
	 * hx_notify_once caps how often a (function, proc) pair registers --
	 * so call it the same way on both and report success.
	 */
	threadnotify(f, 1);
	return 1;
}

int
o9_registry_start(void)
{
	static HXEnv hxenv = { hxrt_spawn, hxrt_notify };

	hx_setenv(&hxenv);
	if(o9_regchan != nil)
		return 0;
	o9_regchan = chancreate(sizeof(void*), 16);
	if(o9_regchan == nil)
		return -1;
	proccreate(o9_registry_proc, nil, 32768);
	return 0;
}

static O9Handle*
o9_registry_rpc(int op, O9Handle *h)
{
	O9RegReq r;
	O9Handle *res;

	if(o9_regchan == nil)
		return nil;
	memset(&r, 0, sizeof r);
	r.op = op;
	if(h != nil)
		r.h = *h;
	r.replyc = chancreate(sizeof(void*), 1);
	sendp(o9_regchan, &r);
	res = recvp(r.replyc);
	chanfree(r.replyc);
	return res;
}

int
o9_registry_register(char *oid, char *class, void *chan, void *addr)
{
	O9Handle h;

	if(oid == nil || oid[0] == '\0')
		return -1;
	memset(&h, 0, sizeof h);
	strncpy(h.oid, oid, sizeof h.oid - 1);
	if(class != nil)
		strncpy(h.class, class, sizeof h.class - 1);
	h.chan = chan;
	h.addr = addr;
	return o9_registry_rpc(O9RegRegister, &h) != nil ? 0 : -1;
}

int
o9_registry_lookup(char *oid, O9Handle *out)
{
	O9Handle q, *res;

	if(oid == nil || out == nil)
		return -1;
	memset(&q, 0, sizeof q);
	strncpy(q.oid, oid, sizeof q.oid - 1);
	res = o9_registry_rpc(O9RegLookup, &q);
	if(res == nil)
		return -1;
	*out = *res;
	return 0;
}

int
o9_registry_unregister(char *oid)
{
	O9Handle q;

	if(oid == nil)
		return -1;
	memset(&q, 0, sizeof q);
	strncpy(q.oid, oid, sizeof q.oid - 1);
	o9_registry_rpc(O9RegUnregister, &q);
	return 0;
}

vlong
o9_registry_get_gen(char *oid)
{
	O9Handle h;

	if(oid == nil || o9_registry_lookup(oid, &h) < 0)
		return 0;
	return h.gen;
}

/* lookup(oid) builtin: resolve a handle through the rings — registry
 * first (in-process fast form), /srv client init as fallback. */
int
o9_lookup_client(void *client, O9String *oid, int size)
{
	o9_Object *obj = client;
	O9Handle h;
	char *name;

	if(client == nil || oid == nil || size < sizeof(o9_Object))
		return -1;
	name = o9_string_cstr(oid);
	if(name == nil)
		return -1;
	if(o9_registry_lookup(name, &h) == 0){
		memset(client, 0, size);
		obj->dispatch_chan = h.chan;
		obj->shm_base = h.addr;
		obj->distance = -1;
		obj->fd = -1;
		strncpy(obj->srvname, name, sizeof obj->srvname - 1);
		strncpy(obj->oid, name, sizeof obj->oid - 1);
		obj->gen = h.gen;
		free(name);
		return 0;
	}
	if(o9_init_client(client, name, size) < 0){
		free(name);
		return -1;
	}
	free(name);
	return 0;
}

/* Namespace recipe: assembly as data.  Every mount/bind the process
 * performs is mirrored as a line in <root>/state/<app>.namespace so any
 * tool can inspect or replay the composition. */
void
o9_ns_recipe(char *root, char *app, char *line)
{
	char path[256];
	int fd;

	if(root == nil || root[0] == '\0' || line == nil)
		return;
	if(app == nil || app[0] == '\0')
		app = "app";
	snprint(path, sizeof path, "%s/state", root);
	o9_ns_ensure_dir(path);
	snprint(path, sizeof path, "%s/state/%s.namespace", root, app);
	fd = open(path, OWRITE);
	if(fd < 0)
		fd = create(path, OWRITE, 0644);
	else
		seek(fd, 0, 2);
	if(fd < 0)
		return;
	fprint(fd, "%s\n", line);
	close(fd);
}

/* Bind a served instance subtree into <root>/obj/<inst>; failures are
 * non-fatal (the recipe still records the intent). */
int
o9_ns_bind_obj(char *mount, char *root, char *inst)
{
	char src[256], dst[256];

	if(mount == nil || root == nil || inst == nil)
		return -1;
	/* The view controller runs while a 9P request waits for its reply.
	 * Binding a subtree served by that same 9P server here would deadlock.
	 * Object-directory binding is optional; the actor remains reachable
	 * through its direct handle and the application service. */
	if(o9_view_dispatch_busy())
		return -1;
	snprint(src, sizeof src, "%s/%s", mount, inst);
	snprint(dst, sizeof dst, "%s/obj/%s", root, inst);
	if(o9_ns_ensure_dir(dst) < 0)
		return -1;
	return bind(src, dst, MREPL);
}

/* O9String / Text / Fs / IO builtins.  Source-level `string` lowers to
 * O9String*.  The payload is immutable and length-carrying; data is also
 * NUL-terminated so Plan 9 C APIs can be called through explicit helpers. */

O9String*
o9_string_new(char *data, vlong len)
{
	O9String *s;
	ulong cap;

	if(len < 0)
		len = data != nil ? strlen(data) : 0;
	if((uvlong)len > (uvlong)~0UL - 1)
		return nil;
	/* Reuse allocator size classes as growing text snapshots are replaced.
	 * Exact-size allocations strand every former transcript length. */
	cap = 32;
	while(cap <= (ulong)len){
		if(cap > ~0UL / 2){
			cap = (ulong)len + 1;
			break;
		}
		cap *= 2;
	}
	s = mallocz(sizeof *s, 1);
	if(s == nil)
		return nil;
	s->data = malloc(cap);
	if(s->data == nil){
		free(s);
		return nil;
	}
	if(data != nil && len > 0)
		memmove(s->data, data, len);
	s->data[len] = '\0';
	s->len = len;
	s->ref = 1;
	return s;
}

typedef struct O9Literal O9Literal;
struct O9Literal {
	O9String value;
	O9Literal *next;
};

static Lock o9_literal_lock;
static O9Literal *o9_literals[256];

O9String*
o9_string_literal(char *data, vlong len)
{
	O9Literal *lit;
	ulong hash;
	vlong i;

	if(data == nil || len < 0)
		return nil;
	hash = 2166136261UL;
	for(i = 0; i < len; i++)
		hash = (hash ^ (uchar)data[i]) * 16777619UL;
	hash &= nelem(o9_literals) - 1;
	lock(&o9_literal_lock);
	for(lit = o9_literals[hash]; lit != nil; lit = lit->next)
		if(lit->value.len == len && memcmp(lit->value.data, data, len) == 0){
			unlock(&o9_literal_lock);
			return &lit->value;
		}
	lit = mallocz(sizeof *lit, 1);
	if(lit != nil){
		lit->value.data = data;
		lit->value.len = len;
		lit->value.ref = -1;
		lit->next = o9_literals[hash];
		o9_literals[hash] = lit;
	}
	unlock(&o9_literal_lock);
	return lit != nil ? &lit->value : nil;
}

O9String*
o9_string_from_c(char *s)
{
	return o9_string_new(s, s != nil ? strlen(s) : 0);
}

O9String*
o9_string_take(char *s)
{
	O9String *os;

	if(s == nil)
		return nil;
	os = mallocz(sizeof *os, 1);
	if(os == nil){
		free(s);
		return nil;
	}
	os->data = s;
	os->len = strlen(s);
	os->ref = 1;
	return os;
}

O9String*
o9_string_retain(O9String *s)
{
	if(s != nil && s->ref >= 0)
		o9_atomic_inc(&s->ref);
	return s;
}

void
o9_string_release(O9String *s)
{
	if(s == nil || s->ref < 0)
		return;
	if(o9_atomic_dec(&s->ref) == 0){
		free(s->data);
		free(s);
	}
}

char*
o9_string_data(O9String *s)
{
	return s != nil && s->data != nil ? s->data : "";
}

vlong
o9_string_len(O9String *s)
{
	return s != nil ? s->len : 0;
}

char*
o9_string_cstr(O9String *s)
{
	char *p;
	vlong n;

	n = o9_string_len(s);
	p = malloc(n + 1);
	if(p == nil)
		return nil;
	if(n > 0)
		memmove(p, o9_string_data(s), n);
	p[n] = '\0';
	return p;
}

vlong
o9_str_len(O9String *s)
{
	return o9_string_len(s);
}

vlong
o9_str_cmp(O9String *a, O9String *b)
{
	char *ap, *bp;
	vlong an, bn, n;
	int c;

	ap = o9_string_data(a);
	bp = o9_string_data(b);
	an = o9_string_len(a);
	bn = o9_string_len(b);
	n = an < bn ? an : bn;
	c = n > 0 ? memcmp(ap, bp, n) : 0;
	if(c < 0)
		return -1;
	if(c > 0)
		return 1;
	if(an < bn)
		return -1;
	if(an > bn)
		return 1;
	return 0;
}

O9String*
o9_str_cat(O9String *a, O9String *b)
{
	O9String *out;
	vlong an, bn;

	an = o9_string_len(a);
	bn = o9_string_len(b);
	out = o9_string_new(nil, an + bn);
	if(out == nil)
		return nil;
	if(an > 0)
		memmove(out->data, o9_string_data(a), an);
	if(bn > 0)
		memmove(out->data + an, o9_string_data(b), bn);
	out->data[an + bn] = '\0';
	return out;
}

O9String*
o9_str_chr(vlong c)
{
	char buf[4];
	int n;

	if(c < 0 || c > 0x10FFFF)
		c = 0xFFFD;	/* replacement character */
	if(c < 0x80){
		buf[0] = (char)c;
		n = 1;
	}else if(c < 0x800){
		buf[0] = (char)(0xC0 | (c >> 6));
		buf[1] = (char)(0x80 | (c & 0x3F));
		n = 2;
	}else if(c < 0x10000){
		buf[0] = (char)(0xE0 | (c >> 12));
		buf[1] = (char)(0x80 | ((c >> 6) & 0x3F));
		buf[2] = (char)(0x80 | (c & 0x3F));
		n = 3;
	}else{
		buf[0] = (char)(0xF0 | (c >> 18));
		buf[1] = (char)(0x80 | ((c >> 12) & 0x3F));
		buf[2] = (char)(0x80 | ((c >> 6) & 0x3F));
		buf[3] = (char)(0x80 | (c & 0x3F));
		n = 4;
	}
	return o9_string_new(buf, n);
}

vlong
o9_string_indexof(O9String *s, O9String *needle)
{
	char *sp, *np;
	vlong sn, nn, i;

	sp = o9_string_data(s);
	np = o9_string_data(needle);
	sn = o9_string_len(s);
	nn = o9_string_len(needle);
	if(nn == 0)
		return 0;
	if(nn > sn)
		return -1;
	for(i = 0; i <= sn - nn; i++)
		if(memcmp(sp + i, np, nn) == 0)
			return i;
	return -1;
}

vlong
o9_string_startswith(O9String *s, O9String *prefix)
{
	vlong sn, pn;

	sn = o9_string_len(s);
	pn = o9_string_len(prefix);
	return pn <= sn && memcmp(o9_string_data(s), o9_string_data(prefix), pn) == 0;
}

vlong
o9_string_endswith(O9String *s, O9String *suffix)
{
	vlong sn, xn;

	sn = o9_string_len(s);
	xn = o9_string_len(suffix);
	return xn <= sn && memcmp(o9_string_data(s) + sn - xn, o9_string_data(suffix), xn) == 0;
}

O9String*
o9_string_slice(O9String *s, vlong start, vlong count)
{
	vlong n;

	n = o9_string_len(s);
	if(start < 0)
		start = 0;
	if(start > n)
		start = n;
	if(count < 0)
		count = 0;
	if(start + count > n)
		count = n - start;
	return o9_string_new(o9_string_data(s) + start, count);
}

O9String*
o9_string_trim(O9String *s)
{
	char *p;
	vlong a, b;

	p = o9_string_data(s);
	a = 0;
	b = o9_string_len(s);
	while(a < b && (p[a] == ' ' || p[a] == '\t' || p[a] == '\n' || p[a] == '\r'))
		a++;
	while(b > a && (p[b-1] == ' ' || p[b-1] == '\t' || p[b-1] == '\n' || p[b-1] == '\r'))
		b--;
	return o9_string_new(p + a, b - a);
}

O9String*
o9_string_lower(O9String *s)
{
	O9String *out;
	char *p;
	vlong i, n;

	n = o9_string_len(s);
	p = o9_string_data(s);
	out = o9_string_new(nil, n);
	if(out == nil)
		return nil;
	for(i = 0; i < n; i++)
		out->data[i] = p[i] >= 'A' && p[i] <= 'Z' ? p[i] + ('a' - 'A') : p[i];
	out->data[n] = '\0';
	return out;
}

O9String*
o9_string_upper(O9String *s)
{
	O9String *out;
	char *p;
	vlong i, n;

	n = o9_string_len(s);
	p = o9_string_data(s);
	out = o9_string_new(nil, n);
	if(out == nil)
		return nil;
	for(i = 0; i < n; i++)
		out->data[i] = p[i] >= 'a' && p[i] <= 'z' ? p[i] - ('a' - 'A') : p[i];
	out->data[n] = '\0';
	return out;
}

O9String*
o9_readfile(O9String *path)
{
	int fd;
	long n, total, cap;
	char *buf, *nb, *p;
	O9String *contents;

	if(path == nil)
		return nil;
	p = o9_string_cstr(path);
	if(p == nil)
		return nil;
	fd = open(p, OREAD);
	free(p);
	if(fd < 0)
		return nil;
	cap = 8192;
	total = 0;
	buf = malloc(cap);
	if(buf == nil){
		close(fd);
		return nil;
	}
	while((n = read(fd, buf + total, cap - total - 1)) > 0){
		total += n;
		if(total + 1 >= cap){
			cap *= 2;
			nb = realloc(buf, cap);
			if(nb == nil)
				break;
			buf = nb;
		}
	}
	close(fd);
	/* Strings carry a length; file contents may contain zero bytes. */
	contents = o9_string_new(buf, total);
	free(buf);
	return contents;
}

vlong
o9_writefile(O9String *path, O9String *s)
{
	int fd;
	char *p;
	vlong n;

	if(path == nil || s == nil)
		return -1;
	p = o9_string_cstr(path);
	if(p == nil)
		return -1;
	fd = create(p, OWRITE, 0644);
	free(p);
	if(fd < 0)
		return -1;
	n = o9_string_len(s);
	if(write(fd, o9_string_data(s), n) != n){
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}

vlong
o9_appendfile(O9String *path, O9String *s)
{
	int fd;
	char *p;
	vlong n;

	if(path == nil || s == nil)
		return -1;
	p = o9_string_cstr(path);
	if(p == nil)
		return -1;
	fd = open(p, OWRITE);
	if(fd < 0)
		fd = create(p, OWRITE, 0644);
	free(p);
	if(fd < 0)
		return -1;
	if(seek(fd, 0, 2) < 0){
		close(fd);
		return -1;
	}
	n = o9_string_len(s);
	if(write(fd, o9_string_data(s), n) != n){
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}

vlong
o9_fileexists(O9String *path)
{
	char *p;
	Dir *d;
	int ok;

	if(path == nil)
		return 0;
	p = o9_string_cstr(path);
	if(p == nil)
		return 0;
	d = dirstat(p);
	ok = d != nil;
	free(d);
	free(p);
	return ok;
}

vlong
o9_filesize(O9String *path)
{
	char *p;
	Dir *d;
	vlong n;

	if(path == nil)
		return -1;
	p = o9_string_cstr(path);
	if(p == nil)
		return -1;
	d = dirstat(p);
	n = d != nil ? d->length : -1;
	free(d);
	free(p);
	return n;
}

vlong
o9_isdir(O9String *path)
{
	char *p;
	Dir *d;
	int ok;

	if(path == nil)
		return 0;
	p = o9_string_cstr(path);
	if(p == nil)
		return 0;
	d = dirstat(p);
	ok = d != nil && (d->mode & DMDIR) != 0;
	free(d);
	free(p);
	return ok;
}

vlong
o9_mkdir(O9String *path)
{
	char *p;
	Dir *d;
	int fd, ok;

	if(path == nil)
		return -1;
	p = o9_string_cstr(path);
	if(p == nil)
		return -1;
	d = dirstat(p);
	if(d != nil){
		ok = (d->mode & DMDIR) != 0 ? 0 : -1;
		free(d);
		free(p);
		return ok;
	}
	fd = create(p, OREAD, DMDIR|0755);
	free(p);
	if(fd < 0)
		return -1;
	close(fd);
	return 0;
}

vlong
o9_removefile(O9String *path)
{
	char *p;
	int r;

	if(path == nil)
		return -1;
	p = o9_string_cstr(path);
	if(p == nil)
		return -1;
	r = remove(p);
	free(p);
	return r;
}

O9String*
o9_getenv(O9String *name)
{
	char *n, *v;
	O9String *out;

	out = o9_string_from_c("");
	if(name == nil)
		return out;
	n = o9_string_cstr(name);
	if(n == nil)
		return out;
	v = getenv(n);
	if(v != nil){
		out = o9_string_from_c(v);
		free(v);
	}
	free(n);
	return out;
}

vlong
o9_setenv(O9String *name, O9String *value)
{
	char *n, *v;
	int r;

	if(name == nil || value == nil)
		return -1;
	n = o9_string_cstr(name);
	v = o9_string_cstr(value);
	r = -1;
	if(n != nil && v != nil && n[0] != '\0' && strchr(n, '/') == nil)
		r = putenv(n, v);
	free(n);
	free(v);
	return r;
}

vlong
o9_unsetenv(O9String *name)
{
	char *n;
	char path[256];
	int r;

	if(name == nil)
		return -1;
	n = o9_string_cstr(name);
	r = -1;
	if(n != nil && n[0] != '\0' && strchr(n, '/') == nil){
		snprint(path, sizeof path, "/env/%s", n);
		r = remove(path);
		if(r < 0)
			r = putenv(n, "");	/* host fallback */
	}
	free(n);
	return r;
}

vlong
o9_getpid(void)
{
	return getpid();
}

O9String*
o9_getuser(void)
{
	char *u;

	u = getuser();
	return o9_string_from_c(u != nil ? u : "");
}

O9String*
o9_cwd(void)
{
	char buf[512];

	if(getwd(buf, sizeof buf) == nil)
		buf[0] = '\0';
	return o9_string_from_c(buf);
}

vlong
o9_chdir(O9String *path)
{
	char *p;
	int r;

	if(path == nil)
		return -1;
	p = o9_string_cstr(path);
	if(p == nil)
		return -1;
	r = chdir(p);
	free(p);
	return r;
}

O9String*
o9_intstr(vlong n)
{
	char *s;

	s = smprint("%lld", n);
	if(s == nil)
		return o9_string_from_c("");
	return o9_string_take(s);
}

vlong
o9_intvalue(O9String *s, vlong def)
{
	char *p, *end;
	vlong n;

	if(s == nil)
		return def;
	p = o9_string_cstr(s);
	if(p == nil)
		return def;
	n = strtoll(p, &end, 0);
	if(end == p || *end != '\0')
		n = def;
	free(p);
	return n;
}

void
o9_sleepms(vlong ms)
{
	while(ms > 0){
		int chunk;

		chunk = ms > 1000000000 ? 1000000000 : (int)ms;
		sleep(chunk);
		ms -= chunk;
	}
}

/* ---- Small synchronization primitives ---------------------------------
 * The o9 stdlib exposes Mutex/WaitGroup/Semaphore objects.  The objects are
 * thin handles over the kernel/libthread primitives rather than actors, so a
 * blocked lock or wait does not block the owning object's dispatch loop.
 */
typedef struct O9SyncMutex O9SyncMutex;
struct O9SyncMutex {
	QLock l;
};

typedef struct O9SyncWG O9SyncWG;
struct O9SyncWG {
	QLock l;
	Rendez r;
	int n;
};

typedef struct O9SyncSem O9SyncSem;
struct O9SyncSem {
	QLock l;
	Rendez r;
	int n;
};

vlong
o9_sync_mutex_new(void)
{
	O9SyncMutex *m;

	m = mallocz(sizeof *m, 1);
	return (vlong)(uintptr)m;
}

vlong
o9_sync_mutex_lock(vlong h)
{
	O9SyncMutex *m;

	m = (O9SyncMutex*)(uintptr)h;
	if(m != nil)
		qlock(&m->l);
	return 0;
}

vlong
o9_sync_mutex_unlock(vlong h)
{
	O9SyncMutex *m;

	m = (O9SyncMutex*)(uintptr)h;
	if(m != nil)
		qunlock(&m->l);
	return 0;
}

vlong
o9_sync_mutex_free(vlong h)
{
	O9SyncMutex *m;

	m = (O9SyncMutex*)(uintptr)h;
	free(m);
	return 0;
}

vlong
o9_sync_wg_new(void)
{
	O9SyncWG *w;

	w = mallocz(sizeof *w, 1);
	if(w != nil)
		w->r.l = &w->l;
	return (vlong)(uintptr)w;
}

vlong
o9_sync_wg_add(vlong h, vlong delta)
{
	O9SyncWG *w;

	w = (O9SyncWG*)(uintptr)h;
	if(w == nil)
		return -1;
	qlock(&w->l);
	w->n += delta;
	if(w->n <= 0)
		rwakeup(&w->r);
	qunlock(&w->l);
	return 0;
}

vlong
o9_sync_wg_done(vlong h)
{
	return o9_sync_wg_add(h, -1);
}

vlong
o9_sync_wg_wait(vlong h)
{
	O9SyncWG *w;

	w = (O9SyncWG*)(uintptr)h;
	if(w == nil)
		return -1;
	qlock(&w->l);
	while(w->n > 0)
		rsleep(&w->r);
	qunlock(&w->l);
	return 0;
}

vlong
o9_sync_wg_free(vlong h)
{
	O9SyncWG *w;

	w = (O9SyncWG*)(uintptr)h;
	free(w);
	return 0;
}

vlong
o9_sync_sem_new(vlong count)
{
	O9SyncSem *s;

	s = mallocz(sizeof *s, 1);
	if(s != nil){
		s->n = count > 0 ? count : 0;
		s->r.l = &s->l;
	}
	return (vlong)(uintptr)s;
}

vlong
o9_sync_sem_acquire(vlong h)
{
	O9SyncSem *s;

	s = (O9SyncSem*)(uintptr)h;
	if(s == nil)
		return -1;
	qlock(&s->l);
	while(s->n <= 0)
		rsleep(&s->r);
	s->n--;
	qunlock(&s->l);
	return 0;
}

vlong
o9_sync_sem_release(vlong h)
{
	O9SyncSem *s;

	s = (O9SyncSem*)(uintptr)h;
	if(s == nil)
		return -1;
	qlock(&s->l);
	s->n++;
	rwakeup(&s->r);
	qunlock(&s->l);
	return 0;
}

vlong
o9_sync_sem_free(vlong h)
{
	O9SyncSem *s;

	s = (O9SyncSem*)(uintptr)h;
	free(s);
	return 0;
}

O9String*
o9_readline(void)
{
	char buf[4096];
	int i, n;
	char c;

	i = 0;
	while(i < sizeof buf - 1){
		n = read(0, &c, 1);
		if(n <= 0){
			if(i == 0)
				return nil;
			break;
		}
		if(c == '\n')
			break;
		buf[i++] = c;
	}
	buf[i] = '\0';
	return o9_string_new(buf, i);
}

static int o9_argc;
static char **o9_argv;

void
o9_process_set_args(int argc, char **argv)
{
	int i;

	if(o9_argv != nil){
		for(i = 0; i < o9_argc; i++)
			free(o9_argv[i]);
		free(o9_argv);
		o9_argv = nil;
		o9_argc = 0;
	}
	if(argc <= 0 || argv == nil)
		return;
	o9_argv = malloc(argc * sizeof(char*));
	if(o9_argv == nil)
		return;
	for(i = 0; i < argc; i++)
		o9_argv[i] = argv[i] != nil ? strdup(argv[i]) : strdup("");
	o9_argc = argc;
}

vlong
o9_process_argc(void)
{
	return o9_argc;
}

O9String*
o9_process_arg(vlong index)
{
	if(index < 0 || index >= o9_argc || o9_argv == nil)
		return o9_string_new("", 0);
	return o9_string_from_c(o9_argv[index]);
}

/* Block the calling thread forever, yielding the CPU, so a posted 9P
 * server keeps serving.  Unlike `while(true){}` (which spins and starves
 * the server proc under the cooperative thread scheduler), this receives
 * on a channel that never fires — zero CPU, fully yielded. */
void
o9_serve(void)
{
	Channel *idle;
	void *v;

	idle = chancreate(sizeof(void*), 0);
	if(idle == nil){
		/* fall back to a yielding sleep loop if alloc fails */
		for(;;)
			sleep(1000);
	}
	for(;;)
		v = recvp(idle);	/* never returns; keeps the server alive */
	USED(v);
}

/* Method table backed by an in-memory libtab — the dispatch source of truth.
 *
 * One store per process: every generated class server registers its methods
 * (including flattened inherited ones) at startup.  Identity columns are
 * stable enough to expose as read-only status data; thunk addresses are
 * in-process cache hints guarded by gen == getpid(). */

struct O9MethodStore {
	Tab *tab;
	char *path;
};

static O9MethodStore *o9_methods;

static char *o9_method_cols[] = {
	"key",
	"class",
	"method",
	"sel",
	"argc",
	"ret",
	"sig",
	"addr",
	"gen",
};

O9MethodStore*
o9_method_store(void)
{
	return o9_methods;
}

int
o9_method_store_init(char *root, char *app)
{
	O9MethodStore *s;
	TabColSpec spec[nelem(o9_method_cols)];
	char path[256];
	int i;

	if(o9_methods != nil)
		return 0;
	if(root == nil || root[0] == '\0')
		return -1;
	if(app == nil || app[0] == '\0')
		app = "app";
	USED(root);
	snprint(path, sizeof path, "/dev/null/o9.%s.methods.tab", app);

	s = mallocz(sizeof *s, 1);
	if(s == nil)
		return -1;
	s->path = strdup(path);
	if(s->path == nil){
		free(s);
		return -1;
	}
	memset(spec, 0, sizeof spec);
	for(i = 0; i < nelem(o9_method_cols); i++)
		spec[i].name = o9_method_cols[i];
	s->tab = tab_create(s->path, "o9methods", spec, nelem(spec));
	if(s->tab == nil){
		free(s->path);
		free(s);
		return -1;
	}
	o9_methods = s;
	return 0;
}

void
o9_method_store_close(void)
{
	if(o9_methods == nil)
		return;
	o9_tab_discard(o9_methods->tab);
	tab_close(o9_methods->tab);
	free(o9_methods->path);
	free(o9_methods);
	o9_methods = nil;
}

static TabRow*
o9_method_row(char *class, ulong sel)
{
	TabIter *it;
	TabRow *row;
	char key[160];

	if(o9_methods == nil || o9_methods->tab == nil || class == nil)
		return nil;
	snprint(key, sizeof key, "%s/0x%lux", class, sel);
	it = tab_search(o9_methods->tab, "key", key);
	if(it == nil)
		return nil;
	row = tab_iter_next(it);
	tab_iter_close(it);
	return row;
}

int
o9_method_register(char *class, char *method, ulong sel, int argc,
	char *ret, char *sig, void *thunk)
{
	TabRow *row;
	char key[160], buf[64];

	if(o9_methods == nil || class == nil || method == nil)
		return -1;
	row = o9_method_row(class, sel);
	if(row == nil){
		snprint(key, sizeof key, "%s/0x%lux", class, sel);
		row = tab_add_row(o9_methods->tab, "key", key);
	}
	if(row == nil)
		return -1;
	snprint(buf, sizeof buf, "0x%lux", sel);
	if(tab_set(o9_methods->tab, row, "class", class) < 0 ||
	   tab_set(o9_methods->tab, row, "method", method) < 0 ||
	   tab_set(o9_methods->tab, row, "sel", buf) < 0 ||
	   tab_set(o9_methods->tab, row, "ret", ret != nil ? ret : "void") < 0 ||
	   tab_set(o9_methods->tab, row, "sig", sig != nil ? sig : "") < 0)
		return -1;
	snprint(buf, sizeof buf, "%d", argc);
	if(tab_set(o9_methods->tab, row, "argc", buf) < 0)
		return -1;
	o9_object_addr_text(buf, sizeof buf, thunk);
	if(tab_set(o9_methods->tab, row, "addr", buf) < 0)
		return -1;
	snprint(buf, sizeof buf, "%ld", (long)getpid());
	if(tab_set(o9_methods->tab, row, "gen", buf) < 0)
		return -1;
	return 0;
}

void*
o9_method_thunk(char *class, ulong sel)
{
	TabRow *row;
	const char *v;

	row = o9_method_row(class, sel);
	if(row == nil)
		return nil;
	v = tab_get(row, "gen");
	if(v == nil || strtol((char*)v, nil, 0) != (long)getpid())
		return nil;	/* row from an earlier run; address is stale */
	v = tab_get(row, "addr");
	if(v == nil || v[0] == '\0')
		return nil;
	return (void*)o9_object_parse_addr((char*)v);
}

int
o9_method_serialize(char *class, char *buf, int nbuf)
{
	TabIter *it;
	TabRow *row;
	const char *m, *sel, *argc, *ret, *sig;
	char *p;

	if(buf == nil || nbuf <= 0)
		return -1;
	buf[0] = '\0';
	if(o9_methods == nil || o9_methods->tab == nil || class == nil)
		return -1;
	p = buf;
	it = tab_search(o9_methods->tab, "class", class);
	if(it == nil)
		return 0;
	while((row = tab_iter_next(it)) != nil){
		m = tab_get(row, "method");
		sel = tab_get(row, "sel");
		argc = tab_get(row, "argc");
		ret = tab_get(row, "ret");
		sig = tab_get(row, "sig");
		p += snprint(p, buf+nbuf-p, "method %s sel %s argc %s ret %s sig %s\n",
			m != nil ? m : "", sel != nil ? sel : "",
			argc != nil ? argc : "0", ret != nil ? ret : "void",
			sig != nil ? sig : "");
	}
	tab_iter_close(it);
	return p - buf;
}

int
o9_method_store_serialize(char *buf, int nbuf)
{
	if(o9_methods == nil)
		return o9_tab_serialize_into(nil, buf, nbuf);
	return o9_tab_serialize_into(o9_methods->tab, buf, nbuf);
}

struct O9State {
	Tab *tab;
	TabRow *row;
	char *path;
};

static int
o9_state_col_seen(char **cols, int ncols, char *name)
{
	int i;

	if(name == nil)
		return 1;
	for(i = 0; i < ncols; i++)
		if(cols[i] != nil && strcmp(cols[i], name) == 0)
			return 1;
	return 0;
}

static int
o9_state_tab_has_col(Tab *tab, char *name)
{
	int i, n;
	const char *col;

	if(tab == nil || name == nil)
		return 0;
	n = tab_ncolumns(tab);
	for(i = 0; i < n; i++){
		col = tab_colname(tab, i);
		if(col != nil && strcmp(col, name) == 0)
			return 1;
	}
	return 0;
}

static int
o9_state_schema_matches(Tab *tab, char **cols, int ncols)
{
	int i;

	if(tab == nil)
		return 0;
	if(!o9_state_tab_has_col(tab, "id"))
		return 0;
	for(i = 0; i < ncols; i++)
		if(cols[i] != nil && !o9_state_col_seen(cols, i, cols[i]) &&
		   !o9_state_tab_has_col(tab, cols[i]))
			return 0;
	return 1;
}

static TabRow*
o9_state_find_row(Tab *tab, char *instname)
{
	TabIter *it;
	TabRow *row;

	if(tab == nil || instname == nil)
		return nil;
	it = tab_search(tab, "id", instname);
	if(it == nil)
		return nil;
	row = tab_iter_next(it);
	tab_iter_close(it);
	return row;
}

static O9State*
o9_state_create_common(char *root, char *classname, char *instname, char **cols, int ncols)
{
	O9State *s;
	TabColSpec *spec;
	char path[256], dir[256];
	int i, outcols;

	if(classname == nil || classname[0] == '\0')
		classname = "object";
	if(instname == nil || instname[0] == '\0')
		instname = classname;

	outcols = 1;
	for(i = 0; i < ncols; i++)
		if(cols[i] != nil && !o9_state_col_seen(cols, i, cols[i]))
			outcols++;

	spec = mallocz(outcols * sizeof *spec, 1);
	if(spec == nil)
		return nil;
	spec[0].name = "id";
	outcols = 1;
	for(i = 0; i < ncols; i++){
		if(cols[i] == nil || o9_state_col_seen(cols, i, cols[i]))
			continue;
		spec[outcols++].name = cols[i];
	}

	s = mallocz(sizeof *s, 1);
	if(s == nil){
		free(spec);
		return nil;
	}
	USED(dir);
	/* Nominal path only — a label identifying the tab and the default
	 * target for an explicit o9_state_flush.  NOTHING is read from or
	 * written to disk here: object state is a live in-memory tab, not a
	 * file.  root, when present, just names where a flush would default. */
	if(root != nil && root[0] != '\0')
		snprint(path, sizeof path, "%s/state/%s.%s.tab", root, classname, instname);
	else
		snprint(path, sizeof path, "%s.%s.tab", classname, instname);
	s->path = strdup(path);
	if(s->path == nil){
		free(spec);
		free(s);
		return nil;
	}
	/* tab_create builds the tab in memory; the path is where tab_commit
	 * WOULD write, but we never commit unless o9_state_flush is called. */
	s->tab = tab_create(s->path, classname, spec, outcols);
	free(spec);
	if(s->tab == nil){
		free(s->path);
		free(s);
		return nil;
	}
	s->row = o9_state_find_row(s->tab, instname);
	if(s->row == nil)
		s->row = tab_add_row(s->tab, "id", instname);
	if(s->row == nil){
		tab_close(s->tab);
		free(s->path);
		free(s);
		return nil;
	}
	tab_commit(s->tab);
	return s;
}

O9State*
o9_state_create(char *classname, char *instname, char **cols, int ncols)
{
	return o9_state_create_common(nil, classname, instname, cols, ncols);
}

O9State*
o9_state_create_path(char *root, char *classname, char *instname, char **cols, int ncols)
{
	return o9_state_create_common(root, classname, instname, cols, ncols);
}

void
o9_state_close(O9State *s)
{
	if(s == nil)
		return;
	tab_close(s->tab);
	free(s->path);
	free(s);
}

/* In-memory only: mutate the live tab, do NOT touch disk.  Object state
 * is not tied to a file — persistence is an explicit act (o9_state_flush)
 * the program chooses when it wants durability. */
void
o9_state_set(O9State *s, char *col, char *value)
{
	if(s == nil || s->tab == nil || s->row == nil || col == nil)
		return;
	if(value == nil)
		value = "";
	tab_set(s->tab, s->row, col, value);
}

/* Explicit persistence: serialize the in-memory state tab to `path`
 * (a .tab file the program chooses).  This is the opt-in "write my
 * state to disk" primitive — nothing writes automatically.  Returns 0
 * on success, -1 on failure. */
int
o9_state_flush(O9State *s, char *path)
{
	char *buf;
	int n, fd;

	if(s == nil || s->tab == nil || path == nil || path[0] == '\0')
		return -1;
	buf = tab_serialize(s->tab, &n);
	if(buf == nil)
		return -1;
	fd = create(path, OWRITE, 0644);
	if(fd < 0){
		free(buf);
		return -1;
	}
	if(write(fd, buf, n) != n){
		close(fd);
		free(buf);
		return -1;
	}
	close(fd);
	free(buf);
	return 0;
}

void
o9_state_set_int(O9State *s, char *col, vlong value)
{
	char buf[64];

	snprint(buf, sizeof buf, "%lld", value);
	o9_state_set(s, col, buf);
}

/* Serialize the live in-memory state tab into out (debug inspection).
 * Returns bytes written (excluding the terminator), or 0 on failure.
 * Public fields appear plain, private as debug:<field>, secret sealed. */
int
o9_state_serialize(O9State *s, char *out, int nout)
{
	if(s == nil || s->tab == nil)
		return o9_tab_serialize_into(nil, out, nout);
	return o9_tab_serialize_into(s->tab, out, nout);
}

/* ---- Tabula: the language-level data-envelope type, over libtab ----
 *
 * A Tabula is a thin wrapper: a Tab plus a "current entry" cursor for the
 * add/set build style and an iterator for reading. o9 exposes it with
 * method syntax (t.write(id, col, val); t.query(col, val); t.read();
 * t.flush()) while keeping the lower-level add/set/get/first/next calls
 * available. Every value in/out is a string — the o9 boundary is text.
 */
struct O9Tabula {
	Tab *tab;
	TabRow *cur;	/* current entry: target of set/get, advanced by next */
	TabIter *it;	/* active read iterator */
	char *path;	/* nominal path (where a flush would write) */
	char *remote_addr;
	char *remote_name;
	int distance;
	int remote_fd;
};

static void
o9_tab_set_remote(O9Tabula *t, char *addr, char *name, int distance, int fd)
{
	if(t == nil)
		return;
	if(t->remote_fd >= 0 && t->remote_fd != fd)
		close(t->remote_fd);
	free(t->remote_addr);
	free(t->remote_name);
	t->remote_addr = addr != nil ? strdup(addr) : nil;
	t->remote_name = name != nil ? strdup(name) : nil;
	t->distance = distance;
	t->remote_fd = fd;
}

static int
o9_tab_has_col(O9Tabula *t, char *col)
{
	int i, n;
	const char *name;

	if(t == nil || t->tab == nil || col == nil)
		return 0;
	n = tab_ncolumns(t->tab);
	for(i = 0; i < n; i++){
		name = tab_colname(t->tab, i);
		if(name != nil && strcmp(name, col) == 0)
			return 1;
	}
	return 0;
}

static TabRow*
o9_tab_find_row(O9Tabula *t, char *col, char *val)
{
	TabIter *it;
	TabRow *r;

	if(t == nil || t->tab == nil || col == nil || val == nil)
		return nil;
	it = tab_search(t->tab, col, val);
	if(it == nil)
		return nil;
	r = tab_iter_next(it);
	tab_iter_close(it);
	return r;
}

static int
o9_tab_bad_row_id(char *id)
{
	return id == nil || id[0] == '\0' || strcmp(id, "nil") == 0;
}

static char*
o9_tab_store_value(O9String *s)
{
	if(s == nil)
		return nil;
	return o9_string_cstr(s);
}

/* Runtime backing for `new Tabula(name, "col1,col2,...")`: create an
 * in-memory Tabula with the given comma-separated columns. nil on failure. */
O9Tabula*
o9_tab_new(O9String *name, O9String *cols)
{
	O9Tabula *t;
	TabColSpec spec[64];
	char buf[512], *p, *q, *cname, *ccols;
	int n;

	cname = o9_string_cstr(name);
	ccols = o9_string_cstr(cols);
	if(cname == nil || cname[0] == '\0'){
		free(cname);
		cname = strdup("tab");
	}
	t = mallocz(sizeof *t, 1);
	if(t == nil){
		free(cname);
		free(ccols);
		return nil;
	}
	t->distance = -1;
	t->remote_fd = -1;
	/* column 0 is always "id" — the entry head attr tab_add_row keys on,
	 * matching the state-tab schema.  User columns follow. */
	memset(&spec[0], 0, sizeof spec[0]);
	spec[0].name = "id";
	n = 1;
	if(ccols != nil && ccols[0] != '\0'){
		strncpy(buf, ccols, sizeof buf - 1);
		buf[sizeof buf - 1] = '\0';
		p = buf;
		while(p != nil && *p != '\0' && n < nelem(spec)){
			q = strchr(p, ',');
			if(q != nil)
				*q++ = '\0';
			while(*p == ' ') p++;
			if(strcmp(p, "id") == 0){ p = q; continue; }	/* no dup id */
			memset(&spec[n], 0, sizeof spec[n]);
			spec[n].name = strdup(p);
			n++;
			p = q;
		}
	}
	/* nominal path — never written unless the program flushes it */
	{
		char pbuf[128];
		snprint(pbuf, sizeof pbuf, "%s.tab", cname);
		t->path = strdup(pbuf);
	}
	t->tab = tab_create(t->path, cname, spec, n);
	free(cname);
	free(ccols);
	if(t->tab == nil){
		free(t->path);
		free(t);
		return nil;
	}
	return t;
}

/* Runtime backing for `new Tabula(path)`: read an existing .tab file. */
O9Tabula*
o9_tab_open(O9String *path)
{
	O9Tabula *t;
	char *cpath;

	if(path == nil)
		return nil;
	cpath = o9_string_cstr(path);
	if(cpath == nil || cpath[0] == '\0'){
		free(cpath);
		return nil;
	}
	t = mallocz(sizeof *t, 1);
	if(t == nil){
		free(cpath);
		return nil;
	}
	t->distance = -1;
	t->remote_fd = -1;
	t->tab = tab_open(cpath);
	if(t->tab == nil){
		free(t);
		free(cpath);
		return nil;
	}
	t->path = strdup(cpath);
	free(cpath);
	return t;
}

/* t.schema() — return the schema name carried by the Tabula. */
O9String*
o9_tab_schema(O9Tabula *t)
{
	const char *s;

	if(t == nil || t->tab == nil)
		return o9_string_from_c("");
	s = tab_schema_name(t->tab);
	return o9_string_from_c(s != nil ? (char*)s : "");
}

/* t.has(col) — true when col is present in the schema. */
int
o9_tab_has(O9Tabula *t, O9String *col)
{
	char *ccol;
	int ok;

	if(t == nil || t->tab == nil || col == nil)
		return 0;
	ccol = o9_string_cstr(col);
	if(ccol == nil)
		return 0;
	ok = o9_tab_has_col(t, ccol);
	free(ccol);
	return ok;
}

/* t.add(key) — append an entry keyed by "id"=key; it becomes the current
 * entry for subsequent set().  Returns 0 / -1. */
int
o9_tab_add(O9Tabula *t, O9String *key)
{
	char *ckey;
	int ok;

	if(t == nil || t->tab == nil || key == nil)
		return -1;
	ckey = o9_string_cstr(key);
	if(ckey == nil)
		return -1;
	if(o9_tab_bad_row_id(ckey)){
		free(ckey);
		return -1;
	}
	t->cur = tab_add_row(t->tab, "id", ckey);
	ok = t->cur != nil ? 0 : -1;
	free(ckey);
	return ok;
}

/* t.write(id, col, val) — update an existing entry or create it.
 * The id is the entry identity; writing the id column itself is rejected
 * unless the value matches the entry id. Nil clears a non-id value. */
int
o9_tab_write(O9Tabula *t, O9String *id, O9String *col, O9String *val)
{
	TabRow *r;
	char *cid, *ccol, *cval;
	const char *head;
	int rv;

	if(t == nil || t->tab == nil || id == nil || col == nil)
		return -1;
	cid = o9_string_cstr(id);
	ccol = o9_string_cstr(col);
	cval = o9_tab_store_value(val);
	if(cid == nil || ccol == nil || (val != nil && cval == nil)){
		free(cid);
		free(ccol);
		free(cval);
		return -1;
	}
	if(o9_tab_bad_row_id(cid) || !o9_tab_has_col(t, ccol)){
		free(cid);
		free(ccol);
		free(cval);
		return -1;
	}
	head = tab_colname(t->tab, 0);
	if(head == nil)
		head = "id";
	if(strcmp(ccol, head) == 0 && (cval == nil || strcmp(cid, cval) != 0)){
		free(cid);
		free(ccol);
		free(cval);
		return -1;
	}
	r = o9_tab_find_row(t, (char*)head, cid);
	if(r == nil && val == nil){
		free(cid);
		free(ccol);
		return 0;
	}
	if(r == nil)
		r = tab_add_row(t->tab, head, cid);
	if(r == nil){
		free(cid);
		free(ccol);
		free(cval);
		return -1;
	}
	if(strcmp(ccol, head) == 0)
		rv = 0;
	else if(val == nil)
		rv = tab_clear(t->tab, r, ccol);
	else
		rv = tab_set(t->tab, r, ccol, cval);
	t->cur = r;
	free(cid);
	free(ccol);
	free(cval);
	return rv;
}

/* t.remove(id) - collapse the entry into the hidden canonical nil entry. */
int
o9_tab_remove(O9Tabula *t, O9String *id)
{
	TabRow *r;
	char *cid;
	const char *head;
	int rv;

	if(t == nil || t->tab == nil || id == nil)
		return -1;
	cid = o9_string_cstr(id);
	if(o9_tab_bad_row_id(cid)){
		free(cid);
		return -1;
	}
	head = tab_colname(t->tab, 0);
	if(head == nil)
		head = "id";
	r = o9_tab_find_row(t, (char*)head, cid);
	free(cid);
	if(r == nil)
		return -1;
	if(t->cur == r)
		t->cur = nil;
	rv = tab_remove_row(t->tab, r);
	return rv;
}

/* t.set(col, val) — set or clear a value on the current entry. */
int
o9_tab_set(O9Tabula *t, O9String *col, O9String *val)
{
	char *ccol, *cval;
	int r;

	if(t == nil || t->tab == nil || t->cur == nil || col == nil)
		return -1;
	ccol = o9_string_cstr(col);
	cval = o9_tab_store_value(val);
	if(ccol == nil || (val != nil && cval == nil)){
		free(ccol);
		free(cval);
		return -1;
	}
	r = val == nil ? tab_clear(t->tab, t->cur, ccol) :
		tab_set(t->tab, t->cur, ccol, cval);
	free(ccol);
	free(cval);
	return r;
}

/* t.get(col) — read a value from the current entry. */
O9String*
o9_tab_get(O9Tabula *t, O9String *col)
{
	const char *v;
	char *ccol;

	if(t == nil || t->cur == nil || col == nil)
		return o9_string_from_c("");
	ccol = o9_string_cstr(col);
	if(ccol == nil)
		return o9_string_from_c("");
	v = tab_get(t->cur, ccol);
	free(ccol);
	return v != nil ? o9_string_from_c((char*)v) : nil;
}

/* t.value(id, col) - direct coordinate lookup by the entry identity
 * column (the first schema column) and a value name.  Does not change
 * the current iterator entry. */
O9String*
o9_tab_value(O9Tabula *t, O9String *id, O9String *col)
{
	TabRow *r;
	char *cid, *ccol;
	const char *head, *v;

	if(t == nil || t->tab == nil || id == nil || col == nil)
		return o9_string_from_c("");
	cid = o9_string_cstr(id);
	ccol = o9_string_cstr(col);
	if(cid == nil || ccol == nil){
		free(cid);
		free(ccol);
		return o9_string_from_c("");
	}
	if(cid[0] == '\0' || !o9_tab_has_col(t, ccol)){
		free(cid);
		free(ccol);
		return o9_string_from_c("");
	}
	head = tab_colname(t->tab, 0);
	if(head == nil)
		head = "id";
	r = o9_tab_find_row(t, (char*)head, cid);
	if(r == nil){
		free(cid);
		free(ccol);
		return o9_string_from_c("");
	}
	v = tab_get(r, ccol);
	free(cid);
	free(ccol);
	return v != nil ? o9_string_from_c((char*)v) : nil;
}

/* t.first() — start iteration; sets current entry to the first, or nil.
 * Returns 1 if there is an entry, 0 if empty. */
int
o9_tab_first(O9Tabula *t)
{
	if(t == nil || t->tab == nil)
		return 0;
	if(t->it != nil)
		tab_iter_close(t->it);
	t->it = tab_iter(t->tab);
	if(t->it == nil){
		t->cur = nil;
		return 0;
	}
	t->cur = tab_iter_next(t->it);
	return t->cur != nil ? 1 : 0;
}

/* t.next() — advance to the next entry.  Returns 1 if an entry is now
 * current, 0 at end (iterator closed). */
int
o9_tab_next(O9Tabula *t)
{
	if(t == nil || t->it == nil)
		return 0;
	t->cur = tab_iter_next(t->it);
	if(t->cur == nil){
		tab_iter_close(t->it);
		t->it = nil;
		return 0;
	}
	return 1;
}

/* t.read()/t.serialize() — the whole tab as text bytes. This is the
 * on-the-wire / exportable form. */
O9String*
o9_tab_read(O9Tabula *t)
{
	char *buf;
	int n;
	if(t == nil || t->tab == nil)
		return o9_string_from_c("");
	buf = tab_serialize(t->tab, &n);
	if(buf == nil)
		return o9_string_from_c("");
	return o9_string_take(buf);
}

O9String*
o9_tab_serialize(O9Tabula *t)
{
	return o9_tab_read(t);
}

/* t.query(col, val) — return a new Tabula containing rows where
 * col == val.  This is a direct wrapper over libtab's tab_search. */
O9Tabula*
o9_tab_query(O9Tabula *t, O9String *col, O9String *val)
{
	O9Tabula *out;
	TabColSpec *spec;
	TabIter *it;
	TabRow *r, *nr;
	char *ccol, *cval;
	const char *schema, *head, *hv, *cv;
	int i, n;

	if(t == nil || t->tab == nil || col == nil)
		return nil;
	ccol = o9_string_cstr(col);
	/* nil query value = a semantic-nil search: match rows whose `col` cell
	 * is cleared or missing, NOT rows whose cell literally reads "nil".
	 * Pass nil through to libtab's tab_search, whose value_is_nil path
	 * (tab_iter.c) matches exactly semantic-nil cells.  A non-nil val
	 * holding the text "nil" stays an ordinary literal-text search, which
	 * libtab now distinguishes from semantic nil via the tuple nil bit. */
	if(val == nil)
		cval = nil;
	else
		cval = o9_tab_store_value(val);
	if(ccol == nil || (val != nil && cval == nil)){
		free(ccol);
		free(cval);
		return nil;
	}
	if(!o9_tab_has_col(t, ccol)){
		free(ccol);
		free(cval);
		return nil;
	}
	n = tab_ncolumns(t->tab);
	if(n <= 0){
		free(ccol);
		free(cval);
		return nil;
	}
	spec = mallocz(n * sizeof *spec, 1);
	if(spec == nil){
		free(ccol);
		free(cval);
		return nil;
	}
	for(i = 0; i < n; i++){
		spec[i].name = tab_colname(t->tab, i);
		spec[i].type = tab_coltype(t->tab, i);
		spec[i].algo = tab_col_attr(t->tab, spec[i].name, "algo");
		spec[i].signer = tab_col_attr(t->tab, spec[i].name, "signer");
	}
	out = mallocz(sizeof *out, 1);
	if(out == nil){
		free(spec);
		free(ccol);
		free(cval);
		return nil;
	}
	out->distance = -1;
	out->remote_fd = -1;
	schema = tab_schema_name(t->tab);
	if(schema == nil)
		schema = "tab";
	out->path = smprint("%s.query.tab", schema);
	if(out->path == nil){
		free(out);
		free(spec);
		free(ccol);
		free(cval);
		return nil;
	}
	out->tab = tab_create(out->path, schema, spec, n);
	free(spec);
	if(out->tab == nil){
		free(out->path);
		free(out);
		free(ccol);
		free(cval);
		return nil;
	}
	head = tab_colname(t->tab, 0);
	if(head == nil)
		head = "id";
	it = tab_search(t->tab, ccol, cval);
	if(it != nil){
		while((r = tab_iter_next(it)) != nil){
			hv = tab_get(r, head);
			if(hv == nil)
				hv = "";
			nr = tab_add_row(out->tab, head, hv);
			if(nr == nil)
				continue;
			for(i = 1; i < n; i++){
				cv = tab_get(r, tab_colname(t->tab, i));
				if(cv != nil)
					tab_set(out->tab, nr, tab_colname(t->tab, i), cv);
			}
		}
		tab_iter_close(it);
	}
	free(ccol);
	free(cval);
	return out;
}

/* t.flush() — persist the in-memory Tabula to its backing path. */
int
o9_tab_flush(O9Tabula *t)
{
	if(t == nil || t->tab == nil)
		return -1;
	return tab_commit(t->tab);
}

void
o9_tab_close(O9Tabula *t)
{
	if(t == nil)
		return;
	if(t->it != nil)
		tab_iter_close(t->it);
	if(t->tab != nil){
		/* o9 Tabula persistence is explicit: write/query mutate memory,
		 * flush persists, and close discards unflushed changes. */
		o9_tab_discard(t->tab);
		tab_close(t->tab);
	}
	free(t->path);
	free(t->remote_addr);
	free(t->remote_name);
	if(t->remote_fd >= 0)
		close(t->remote_fd);
	free(t);
}

/* ---- MountTable: Tabula-backed namespace syscall parameter table ----
 *
 * MountTable owns a schema=mounts Tabula. Users add entries through
 * typed methods that mirror the namespace calls:
 *   bind(old, new, flag)       -> call=bind old=... new=... flag=...
 *   mountsrv(fd, old, flag, aname) -> call=mountsrv fd=/srv/... old=...
 *   dir(new, mode)             -> call=dir new=... mode=...
 *
 * The serialized tab is inert transport data. apply() validates it and
 * interprets the cells against an allowRoot(), so the same tab can be
 * replayed under a different receiver-side namespace root. */
struct O9MountTable {
	O9Tabula *spec;
	char *root;
	vlong seq;
};

static char *o9_mt_cols = "call,fd,old,new,flag,aname,mode";

static int
o9_mt_bad_text0(char *s, int emptyok)
{
	uchar *p;

	if(s == nil)
		return 1;
	if(!emptyok && s[0] == '\0')
		return 1;
	for(p = (uchar*)s; *p != 0; p++)
		if(*p < 0x20 || *p == 0x7f)
			return 1;
	return 0;
}

static int
o9_mt_bad_text(char *s)
{
	return o9_mt_bad_text0(s, 0);
}

static int
o9_mt_has_dotdot(char *s)
{
	char *p;
	int atseg;

	if(s == nil)
		return 1;
	atseg = 1;
	for(p = s; ; p++){
		if(atseg && p[0] == '.' && p[1] == '.' &&
		   (p[2] == '/' || p[2] == '\0'))
			return 1;
		if(*p == '\0')
			break;
		atseg = *p == '/';
	}
	return 0;
}

static int
o9_mt_target_ok(char *target)
{
	if(o9_mt_bad_text(target))
		return 0;
	if(target[0] == '/')
		return 0;
	if(strcmp(target, ".") == 0)
		return 1;
	return !o9_mt_has_dotdot(target);
}

static int
o9_mt_source_ok(char *source)
{
	if(o9_mt_bad_text(source))
		return 0;
	if(source[0] != '/' && source[0] != '#')
		return 0;
	return !o9_mt_has_dotdot(source);
}

static int
o9_mt_srv_source_ok(char *source)
{
	if(!o9_mt_source_ok(source))
		return 0;
	return strncmp(source, "/srv/", 5) == 0;
}

static int
o9_mt_net_source_ok(char *source)
{
	if(o9_mt_bad_text(source))
		return 0;
	return strncmp(source, "tcp!", 4) == 0 ||
	       strncmp(source, "il!", 3) == 0 ||
	       strncmp(source, "net!", 4) == 0;
}

static int
o9_mt_near_source_ok(char *source)
{
	return o9_mt_srv_source_ok(source) ||
	       (source != nil && strncmp(source, "il!", 3) == 0 &&
	        o9_mt_net_source_ok(source));
}

static int
o9_mt_flag_ok(vlong flag)
{
	vlong place;

	if(flag < 0 || (flag & ~7) != 0)
		return 0;
	place = flag & 3;
	if(place == 3)
		return 0;
	return 1;
}

static int
o9_mt_mode_ok(vlong mode)
{
	return mode >= 0 && mode <= 0777;
}

static int
o9_mt_parse_vlong(char *s, vlong *out)
{
	char *end;
	vlong v;

	if(out == nil || o9_mt_bad_text(s))
		return -1;
	v = strtoll(s, &end, 0);
	if(end == s || *end != '\0')
		return -1;
	*out = v;
	return 0;
}

static int
o9_mt_join(char *out, int nout, char *root, char *target)
{
	if(out == nil || nout <= 0 || root == nil || target == nil)
		return -1;
	if(!o9_mt_target_ok(target))
		return -1;
	if(strcmp(target, ".") == 0)
		snprint(out, nout, "%s", root);
	else
		snprint(out, nout, "%s/%s", root, target);
	return 0;
}

static int
o9_mt_ensure_dir_mode(char *path, vlong mode)
{
	char buf[512], *p;
	int fd;

	if(o9_mt_bad_text(path) || !o9_mt_mode_ok(mode))
		return -1;
	snprint(buf, sizeof buf, "%s", path);
	for(p = buf + 1; *p != '\0'; p++){
		if(*p != '/')
			continue;
		*p = '\0';
		if(o9_ns_ensure_dir(buf) < 0)
			return -1;
		*p = '/';
	}
	fd = open(buf, OREAD);
	if(fd >= 0){
		close(fd);
		return 0;
	}
	fd = create(buf, OREAD, DMDIR|(int)mode);
	if(fd < 0)
		return -1;
	close(fd);
	return 0;
}

static int
o9_mt_ensure_dir_p(char *path)
{
	char buf[512], *p;

	if(o9_mt_bad_text(path))
		return -1;
	snprint(buf, sizeof buf, "%s", path);
	for(p = buf + 1; *p != '\0'; p++){
		if(*p != '/')
			continue;
		*p = '\0';
		if(o9_ns_ensure_dir(buf) < 0)
			return -1;
		*p = '/';
	}
	return o9_ns_ensure_dir(buf);
}

static int
o9_mt_parse_flag(char *s, int *out)
{
	vlong v;

	if(out == nil)
		return -1;
	if(o9_mt_parse_vlong(s, &v) < 0 || !o9_mt_flag_ok(v))
		return -1;
	*out = (int)v;
	return 0;
}

static O9Tabula*
o9_mt_tab_new(void)
{
	O9String *name, *cols;
	O9Tabula *t;

	name = o9_string_from_c("mounts");
	cols = o9_string_from_c(o9_mt_cols);
	t = o9_tab_new(name, cols);
	o9_string_release(name);
	o9_string_release(cols);
	return t;
}

static int
o9_mt_schema_ok(O9Tabula *t)
{
	const char *schema;

	if(t == nil || t->tab == nil)
		return 0;
	schema = tab_schema_name(t->tab);
	if(schema == nil || strcmp(schema, "mounts") != 0)
		return 0;
	return o9_tab_has_col(t, "call") &&
		o9_tab_has_col(t, "fd") &&
		o9_tab_has_col(t, "old") &&
		o9_tab_has_col(t, "new") &&
		o9_tab_has_col(t, "flag") &&
		o9_tab_has_col(t, "aname") &&
		o9_tab_has_col(t, "mode");
}

static void
o9_mt_seed_seq(O9MountTable *m)
{
	TabIter *it;

	if(m == nil || m->spec == nil || m->spec->tab == nil)
		return;
	it = tab_iter(m->spec->tab);
	if(it == nil)
		return;
	while(tab_iter_next(it) != nil)
		m->seq++;
	tab_iter_close(it);
}

O9MountTable*
o9_mount_table_new(O9String *path)
{
	O9MountTable *m;

	m = mallocz(sizeof *m, 1);
	if(m == nil)
		return nil;
	if(path == nil)
		m->spec = o9_mt_tab_new();
	else
		m->spec = o9_tab_open(path);
	if(!o9_mt_schema_ok(m->spec)){
		if(m->spec != nil)
			o9_tab_close(m->spec);
		free(m);
		return nil;
	}
	o9_mt_seed_seq(m);
	return m;
}

static int
o9_mt_add_entry(O9MountTable *m, char *call, char *fd, char *old,
	char *new, vlong flag, char *aname, vlong mode)
{
	TabRow *r;
	char id[32], fbuf[32], mbuf[32];
	int tries;

	if(m == nil || m->spec == nil || m->spec->tab == nil || call == nil)
		return -1;
	for(tries = 0; tries < 1000000; tries++){
		snprint(id, sizeof id, "m%lld", m->seq++);
		if(o9_tab_find_row(m->spec, "id", id) == nil)
			break;
	}
	if(tries >= 1000000)
		return -1;
	r = tab_add_row(m->spec->tab, "id", id);
	if(r == nil)
		return -1;
	snprint(fbuf, sizeof fbuf, "%lld", flag);
	snprint(mbuf, sizeof mbuf, "%lld", mode);
	if(tab_set(m->spec->tab, r, "call", call) < 0)
		return -1;
	if(fd != nil && fd[0] != '\0' && tab_set(m->spec->tab, r, "fd", fd) < 0)
		return -1;
	if(old != nil && old[0] != '\0' && tab_set(m->spec->tab, r, "old", old) < 0)
		return -1;
	if(new != nil && new[0] != '\0' && tab_set(m->spec->tab, r, "new", new) < 0)
		return -1;
	if(tab_set(m->spec->tab, r, "flag", fbuf) < 0)
		return -1;
	if(aname != nil && aname[0] != '\0' && tab_set(m->spec->tab, r, "aname", aname) < 0)
		return -1;
	if(mode >= 0 && tab_set(m->spec->tab, r, "mode", mbuf) < 0)
		return -1;
	return 0;
}

int
o9_mount_table_allow_root(O9MountTable *m, O9String *root)
{
	char *r;

	if(m == nil || root == nil)
		return -1;
	r = o9_string_cstr(root);
	if(r == nil)
		return -1;
	if(r[0] != '/' || o9_mt_has_dotdot(r) || o9_mt_bad_text(r)){
		free(r);
		return -1;
	}
	if(o9_mt_ensure_dir_p(r) < 0){
		free(r);
		return -1;
	}
	free(m->root);
	m->root = r;
	return 0;
}

int
o9_mount_table_dir(O9MountTable *m, O9String *new, vlong mode)
{
	char *cnew;
	int rv;

	if(m == nil || new == nil || !o9_mt_mode_ok(mode))
		return -1;
	cnew = o9_string_cstr(new);
	if(cnew == nil)
		return -1;
	if(!o9_mt_target_ok(cnew)){
		free(cnew);
		return -1;
	}
	rv = o9_mt_add_entry(m, "dir", nil, nil, cnew, 0, nil, mode);
	free(cnew);
	return rv;
}

int
o9_mount_table_bind(O9MountTable *m, O9String *old, O9String *new, vlong flag)
{
	char *cold, *cnew;
	int rv;

	if(m == nil || old == nil || new == nil || !o9_mt_flag_ok(flag))
		return -1;
	cold = o9_string_cstr(old);
	cnew = o9_string_cstr(new);
	if(cold == nil || cnew == nil){
		free(cold);
		free(cnew);
		return -1;
	}
	if(!o9_mt_source_ok(cold) || !o9_mt_target_ok(cnew)){
		free(cold);
		free(cnew);
		return -1;
	}
	rv = o9_mt_add_entry(m, "bind", nil, cold, cnew, flag, nil, -1);
	free(cold);
	free(cnew);
	return rv;
}

int
o9_mount_table_mountsrv(O9MountTable *m, O9String *fdsrc, O9String *old,
	vlong flag, O9String *aname)
{
	char *cfd, *cold, *caname;
	int rv;

	if(m == nil || fdsrc == nil || old == nil || aname == nil ||
	   !o9_mt_flag_ok(flag))
		return -1;
	cfd = o9_string_cstr(fdsrc);
	cold = o9_string_cstr(old);
	caname = o9_string_cstr(aname);
	if(cfd == nil || cold == nil || caname == nil){
		free(cfd);
		free(cold);
		free(caname);
		return -1;
	}
	if(!o9_mt_srv_source_ok(cfd) || !o9_mt_target_ok(cold) ||
	   o9_mt_bad_text0(caname, 1)){
		free(cfd);
		free(cold);
		free(caname);
		return -1;
	}
	rv = o9_mt_add_entry(m, "mountsrv", cfd, cold, nil, flag, caname, -1);
	free(cfd);
	free(cold);
	free(caname);
	return rv;
}

int
o9_mount_table_mountnet(O9MountTable *m, O9String *addr, O9String *old,
	vlong flag, O9String *aname)
{
	char *caddr, *cold, *caname;
	int rv;

	if(m == nil || addr == nil || old == nil || aname == nil ||
	   !o9_mt_flag_ok(flag))
		return -1;
	caddr = o9_string_cstr(addr);
	cold = o9_string_cstr(old);
	caname = o9_string_cstr(aname);
	if(caddr == nil || cold == nil || caname == nil){
		free(caddr);
		free(cold);
		free(caname);
		return -1;
	}
	if(!o9_mt_net_source_ok(caddr) || !o9_mt_target_ok(cold) ||
	   o9_mt_bad_text0(caname, 1)){
		free(caddr);
		free(cold);
		free(caname);
		return -1;
	}
	rv = o9_mt_add_entry(m, "mountnet", caddr, cold, nil, flag, caname, -1);
	free(caddr);
	free(cold);
	free(caname);
	return rv;
}

int
o9_mount_table_mountnear(O9MountTable *m, O9String *fdsrc, O9String *old,
	vlong flag, O9String *aname)
{
	char *cfd, *cold, *caname;
	int rv;

	if(m == nil || fdsrc == nil || old == nil || aname == nil ||
	   !o9_mt_flag_ok(flag))
		return -1;
	cfd = o9_string_cstr(fdsrc);
	cold = o9_string_cstr(old);
	caname = o9_string_cstr(aname);
	if(cfd == nil || cold == nil || caname == nil){
		free(cfd);
		free(cold);
		free(caname);
		return -1;
	}
	if(!o9_mt_near_source_ok(cfd) ||
	   !o9_mt_target_ok(cold) ||
	   o9_mt_bad_text0(caname, 1)){
		free(cfd);
		free(cold);
		free(caname);
		return -1;
	}
	rv = o9_mt_add_entry(m, "mountnear", cfd, cold, nil, flag, caname, -1);
	free(cfd);
	free(cold);
	free(caname);
	return rv;
}

int
o9_mount_table_mountfar(O9MountTable *m, O9String *addr, O9String *old,
	vlong flag, O9String *aname)
{
	char *caddr, *cold, *caname;
	int rv;

	if(m == nil || addr == nil || old == nil || aname == nil ||
	   !o9_mt_flag_ok(flag))
		return -1;
	caddr = o9_string_cstr(addr);
	cold = o9_string_cstr(old);
	caname = o9_string_cstr(aname);
	if(caddr == nil || cold == nil || caname == nil){
		free(caddr);
		free(cold);
		free(caname);
		return -1;
	}
	if(!o9_mt_net_source_ok(caddr) || !o9_mt_target_ok(cold) ||
	   o9_mt_bad_text0(caname, 1)){
		free(caddr);
		free(cold);
		free(caname);
		return -1;
	}
	rv = o9_mt_add_entry(m, "mountfar", caddr, cold, nil, flag, caname, -1);
	free(caddr);
	free(cold);
	free(caname);
	return rv;
}

int
o9_mount_table_view(O9MountTable *m, O9String *target, O9String *sourceid, vlong mode)
{
	char *dst, *src;
	int rv;
	if(m == nil || target == nil || sourceid == nil || mode < 0 || mode > 2) return -1;
	dst = o9_string_cstr(target);
	src = o9_string_cstr(sourceid);
	if(dst == nil || src == nil){ free(dst); free(src); return -1; }
	rv = -1;
	if(o9_mt_target_ok(dst) && src[0] != 0 && strchr(src, '/') == nil &&
	   strchr(src, '!') == nil && strchr(src, ':') == nil && !o9_mt_bad_text(src))
		rv = o9_mt_add_entry(m, "view", src, dst, nil, mode, nil, -1);
	free(dst);
	free(src);
	return rv;
}

int
o9_mount_table_unmount(O9MountTable *m, O9String *target)
{
	char *dst;
	int rv;
	if(m == nil || target == nil) return -1;
	dst = o9_string_cstr(target);
	if(dst == nil) return -1;
	rv = o9_mt_target_ok(dst) ? o9_mt_add_entry(m, "unview", nil, dst, nil, 0, nil, -1) : -1;
	free(dst);
	return rv;
}

/* View recipes are resolved only here, against the process-local source
 * registry. Neither a serialized table nor namespace apply() can dial. */
int
o9_filetree_apply(O9FileTree *t, O9MountTable *m)
{
	TabIter *it;
	TabRow *r;
	O9FTMountSpec *spec;
	const char *call, *target, *source, *flag;
	vlong mode;
	int n, i, rv;
	if(t == nil || m == nil || m->spec == nil || !o9_mt_schema_ok(m->spec)) return -1;
	it = tab_iter(m->spec->tab);
	if(it == nil) return -1;
	n = 0;
	while(tab_iter_next(it) != nil) n++;
	tab_iter_close(it);
	spec = mallocz((n > 0 ? n : 1) * sizeof *spec, 1);
	if(spec == nil) return -1;
	it = tab_iter(m->spec->tab);
	if(it == nil){ free(spec); return -1; }
	rv = -1;
	i = 0;
	while((r = tab_iter_next(it)) != nil){
		call = tab_get(r, "call");
		target = tab_get(r, "old");
		source = tab_get(r, "fd");
		flag = tab_get(r, "flag");
		if(call == nil || !o9_mt_target_ok((char*)target)) goto done;
		spec[i].target = (char*)target;
		if(strcmp(call, "unview") == 0) spec[i].unmount = 1;
		else if(strcmp(call, "view") == 0){
			if(source == nil || source[0] == 0 || strchr(source, '/') != nil ||
			   strchr(source, '!') != nil || strchr(source, ':') != nil ||
			   o9_mt_parse_vlong((char*)flag, &mode) < 0 || mode < 0 || mode > 2)
				goto done;
			spec[i].source = (char*)source;
			spec[i].mode = mode;
		}else goto done;
		i++;
	}
	rv = o9_filetree_apply_specs(t, spec, n);
done:
	tab_iter_close(it);
	free(spec);
	return rv;
}

O9String*
o9_mount_table_schema(O9MountTable *m)
{
	return o9_tab_schema(m != nil ? m->spec : nil);
}

int
o9_mount_table_has(O9MountTable *m, O9String *col)
{
	return o9_tab_has(m != nil ? m->spec : nil, col);
}

O9String*
o9_mount_table_get(O9MountTable *m, O9String *col)
{
	return o9_tab_get(m != nil ? m->spec : nil, col);
}

int
o9_mount_table_first(O9MountTable *m)
{
	return o9_tab_first(m != nil ? m->spec : nil);
}

int
o9_mount_table_next(O9MountTable *m)
{
	return o9_tab_next(m != nil ? m->spec : nil);
}

O9String*
o9_mount_table_read(O9MountTable *m)
{
	return o9_tab_read(m != nil ? m->spec : nil);
}

O9String*
o9_mount_table_serialize(O9MountTable *m)
{
	return o9_mount_table_read(m);
}

O9Tabula*
o9_mount_table_query(O9MountTable *m, O9String *col, O9String *val)
{
	return o9_tab_query(m != nil ? m->spec : nil, col, val);
}

int
o9_mount_table_flush(O9MountTable *m)
{
	return o9_tab_flush(m != nil ? m->spec : nil);
}

int
o9_mount_table_validate(O9MountTable *m)
{
	TabIter *it;
	TabRow *r;
	const char *call, *fdsrc, *old, *new, *flag, *aname, *mode;
	vlong mv;
	int f;

	if(m == nil || m->spec == nil || m->spec->tab == nil || m->root == nil)
		return -1;
	if(!o9_mt_schema_ok(m->spec))
		return -1;
	it = tab_iter(m->spec->tab);
	if(it == nil)
		return -1;
	while((r = tab_iter_next(it)) != nil){
		call = tab_get(r, "call");
		fdsrc = tab_get(r, "fd");
		old = tab_get(r, "old");
		new = tab_get(r, "new");
		flag = tab_get(r, "flag");
		aname = tab_get(r, "aname");
		mode = tab_get(r, "mode");
		if(call == nil)
			goto bad;
		if(strcmp(call, "dir") == 0){
			if(!o9_mt_target_ok((char*)new) ||
			   o9_mt_parse_vlong((char*)mode, &mv) < 0 ||
			   !o9_mt_mode_ok(mv))
				goto bad;
			continue;
		}
		if(strcmp(call, "bind") == 0){
			if(!o9_mt_source_ok((char*)old) ||
			   !o9_mt_target_ok((char*)new) ||
			   o9_mt_parse_flag((char*)flag, &f) < 0)
				goto bad;
			continue;
		}
		if(strcmp(call, "mountsrv") == 0 || strcmp(call, "mountnear") == 0){
			if(!o9_mt_near_source_ok((char*)fdsrc) ||
			   !o9_mt_target_ok((char*)old) ||
			   o9_mt_parse_flag((char*)flag, &f) < 0 ||
			   (aname != nil && o9_mt_bad_text0((char*)aname, 1)))
				goto bad;
			continue;
		}
		if(strcmp(call, "mountnet") == 0 || strcmp(call, "mountfar") == 0){
			if(!o9_mt_net_source_ok((char*)fdsrc) ||
			   !o9_mt_target_ok((char*)old) ||
			   o9_mt_parse_flag((char*)flag, &f) < 0 ||
			   (aname != nil && o9_mt_bad_text0((char*)aname, 1)))
				goto bad;
			continue;
		}
		goto bad;
	}
	tab_iter_close(it);
	return 0;
bad:
	tab_iter_close(it);
	return -1;
}

int
o9_mount_table_apply(O9MountTable *m)
{
	TabIter *it;
	TabRow *r;
	const char *call, *fdsrc, *old, *new, *flag, *aname, *mode;
	char dst[512];
	int f, fd, rv;
	vlong mv;

	if(o9_mount_table_validate(m) < 0)
		return -1;
	if(o9_mt_ensure_dir_p(m->root) < 0)
		return -1;
	it = tab_iter(m->spec->tab);
	if(it == nil)
		return -1;
	while((r = tab_iter_next(it)) != nil){
		call = tab_get(r, "call");
		fdsrc = tab_get(r, "fd");
		old = tab_get(r, "old");
		new = tab_get(r, "new");
		flag = tab_get(r, "flag");
		aname = tab_get(r, "aname");
		mode = tab_get(r, "mode");
		if(strcmp(call, "dir") == 0){
			if(o9_mt_join(dst, sizeof dst, m->root, (char*)new) < 0)
				goto bad;
			if(o9_mt_parse_vlong((char*)mode, &mv) < 0)
				goto bad;
			if(o9_mt_ensure_dir_mode(dst, mv) < 0)
				goto bad;
			continue;
		}
		if(strcmp(call, "bind") == 0){
			if(o9_mt_join(dst, sizeof dst, m->root, (char*)new) < 0)
				goto bad;
			if(o9_mt_parse_flag((char*)flag, &f) < 0)
				goto bad;
			if(o9_mt_ensure_dir_p(dst) < 0)
				goto bad;
			if(bind((char*)old, dst, f) < 0)
				goto bad;
			continue;
		}
		if(strcmp(call, "mountsrv") == 0 || strcmp(call, "mountnear") == 0){
			if(o9_mt_join(dst, sizeof dst, m->root, (char*)old) < 0)
				goto bad;
			if(o9_mt_parse_flag((char*)flag, &f) < 0)
				goto bad;
			if(o9_mt_ensure_dir_p(dst) < 0)
				goto bad;
			if(fdsrc[0] == '/' || fdsrc[0] == '#')
				fd = open((char*)fdsrc, ORDWR);
			else
				fd = dial((char*)fdsrc, nil, nil, nil);
			if(fd < 0)
				goto bad;
			rv = mount(fd, -1, dst, f, aname != nil ? (char*)aname : "");
			close(fd);
			if(rv < 0){
				goto bad;
			}
			continue;
		}
		if(strcmp(call, "mountnet") == 0 || strcmp(call, "mountfar") == 0){
			if(o9_mt_join(dst, sizeof dst, m->root, (char*)old) < 0)
				goto bad;
			if(o9_mt_parse_flag((char*)flag, &f) < 0)
				goto bad;
			if(o9_mt_ensure_dir_p(dst) < 0)
				goto bad;
			fd = dial((char*)fdsrc, nil, nil, nil);
			if(fd < 0)
				goto bad;
			rv = mount(fd, -1, dst, f, aname != nil ? (char*)aname : "");
			close(fd);
			if(rv < 0){
				goto bad;
			}
			continue;
		}
		goto bad;
	}
	tab_iter_close(it);
	return 0;
bad:
	tab_iter_close(it);
	return -1;
}

void
o9_mount_table_close(O9MountTable *m)
{
	if(m == nil)
		return;
	free(m->root);
	if(m->spec != nil)
		o9_tab_close(m->spec);
	free(m);
}

/* ---- Task<T>: a one-shot spawn JOIN HANDLE (see docs/CONCURRENCY.md) ----
 *
 * spawn f(args) returns a Task<T>. Internally channel-backed (the
 * "numbered channel" — compiler/runtime plumbing, never user-facing): a
 * forwarder proc puts the spawned method's O9Reply (value+error) into
 * `done`. The caller and forwarder each hold a reference so the caller can
 * take the result without freeing the channel during sendp. t.await() blocks
 * on it, sets the caller's PER-PROC call-error
 * on failure (so `try t.await()` propagates), and returns the value.
 * Result carries value AND error, so spawned failures never route
 * through a global.
 */
struct O9Task {
	int id;			/* spawn index (the "number") */
	long ref;		/* caller and result-forwarding proc */
	Channel *done;		/* forwarder sends the O9Reply* here */
	O9Reply *reply;		/* cached after first await */
};

O9Task*
o9_task_new(int id)
{
	O9Task *t = mallocz(sizeof *t, 1);
	if(t == nil)
		return nil;
	t->id = id;
	t->ref = 2;
	t->done = chancreate(sizeof(void*), 1);	/* buffered: forwarder need not rendezvous */
	return t;
}

/* The forwarder (or the method, later) delivers the result here.
 * Returned as void* so o9.h needn't reference Channel (thread.h). */
void*
o9_task_chan(O9Task *t)
{
	return t != nil ? t->done : nil;
}

/* Block for the spawned result. On error, set the per-proc call-error so
 * `try t.await()` propagates; return 0. Else return the value. Idempotent
 * (caches the reply — await twice is safe). */
vlong
o9_double_pack(double d)
{
	vlong v;

	v = 0;
	memmove(&v, &d, sizeof d);
	return v;
}

double
o9_double_unpack(vlong v)
{
	double d;

	d = 0.0;
	memmove(&d, &v, sizeof d);
	return d;
}

void
o9_reply_free(O9Reply *r)
{
	if(r == nil)
		return;
	free(r->retbuf);
	free(r);
}

vlong
o9_task_await(O9Task *t)
{
	if(t == nil){
		o9_set_call_err("await of nil task");
		return 0;
	}
	if(t->reply == nil)
		t->reply = recvp(t->done);
	if(t->reply == nil){
		o9_set_call_err("task produced no result");
		return 0;
	}
	if(t->reply->err != nil){
		o9_set_call_err(t->reply->err);
		return 0;
	}
	o9_set_call_err(nil);
	return (vlong)t->reply->ret;
}

double
o9_task_await_double(O9Task *t)
{
	if(t == nil){
		o9_set_call_err("await of nil task");
		return 0.0;
	}
	if(t->reply == nil)
		t->reply = recvp(t->done);
	if(t->reply == nil){
		o9_set_call_err("task produced no result");
		return 0.0;
	}
	if(t->reply->err != nil){
		o9_set_call_err(t->reply->err);
		return 0.0;
	}
	o9_set_call_err(nil);
	return t->reply->dret;
}

void
o9_task_close(O9Task *t)
{
	O9Reply *r;

	if(t == nil)
		return;
	if(o9_atomic_dec(&t->ref) != 0)
		return;
	if(t->done != nil){
		while((r = nbrecvp(t->done)) != nil)
			o9_reply_free(r);
		chanfree(t->done);
	}
	o9_reply_free(t->reply);
	free(t);
}

vlong
o9_task_take(O9Task *t)
{
	vlong value;

	value = o9_task_await(t);
	o9_task_close(t);
	return value;
}

double
o9_task_take_double(O9Task *t)
{
	double value;

	value = o9_task_await_double(t);
	o9_task_close(t);
	return value;
}

/* ---- Event-driven spawn completion ------------------------------------
 *
 * A spawned one-shot actor sends its reply directly to the task's done
 * channel.  The caller blocks there; there is no per-spawn forwarder and no
 * polling on the success path.  A single reaper watches outstanding actor
 * tids so an actor that dies without replying still completes its task.
 * Spawned tasks start with two references: one for the caller and one for
 * this table.  Whoever completes the entry (the actor or the reaper)
 * releases the table's reference.
 */
#define O9_MAX_PENDING 512

/* A synchronous call owns its reply channel until both the caller and the
 * pending table release it.  This keeps the channel alive across the actor's
 * send and the caller's receive without a forwarder proc. */
typedef struct O9SyncWait O9SyncWait;
struct O9SyncWait {
	long ref;
	Channel *replyc;
};

static O9SyncWait*
o9_sync_new(void)
{
	O9SyncWait *w;

	w = mallocz(sizeof *w, 1);
	if(w == nil)
		return nil;
	w->ref = 1;	/* owner (caller or router worker); pending adds one */
	w->replyc = chancreate(sizeof(void*), 1);
	if(w->replyc == nil){
		free(w);
		return nil;
	}
	return w;
}

static void
o9_sync_retain(O9SyncWait *w)
{
	if(w != nil)
		o9_atomic_inc(&w->ref);
}

static void
o9_sync_release(O9SyncWait *w)
{
	O9Reply *r;

	if(w == nil)
		return;
	if(o9_atomic_dec(&w->ref) != 0)
		return;
	if(w->replyc != nil){
		while((r = nbrecvp(w->replyc)) != nil)
			o9_reply_free(r);
		chanfree(w->replyc);
	}
	free(w);
}

typedef struct O9Pending O9Pending;
struct O9Pending {
	int active;
	int started;
	int one_shot;
	int tid;
	Channel *replyc;
	void *dispatch_chan;
	void *inst;
	O9Task *task;
	O9SyncWait *sync;
};

static O9Pending o9_pending[O9_MAX_PENDING];
static Lock o9_pending_lock;
static int o9_reaper_started;

static void
o9_reaper_proc(void *v)
{
	int i, j, dead, one_shot, tid;
	Channel *replyc;
	void *dispatch_chan, *inst;
	O9Task *task;
	O9SyncWait *sync;
	O9Reply *r;

	(void)v;
	for(;;){
		sleep(5);
		for(;;){
			dead = 0;
			replyc = nil;
			dispatch_chan = nil;
			inst = nil;
			task = nil;
			sync = nil;
			one_shot = 0;

			lock(&o9_pending_lock);
			for(i = 0; i < O9_MAX_PENDING; i++){
				if(!o9_pending[i].active)
					continue;
				/* Only check threadpid after the actor proc has reached
				 * o9_actor_enter (or if proccreate itself failed with tid < 0).
				 * On Harvey, a newly forked proc has p->pid == -1 until
				 * _schedinit runs on the child proc. */
				tid = o9_tid_for_chan(o9_pending[i].dispatch_chan);
				if(tid > 0){
					o9_pending[i].tid = tid;
					o9_pending[i].started = 1;
				} else if(o9_pending[i].started || o9_pending[i].tid < 0){
					tid = o9_pending[i].tid;
				} else {
					tid = 0;
				}
				if(tid < 0 || (tid > 0 && threadpid(tid) < 0)){
					dead = 1;
					one_shot = o9_pending[i].one_shot;
					replyc = o9_pending[i].replyc;
					dispatch_chan = o9_pending[i].dispatch_chan;
					inst = o9_pending[i].inst;
					task = o9_pending[i].task;
					sync = o9_pending[i].sync;
					o9_pending[i].active = 0;
					o9_pending[i].started = 0;
					o9_pending[i].tid = 0;
					o9_pending[i].replyc = nil;
					o9_pending[i].dispatch_chan = nil;
					o9_pending[i].inst = nil;
					o9_pending[i].task = nil;
					o9_pending[i].sync = nil;
					if(dispatch_chan != nil && tid > 0){
						for(j = 0; j < O9_MAX_PENDING; j++){
							if(o9_pending[j].active && o9_pending[j].dispatch_chan == dispatch_chan){
								o9_pending[j].tid = tid;
								o9_pending[j].started = 1;
							}
						}
					}
					break;
				}
			}
			unlock(&o9_pending_lock);
			if(!dead)
				break;

			r = mallocz(sizeof(O9Reply), 1);
			if(r != nil){
				r->ok = 0;
				r->err = "actor exited without reply";
				if(nbsendp(replyc, r) < 0)
					o9_reply_free(r);
			}
			if(task != nil)
				o9_task_close(task);
			if(sync != nil)
				o9_sync_release(sync);
			o9_dag_actor_exit(dispatch_chan);
			if(one_shot){
				if(dispatch_chan != nil)
					chanfree(dispatch_chan);
				free(inst);
			}
		}
	}
}

static void
o9_reaper_ensure(void)
{
	int start;

	start = 0;
	lock(&o9_pending_lock);
	if(!o9_reaper_started){
		o9_reaper_started = 1;
		start = 1;
	}
	unlock(&o9_pending_lock);
	if(start)
		proccreate(o9_reaper_proc, nil, 8192);
}

int
o9_pending_register(int tid, void *replyc, void *dispatch_chan,
                    void *inst, int one_shot, void *task, void *syncv)
{
	int i, slot, started, ctid;
	O9SyncWait *sync;

	if(replyc == nil)
		return -1;
	sync = syncv;
	started = 0;
	ctid = o9_tid_for_chan(dispatch_chan);
	if(ctid > 0){
		tid = ctid;
		started = 1;
	}
	if(sync != nil)
		o9_sync_retain(sync);
	o9_reaper_ensure();
	slot = -1;
	lock(&o9_pending_lock);
	for(i = 0; i < O9_MAX_PENDING; i++){
		if(!o9_pending[i].active){
			slot = i;
			o9_pending[i].active = 1;
			o9_pending[i].started = started;
			o9_pending[i].one_shot = one_shot;
			o9_pending[i].tid = tid;
			o9_pending[i].replyc = replyc;
			o9_pending[i].dispatch_chan = dispatch_chan;
			o9_pending[i].inst = inst;
			o9_pending[i].task = task;
			o9_pending[i].sync = sync;
			break;
		}
	}
	unlock(&o9_pending_lock);
	if(slot < 0 && sync != nil)
		o9_sync_release(sync);
	return slot;
}

static void
o9_pending_take(Channel *replyc, O9Task **taskp, O9SyncWait **syncp)
{
	int i;

	*taskp = nil;
	*syncp = nil;
	if(replyc == nil)
		return;
	lock(&o9_pending_lock);
	for(i = 0; i < O9_MAX_PENDING; i++){
		if(o9_pending[i].active && o9_pending[i].replyc == replyc){
			*taskp = o9_pending[i].task;
			*syncp = o9_pending[i].sync;
			o9_pending[i].active = 0;
			o9_pending[i].started = 0;
			o9_pending[i].tid = 0;
			o9_pending[i].replyc = nil;
			o9_pending[i].dispatch_chan = nil;
			o9_pending[i].inst = nil;
			o9_pending[i].task = nil;
			o9_pending[i].sync = nil;
			break;
		}
	}
	unlock(&o9_pending_lock);
}

static void
o9_pending_complete(Channel *replyc)
{
	O9Task *task;
	O9SyncWait *sync;

	o9_pending_take(replyc, &task, &sync);
	if(task != nil)
		o9_task_close(task);
	if(sync != nil)
		o9_sync_release(sync);
}

void
o9_msg_reply(O9Msg *msg, O9Reply *r)
{
	O9Task *task, *ptask;
	O9SyncWait *psync;
	Channel *done, *replyc;
	void *sync;

	if(msg == nil)
		return;
	task = msg->task;
	replyc = msg->replyc;
	sync = msg->sync;
	if(task != nil){
		done = task->done;
		o9_pending_take(done, &ptask, &psync);
		if(done != nil)
			sendp(done, r);
		if(ptask != nil)
			o9_task_close(ptask);
		if(psync != nil)
			o9_sync_release(psync);
	} else if(sync != nil){
		o9_pending_take(replyc, &ptask, &psync);
		if(replyc != nil)
			sendp(replyc, r);
		if(ptask != nil)
			o9_task_close(ptask);
		if(psync != nil)
			o9_sync_release(psync);
	} else if(replyc != nil){
		sendp(replyc, r);
	}
}

char*
o9_state_get(O9State *s, char *col)
{
	const char *v;

	if(s == nil || s->row == nil || col == nil)
		return nil;
	v = tab_get(s->row, col);
	if(v == nil)
		return nil;
	return (char *)v;
}

vlong
o9_state_get_int(O9State *s, char *col)
{
	char *v;

	v = o9_state_get(s, col);
	if(v == nil)
		return 0;
	return strtoll(v, nil, 0);
}

static void
o9_fill_from_buf(o9_AsmTable *table, Biobuf *bp)
{
	char *p, *key, *val, *l;

	while((l = Brdstr(bp, '\n', 1)) != nil){
		p = strchr(l, ':');
		if(p == nil) { free(l); continue; }
		*p++ = 0;
		key = l;
		val = p;

		if(key[0] == 'd'){
			ulong h = strtoul(key+1, nil, 10);
			long off = strtol(val, nil, 10);
			if(table){
				table->data_cache[h & 63].hash = h;
				table->data_cache[h & 63].ptr = (void*)(uintptr)off;
			}
		}
		if(key[0] == 'c'){
			ulong h = strtoul(key+1, nil, 10);
			void *ptr = (void*)strtoul(val, nil, 16);
			if(table){
				table->ctrl_cache[h & 63].hash = h;
				table->ctrl_cache[h & 63].ptr = ptr;
			}
		}
		/* 'seg:' line is informational only — client derives seg tag from srvname */
		free(l);
	}
}

static int
o9_init_client_cache(void *client, char *cachepath, char *srvname, int size)
{
	o9_Object *obj = client;
	o9_AsmTable *table;
	Biobuf *bp;
	char tag[64];
	int fd;

	USED(size);

	if(client == nil || cachepath == nil || srvname == nil)
		return -1;

	strncpy(obj->srvname, srvname, sizeof(obj->srvname)-1);
	obj->srvname[sizeof(obj->srvname)-1] = '\0';
	strncpy(obj->cachepath, cachepath, sizeof(obj->cachepath)-1);
	obj->cachepath[sizeof(obj->cachepath)-1] = '\0';
	table = obj->table;

	fd = open(cachepath, OREAD);
	if(fd < 0) return -1;
	obj->fd = fd;

	if(table == nil) return 0;

	bp = Bfdopen(fd, OREAD);
	if(bp == nil) return -1;

	o9_fill_from_buf(table, bp);

	Bterm(bp);
	close(fd);
	obj->fd = -1;

	/* Map shared memory segment — server creates as o9/<classname> */
	snprint(tag, sizeof tag, "o9/%s", srvname);
#ifdef __GNUC__
	obj->shm_base = nil; /* TODO: Linux SHM support */
#else
	obj->shm_base = segattach(0, nil, tag, 0);
#endif
	if(obj->shm_base == (void*)-1)
		obj->shm_base = nil;	/* fall back to CSP-only dispatch */

	/* Convert data_cache offsets to absolute pointers for Tier 1 access */
	if(obj->shm_base != nil){
		int i;
		for(i = 0; i < 64; i++){
			if(table->data_cache[i].ptr != nil)
				table->data_cache[i].ptr = (char*)obj->shm_base + (uintptr)table->data_cache[i].ptr;
		}
	}

	return 0;
}

int
o9_init_client(void *client, char *srvname, int size)
{
	char path[256];

	if(srvname == nil)
		return -1;
	snprint(path, sizeof path, "/srv/%s/status", srvname);
	return o9_init_client_cache(client, path, srvname, size);
}

int
o9_init_client_path(void *client, char *path, char *srvname, int size)
{
	char cachepath[256];

	if(path == nil || srvname == nil)
		return -1;
	snprint(cachepath, sizeof cachepath, "%s/status", path);
	return o9_init_client_cache(client, cachepath, srvname, size);
}

void
o9_cache_fill(void *client, ulong hash, int is_ctrl)
{
    o9_Object *obj = client;
    char path[256];
    Biobuf *bp;
    int fd;
    void *thunk;

	if(obj == nil || obj->srvname[0] == '\0') return;

	/* Method store first: exact (class, selector) lookup, and the pid-gen
	 * guard means a hit is always a thunk registered by this process.
	 * Misses for older servers fall back to status text. */
	if(is_ctrl && obj->table != nil){
		thunk = o9_method_thunk(obj->srvname, hash);
		if(thunk != nil){
			obj->table->ctrl_cache[hash & 63].hash = hash;
			obj->table->ctrl_cache[hash & 63].ptr = thunk;
			return;
		}
	}

	if(obj->cachepath[0] != '\0')
		strncpy(path, obj->cachepath, sizeof(path)-1);
	else
		snprint(path, sizeof path, "/srv/%s/status", obj->srvname);
	path[sizeof(path)-1] = '\0';
	fd = open(path, OREAD);
	if(fd < 0) return;

	bp = Bfdopen(fd, OREAD);
	if(bp == nil){ close(fd); return; }

	o9_fill_from_buf(obj->table, bp);

	Bterm(bp);
	close(fd);
}

static int
o9_write_full(int fd, uchar *buf, int nbuf)
{
	int n, off;

	off = 0;
	while(off < nbuf){
		n = write(fd, buf + off, nbuf - off);
		if(n <= 0)
			return -1;
		off += n;
	}
	return 0;
}

static int
o9_drain(int fd, int nleft)
{
	uchar tmp[512];
	int n, want;

	while(nleft > 0){
		want = nleft < sizeof tmp ? nleft : sizeof tmp;
		n = read(fd, tmp, want);
		if(n <= 0)
			return -1;
		nleft -= n;
	}
	return 0;
}

static int
o9_9p_rpc(int fd, uchar *tx, int ntx, uchar *rx, int nrx, int want)
{
	u32int size;
	char err[ERRMAX];
	int n, r, elen;

	if(fd < 0 || tx == nil || rx == nil)
		return -1;
	if(o9_write_full(fd, tx, ntx) < 0)
		return -1;
	n = read(fd, rx, nrx);
	if(n <= 0)
		return -1;
	while(n < 4){
		r = read(fd, rx + n, nrx - n);
		if(r <= 0)
			return -1;
		n += r;
	}
	size = GET4(rx);
	if(size < 5)
		return -1;
	if(size > (u32int)nrx){
		while(n < nrx){
			r = read(fd, rx + n, nrx - n);
			if(r <= 0)
				return -1;
			n += r;
		}
		o9_drain(fd, size - nrx);
		return -1;
	}
	while(n < (int)size){
		r = read(fd, rx + n, size - n);
		if(r <= 0)
			return -1;
		n += r;
	}
	if(n < 5)
		return -1;
	if(rx[4] == 107){	/* Rerror */
		err[0] = '\0';
		if(n >= 9){
			elen = GET2(rx+7);
			if(elen > sizeof err - 1)
				elen = sizeof err - 1;
			if(n >= 9+elen){
				memmove(err, rx+9, elen);
				err[elen] = '\0';
			}
		}
		werrstr("%s", err[0] != '\0' ? err : "9P error");
		return -1;
	}
	if(want != 0 && rx[4] != want)
		return -1;
	return size;
}

typedef struct O9SplitRpc O9SplitRpc;
struct O9SplitRpc {
	int fd;
	Channel *done;
};

static void
o9_split_rpc_server(void *v)
{
	O9SplitRpc *s;
	uchar req[64], resp[32];
	int n;

	s = v;
	n = read(s->fd, req, sizeof req);
	if(n <= 0){
		sendul(s->done, 1);
		close(s->fd);
		free(s);
		return;
	}

	PUT4(resp, 19);
	resp[4] = 101;		/* Rversion */
	resp[5] = req[5];
	resp[6] = req[6];
	PUT4(resp+7, 4096);
	PUT2(resp+11, 6);
	memmove(resp+13, "9P2000", 6);

	/* Split across the 4-byte size header and body. */
	if(write(s->fd, resp, 2) != 2 ||
	   (sleep(5), write(s->fd, resp+2, 1) != 1) ||
	   (sleep(5), write(s->fd, resp+3, 16) != 16))
		sendul(s->done, 1);
	else
		sendul(s->done, 0);
	close(s->fd);
	free(s);
}

int
o9_selftest_9p_rpc_split(void)
{
	O9SplitRpc *s;
	Channel *done;
	uchar tx[32], rx[32];
	int p[2], n, bad;

	if(pipe(p) < 0)
		return -1;
	done = chancreate(sizeof(ulong), 1);
	if(done == nil){
		close(p[0]);
		close(p[1]);
		return -1;
	}
	s = mallocz(sizeof *s, 1);
	if(s == nil){
		chanfree(done);
		close(p[0]);
		close(p[1]);
		return -1;
	}
	s->fd = p[1];
	s->done = done;
	proccreate(o9_split_rpc_server, s, 8192);

	PUT4(tx, 19);
	tx[4] = 100;		/* Tversion */
	tx[5] = 0;
	tx[6] = 0;
	PUT4(tx+7, 4096);
	PUT2(tx+11, 6);
	memmove(tx+13, "9P2000", 6);

	n = o9_9p_rpc(p[0], tx, 19, rx, sizeof rx, 101);
	close(p[0]);
	bad = recvul(done);
	chanfree(done);
	if(bad != 0 || n != 19 || rx[4] != 101 || GET4(rx+7) != 4096)
		return -1;
	return 0;
}

static int
o9_9p_walk1(int fd, u32int fid, u32int newfid, char *name)
{
	uchar tx[256], rx[256];
	int n, m;

	if(name == nil)
		return -1;
	n = strlen(name);
	if(n > 200)
		return -1;
	PUT4(tx, 19+n);
	tx[4] = 110;	/* Twalk */
	tx[5] = 0; tx[6] = 0;
	PUT4(tx+7, fid);
	PUT4(tx+11, newfid);
	PUT2(tx+15, 1);
	PUT2(tx+17, n);
	memmove(tx+19, name, n);
	m = o9_9p_rpc(fd, tx, 19+n, rx, sizeof rx, 111);
	return m < 0 ? -1 : 0;
}

static int
o9_9p_open(int fd, u32int fid, int mode)
{
	uchar tx[32], rx[256];
	int n;

	PUT4(tx, 12);
	tx[4] = 112;	/* Topen */
	tx[5] = 0; tx[6] = 0;
	PUT4(tx+7, fid);
	tx[11] = mode;
	n = o9_9p_rpc(fd, tx, 12, rx, sizeof rx, 113);
	return n < 0 ? -1 : 0;
}

static int
o9_9p_clunk(int fd, u32int fid)
{
	uchar tx[16], rx[64];
	int n;

	PUT4(tx, 11);
	tx[4] = 120;	/* Tclunk */
	tx[5] = 0; tx[6] = 0;
	PUT4(tx+7, fid);
	n = o9_9p_rpc(fd, tx, 11, rx, sizeof rx, 121);
	return n < 0 ? -1 : 0;
}

static int
o9_9p_write_bytes_all(int fd, u32int fid, char *data, int ndata)
{
	uchar tx[8192], rx[256];
	uvlong off;
	u32int got;
	int n, m, chunk;

	if(data == nil)
		ndata = 0;
	off = 0;
	while((int)off < ndata){
		chunk = ndata - (int)off;
		if(chunk > (int)sizeof tx - 23)
			chunk = sizeof tx - 23;
		PUT4(tx, 23+chunk);
		tx[4] = 118;	/* Twrite */
		tx[5] = 0; tx[6] = 0;
		PUT4(tx+7, fid);
		PUT4(tx+11, off & 0xffffffffUL);
		PUT4(tx+15, (off >> 32) & 0xffffffffUL);
		PUT4(tx+19, chunk);
		memmove(tx+23, data + (int)off, chunk);
		m = o9_9p_rpc(fd, tx, 23+chunk, rx, sizeof rx, 119);
		if(m < 11)
			return -1;
		got = rx[7] | (rx[8]<<8) | (rx[9]<<16) | (rx[10]<<24);
		if(got == 0 || got > (u32int)chunk)
			return -1;
		off += got;
	}
	return 0;
}

static int
o9_9p_create(int fd, u32int fid, char *name, u32int perm, int mode)
{
	uchar tx[512], rx[256];
	int n, m;

	if(name == nil)
		return -1;
	n = strlen(name);
	if(n > 400)
		return -1;
	PUT4(tx, 18+n);
	tx[4] = 114;	/* Tcreate */
	tx[5] = 0; tx[6] = 0;
	PUT4(tx+7, fid);
	PUT2(tx+11, n);
	memmove(tx+13, name, n);
	PUT4(tx+13+n, perm);
	tx[17+n] = mode;
	m = o9_9p_rpc(fd, tx, 18+n, rx, sizeof rx, 115);
	return m < 0 ? -1 : 0;
}

static int
o9_9p_read_all(int fd, u32int fid, char *buf, int nbuf)
{
	uchar tx[32], rx[8192];
	u32int cnt;
	int n, max;

	if(buf == nil || nbuf <= 0)
		return -1;
	buf[0] = '\0';
	max = nbuf - 1;
	if(max > (int)sizeof rx - 12)
		max = sizeof rx - 12;
	PUT4(tx, 23);
	tx[4] = 116;	/* Tread */
	tx[5] = 0; tx[6] = 0;
	PUT4(tx+7, fid);
	PUT4(tx+11, 0);
	PUT4(tx+15, 0);
	PUT4(tx+19, max);
	n = o9_9p_rpc(fd, tx, 23, rx, sizeof rx, 117);
	if(n < 11)
		return -1;
	cnt = rx[7] | (rx[8]<<8) | (rx[9]<<16) | (rx[10]<<24);
	if(cnt > (u32int)max)
		cnt = max;
	if(n < 11+(int)cnt)
		return -1;
	memmove(buf, rx+11, cnt);
	buf[cnt] = '\0';
	return cnt;
}

static int
o9_9p_read_file_all(int fd, u32int fid, char **out, int *nout)
{
	uchar tx[32], rx[8192];
	char *buf, *nbuf;
	uvlong off;
	u32int cnt;
	int n, cap, len, max;

	if(out == nil || nout == nil)
		return -1;
	*out = nil;
	*nout = 0;
	cap = 8192;
	len = 0;
	buf = malloc(cap);
	if(buf == nil)
		return -1;
	off = 0;
	for(;;){
		max = sizeof rx - 12;
		PUT4(tx, 23);
		tx[4] = 116;	/* Tread */
		tx[5] = 0; tx[6] = 0;
		PUT4(tx+7, fid);
		PUT4(tx+11, off & 0xffffffffUL);
		PUT4(tx+15, (off >> 32) & 0xffffffffUL);
		PUT4(tx+19, max);
		n = o9_9p_rpc(fd, tx, 23, rx, sizeof rx, 117);
		if(n < 11)
			goto bad;
		cnt = rx[7] | (rx[8]<<8) | (rx[9]<<16) | (rx[10]<<24);
		if(cnt == 0)
			break;
		if(cnt > (u32int)max || n < 11+(int)cnt)
			goto bad;
		if(len + (int)cnt + 1 > cap){
			cap = (len + cnt + 1) * 2;
			nbuf = realloc(buf, cap);
			if(nbuf == nil)
				goto bad;
			buf = nbuf;
		}
		memmove(buf + len, rx + 11, cnt);
		len += cnt;
		off += cnt;
		if(len > 4*1024*1024)
			goto bad;
	}
	buf[len] = '\0';
	*out = buf;
	*nout = len;
	return 0;
bad:
	free(buf);
	return -1;
}

static int
o9_tab_remote_name(char *dst, int ndst, char *name)
{
	char *p;
	int n;

	if(dst == nil || ndst <= 0 || name == nil || name[0] == '\0')
		return -1;
	for(p = name; *p != '\0'; p++)
		if(*p == '/' || *p < ' ' || *p == 0177)
			return -1;
	n = strlen(name);
	if(n > 4 && strcmp(name + n - 4, ".tab") == 0)
		snprint(dst, ndst, "%s", name);
	else
		snprint(dst, ndst, "%s.tab", name);
	return 0;
}

static O9Tabula*
o9_tab_open_remote_fd(int fd9p, char *name)
{
	O9String *pathstr;
	O9Tabula *t;
	char *bytes;
	char fname[128], tmp[256];
	u32int expfid, filefid;
	int fd, nbytes, haveexp, havefile;

	if(fd9p < 0 || name == nil)
		return nil;
	t = nil;
	if(o9_tab_remote_name(fname, sizeof fname, name) < 0)
		return nil;
	expfid = 30;
	filefid = 31;
	haveexp = 0;
	havefile = 0;
	bytes = nil;
	if(o9_9p_walk1(fd9p, 1, expfid, "exports") < 0)
		goto out;
	haveexp = 1;
	if(o9_9p_walk1(fd9p, expfid, filefid, fname) < 0)
		goto out;
	havefile = 1;
	if(o9_9p_open(fd9p, filefid, OREAD) < 0)
		goto out;
	if(o9_9p_read_file_all(fd9p, filefid, &bytes, &nbytes) < 0)
		goto out;
	snprint(tmp, sizeof tmp, "/tmp/o9tab.%d.%s", getpid(), fname);
	fd = create(tmp, OWRITE, 0600);
	if(fd < 0)
		goto out;
	if(write(fd, bytes, nbytes) != nbytes){
		close(fd);
		remove(tmp);
		goto out;
	}
	close(fd);
	pathstr = o9_string_from_c(tmp);
	t = o9_tab_open(pathstr);
	o9_string_release(pathstr);
out:
	if(havefile)
		o9_9p_clunk(fd9p, filefid);
	if(haveexp)
		o9_9p_clunk(fd9p, expfid);
	free(bytes);
	return t;
}

O9Tabula*
o9_tab_open_remote(O9String *addr, O9String *name, int distance)
{
	o9_Object obj;
	O9Tabula *t;
	char *caddr, *cname, fname[128];

	if(addr == nil || name == nil)
		return nil;
	t = nil;
	caddr = o9_string_cstr(addr);
	cname = o9_string_cstr(name);
	if(caddr == nil || cname == nil)
		goto out;
	if(o9_tab_remote_name(fname, sizeof fname, cname) < 0)
		goto out;

	memset(&obj, 0, sizeof obj);
	obj.fd = -1;
	if(o9_connect(&obj, caddr, "Tabula", distance) < 0)
		goto out;
	t = o9_tab_open_remote_fd(obj.fd, fname);
	if(t != nil){
		o9_tab_set_remote(t, caddr, fname, distance, obj.fd);
		obj.fd = -1;
	}
	if(obj.fd >= 0)
		close(obj.fd);
out:
	free(caddr);
	free(cname);
	return t;
}

static int
o9_tab_push_remote_fd(int fd9p, char *name, O9Tabula *t)
{
	O9String *bytes;
	char *cbytes;
	char fname[128];
	u32int dirfid, filefid;
	int rv, nbytes, havedir, havefile, fileisdir;

	if(fd9p < 0 || name == nil || t == nil)
		return -1;
	rv = -1;
	cbytes = nil;
	bytes = nil;
	if(o9_tab_remote_name(fname, sizeof fname, name) < 0)
		goto out0;
	bytes = o9_tab_serialize(t);
	if(bytes == nil)
		goto out0;
	cbytes = o9_string_cstr(bytes);
	if(cbytes == nil)
		goto out0;
	nbytes = o9_string_len(bytes);

	dirfid = 40;
	filefid = 41;
	havedir = 0;
	havefile = 0;
	fileisdir = 0;
	if(o9_9p_walk1(fd9p, 1, dirfid, "imports") < 0)
		goto out;
	havedir = 1;
	if(o9_9p_walk1(fd9p, dirfid, filefid, fname) == 0){
		havefile = 1;
		if(o9_9p_open(fd9p, filefid, OWRITE|OTRUNC) < 0)
			goto out;
	} else {
		if(o9_9p_create(fd9p, dirfid, fname, 0666, OWRITE) < 0)
			goto out;
		fileisdir = 1;
	}
	if(o9_9p_write_bytes_all(fd9p, fileisdir ? dirfid : filefid, cbytes, nbytes) < 0)
		goto out;
	rv = 0;
out:
	if(havefile)
		o9_9p_clunk(fd9p, filefid);
	if(havedir)
		o9_9p_clunk(fd9p, dirfid);
out0:
	free(cbytes);
	if(bytes != nil)
		o9_string_release(bytes);
	return rv;
}

int
o9_tab_push_remote(O9String *addr, O9String *name, O9Tabula *t, int distance)
{
	o9_Object obj;
	char *caddr, *cname;
	int rv;

	if(addr == nil || name == nil || t == nil)
		return -1;
	rv = -1;
	caddr = o9_string_cstr(addr);
	cname = o9_string_cstr(name);
	if(caddr == nil || cname == nil)
		goto out;
	memset(&obj, 0, sizeof obj);
	obj.fd = -1;
	if(o9_connect(&obj, caddr, "Tabula", distance) < 0)
		goto out;
	rv = o9_tab_push_remote_fd(obj.fd, cname, t);
	if(obj.fd >= 0)
		close(obj.fd);
out:
	free(caddr);
	free(cname);
	return rv;
}

int
o9_tab_push(O9Tabula *t)
{
	O9String *addr, *name;
	int rv;

	if(t == nil || t->remote_addr == nil || t->remote_name == nil || t->distance < 0)
		return -1;
	if(t->remote_fd >= 0)
		return o9_tab_push_remote_fd(t->remote_fd, t->remote_name, t);
	addr = o9_string_from_c(t->remote_addr);
	name = o9_string_from_c(t->remote_name);
	rv = o9_tab_push_remote(addr, name, t, t->distance);
	o9_string_release(addr);
	o9_string_release(name);
	return rv;
}

int
o9_tab_sync(O9Tabula *t)
{
	O9Tabula *fresh;
	O9String *addr, *name;
	Tab *oldtab;
	TabIter *oldit;
	char *oldpath;

	if(t == nil || t->remote_addr == nil || t->remote_name == nil || t->distance < 0)
		return -1;
	if(t->remote_fd >= 0){
		fresh = o9_tab_open_remote_fd(t->remote_fd, t->remote_name);
	} else {
		addr = o9_string_from_c(t->remote_addr);
		name = o9_string_from_c(t->remote_name);
		fresh = o9_tab_open_remote(addr, name, t->distance);
		o9_string_release(addr);
		o9_string_release(name);
	}
	if(fresh == nil)
		return -1;

	oldtab = t->tab;
	oldit = t->it;
	oldpath = t->path;
	t->tab = fresh->tab;
	t->cur = nil;
	t->it = fresh->it;
	t->path = fresh->path;
	fresh->tab = nil;
	fresh->it = nil;
	fresh->path = nil;
	if(oldit != nil)
		tab_iter_close(oldit);
	if(oldtab != nil){
		o9_tab_discard(oldtab);
		tab_close(oldtab);
	}
	free(oldpath);
	o9_tab_close(fresh);
	return 0;
}

vlong
obj9_msgSendN(void *receiver, char *method, ulong selector, void *args, int nargs)
{
    o9_Object *obj = receiver;
    O9Handle h;
    O9Msg *m;
    O9Reply *r;
    O9SyncWait *w;
    vlong ret;

    if(obj->dispatch_chan != nil){
        if(chanclosing(obj->dispatch_chan) >= 0){
            werrstr("stale object handle");
            o9_set_call_err("stale object handle");
            return 0;
        }
        if(obj->oid[0] != '\0' && obj->gen != 0){
            if(o9_registry_lookup(obj->oid, &h) < 0 ||
               h.gen != obj->gen || h.chan != obj->dispatch_chan){
                werrstr("stale object handle");
                o9_set_call_err("stale object handle");
                return 0;
            }
        }
        if(o9_dag_call_begin(obj->dispatch_chan, obj->oid, method) < 0)
            return 0;
        m = mallocz(sizeof(O9Msg), 1);
        m->sel = selector;
        m->args = args;
        m->nargs = nargs;
        w = o9_sync_new();
        if(w == nil){
            o9_dag_call_end(obj->dispatch_chan);
            free(m);
            werrstr("out of memory");
            o9_set_call_err("out of memory");
            return 0;
        }
        m->replyc = w->replyc;
        m->sync = w;
        m->caller = o9_current_user_c();
        m->blessed = o9_current_user_blessed();
        if(o9_pending_register(0, w->replyc, obj->dispatch_chan, nil, 0, nil, w) < 0){
            o9_sync_release(w);
            o9_dag_call_end(obj->dispatch_chan);
            free(m);
            werrstr("too many pending calls");
            o9_set_call_err("too many pending calls");
            return 0;
        }
        if(sendp(obj->dispatch_chan, m) < 0){
            o9_dag_call_end(obj->dispatch_chan);
            o9_pending_complete(w->replyc);
            o9_sync_release(w);
            free(m);
            werrstr("stale object handle");
            o9_set_call_err("stale object handle");
            return 0;
        }
        r = recvp(w->replyc);
        o9_pending_complete(w->replyc);
        o9_dag_call_end(obj->dispatch_chan);
        if(r == nil){
            werrstr("object method produced no reply");
            o9_set_call_err("object method produced no reply");
            ret = 0;
        } else if(r->err != nil){
            werrstr("%s", r->err);
            o9_set_call_err(r->err);	/* for try: last-call error signal */
            ret = 0;
        } else {
            o9_set_call_err(nil);
            ret = r->ret;
        }
        o9_sync_release(w);
        o9_reply_free(r);
        free(m);
        return ret;
    }

    werrstr("object method dispatch is local-only");
    o9_set_call_err("object method dispatch is local-only");
    return 0;
}

double
obj9_msgSendDoubleN(void *receiver, char *method, ulong selector, void *args, int nargs)
{
    o9_Object *obj = receiver;
    O9Handle h;
    O9Msg *m;
    O9Reply *r;
    O9SyncWait *w;
    double ret;

    ret = 0.0;
    if(obj->dispatch_chan != nil){
        if(chanclosing(obj->dispatch_chan) >= 0){
            werrstr("stale object handle");
            o9_set_call_err("stale object handle");
            return 0.0;
        }
        if(obj->oid[0] != '\0' && obj->gen != 0){
            if(o9_registry_lookup(obj->oid, &h) < 0 ||
               h.gen != obj->gen || h.chan != obj->dispatch_chan){
                werrstr("stale object handle");
                o9_set_call_err("stale object handle");
                return 0.0;
            }
        }
        if(o9_dag_call_begin(obj->dispatch_chan, obj->oid, method) < 0)
            return 0.0;
        m = mallocz(sizeof(O9Msg), 1);
        m->sel = selector;
        m->args = args;
        m->nargs = nargs;
        w = o9_sync_new();
        if(w == nil){
            o9_dag_call_end(obj->dispatch_chan);
            free(m);
            werrstr("out of memory");
            o9_set_call_err("out of memory");
            return 0.0;
        }
        m->replyc = w->replyc;
        m->sync = w;
        m->caller = o9_current_user_c();
        m->blessed = o9_current_user_blessed();
        if(o9_pending_register(0, w->replyc, obj->dispatch_chan, nil, 0, nil, w) < 0){
            o9_sync_release(w);
            o9_dag_call_end(obj->dispatch_chan);
            free(m);
            werrstr("too many pending calls");
            o9_set_call_err("too many pending calls");
            return 0.0;
        }
        if(sendp(obj->dispatch_chan, m) < 0){
            o9_dag_call_end(obj->dispatch_chan);
            o9_pending_complete(w->replyc);
            o9_sync_release(w);
            free(m);
            werrstr("stale object handle");
            o9_set_call_err("stale object handle");
            return 0.0;
        }
        r = recvp(w->replyc);
        o9_pending_complete(w->replyc);
        o9_dag_call_end(obj->dispatch_chan);
        if(r == nil){
            werrstr("object method produced no reply");
            o9_set_call_err("object method produced no reply");
        } else if(r->err != nil){
            werrstr("%s", r->err);
            o9_set_call_err(r->err);
        } else {
            o9_set_call_err(nil);
            ret = r->dret;
        }
        o9_sync_release(w);
        o9_reply_free(r);
        free(m);
        return ret;
    }

    werrstr("object method dispatch is local-only");
    o9_set_call_err("object method dispatch is local-only");
    return 0.0;
}

int
obj9_msgSendObjectN(void *receiver, char *method, ulong selector, void *args,
	int nargs, void *out, uintptr outsiz)
{
    o9_Object *obj = receiver;
    O9Handle h;
    O9Msg *m;
    O9Reply *r;
    O9SyncWait *w;
    int ret;

    if(obj == nil || out == nil || outsiz == 0){
        werrstr("bad object return destination");
        o9_set_call_err("bad object return destination");
        return -1;
    }
    memset(out, 0, outsiz);

    if(obj->dispatch_chan != nil){
        if(chanclosing(obj->dispatch_chan) >= 0){
            werrstr("stale object handle");
            o9_set_call_err("stale object handle");
            return -1;
        }
        if(obj->oid[0] != '\0' && obj->gen != 0){
            if(o9_registry_lookup(obj->oid, &h) < 0 ||
               h.gen != obj->gen || h.chan != obj->dispatch_chan){
                werrstr("stale object handle");
                o9_set_call_err("stale object handle");
                return -1;
            }
        }
        if(o9_dag_call_begin(obj->dispatch_chan, obj->oid, method) < 0)
            return -1;
        m = mallocz(sizeof(O9Msg), 1);
        m->sel = selector;
        m->args = args;
        m->nargs = nargs;
        w = o9_sync_new();
        if(w == nil){
            o9_dag_call_end(obj->dispatch_chan);
            free(m);
            werrstr("out of memory");
            o9_set_call_err("out of memory");
            return -1;
        }
        m->replyc = w->replyc;
        m->sync = w;
        m->caller = o9_current_user_c();
        m->blessed = o9_current_user_blessed();
        if(o9_pending_register(0, w->replyc, obj->dispatch_chan, nil, 0, nil, w) < 0){
            o9_sync_release(w);
            o9_dag_call_end(obj->dispatch_chan);
            free(m);
            werrstr("too many pending calls");
            o9_set_call_err("too many pending calls");
            return -1;
        }
        if(sendp(obj->dispatch_chan, m) < 0){
            o9_dag_call_end(obj->dispatch_chan);
            o9_pending_complete(w->replyc);
            o9_sync_release(w);
            free(m);
            werrstr("stale object handle");
            o9_set_call_err("stale object handle");
            return -1;
        }
        r = recvp(w->replyc);
        o9_pending_complete(w->replyc);
        o9_dag_call_end(obj->dispatch_chan);
        ret = -1;
        if(r == nil){
            werrstr("object method produced no reply");
            o9_set_call_err("object method produced no reply");
        } else if(r->err != nil){
            werrstr("%s", r->err);
            o9_set_call_err(r->err);
        } else if(r->retbuf == nil || r->retsz == 0){
            werrstr("object method returned no handle data");
            o9_set_call_err("object method returned no handle data");
        } else if(r->retsz > outsiz){
            werrstr("object method returned oversized handle");
            o9_set_call_err("object method returned oversized handle");
        } else {
            memmove(out, r->retbuf, r->retsz);
            ((o9_Object*)out)->table = nil;	/* copied handles fall back to CSP */
            o9_set_call_err(nil);
            ret = 0;
        }
        o9_sync_release(w);
        o9_reply_free(r);
        free(m);
        return ret;
    }

    werrstr("object returns are local-only");
    o9_set_call_err("object returns are local-only");
    return -1;
}

/* Struct-returning actor method.  The callee fills O9Reply.retbuf; copy it
 * into the caller-owned struct.  Unlike obj9_msgSendObjectN this does not
 * assume the destination is an o9 object handle. */
int
obj9_msgSendStructN(void *receiver, char *method, ulong selector, void *args,
	int nargs, void *out, uintptr outsiz)
{
    o9_Object *obj = receiver;
    O9Handle h;
    O9Msg *m;
    O9Reply *r;
    O9SyncWait *w;
    int ret;

    if(obj == nil || out == nil || outsiz == 0){
        werrstr("bad struct return destination");
        o9_set_call_err("bad struct return destination");
        return -1;
    }
    memset(out, 0, outsiz);

    if(obj->dispatch_chan != nil){
        if(chanclosing(obj->dispatch_chan) >= 0){
            werrstr("stale object handle");
            o9_set_call_err("stale object handle");
            return -1;
        }
        if(obj->oid[0] != '\0' && obj->gen != 0){
            if(o9_registry_lookup(obj->oid, &h) < 0 ||
               h.gen != obj->gen || h.chan != obj->dispatch_chan){
                werrstr("stale object handle");
                o9_set_call_err("stale object handle");
                return -1;
            }
        }
        if(o9_dag_call_begin(obj->dispatch_chan, obj->oid, method) < 0)
            return -1;
        m = mallocz(sizeof(O9Msg), 1);
        m->sel = selector;
        m->args = args;
        m->nargs = nargs;
        w = o9_sync_new();
        if(w == nil){
            o9_dag_call_end(obj->dispatch_chan);
            free(m);
            werrstr("out of memory");
            o9_set_call_err("out of memory");
            return -1;
        }
        m->replyc = w->replyc;
        m->sync = w;
        m->caller = o9_current_user_c();
        m->blessed = o9_current_user_blessed();
        if(o9_pending_register(0, w->replyc, obj->dispatch_chan, nil, 0, nil, w) < 0){
            o9_sync_release(w);
            o9_dag_call_end(obj->dispatch_chan);
            free(m);
            werrstr("too many pending calls");
            o9_set_call_err("too many pending calls");
            return -1;
        }
        if(sendp(obj->dispatch_chan, m) < 0){
            o9_dag_call_end(obj->dispatch_chan);
            o9_pending_complete(w->replyc);
            o9_sync_release(w);
            free(m);
            werrstr("stale object handle");
            o9_set_call_err("stale object handle");
            return -1;
        }
        r = recvp(w->replyc);
        o9_pending_complete(w->replyc);
        o9_dag_call_end(obj->dispatch_chan);
        ret = -1;
        if(r == nil){
            werrstr("object method produced no reply");
            o9_set_call_err("object method produced no reply");
        } else if(r->err != nil){
            werrstr("%s", r->err);
            o9_set_call_err(r->err);
        } else if(r->retbuf == nil || r->retsz == 0){
            werrstr("object method returned no struct data");
            o9_set_call_err("object method returned no struct data");
        } else if(r->retsz > outsiz){
            werrstr("object method returned oversized struct");
            o9_set_call_err("object method returned oversized struct");
        } else {
            memmove(out, r->retbuf, r->retsz);
            o9_set_call_err(nil);
            ret = 0;
        }
        o9_sync_release(w);
        o9_reply_free(r);
        free(m);
        return ret;
    }

    werrstr("struct returns are local-only");
    o9_set_call_err("struct returns are local-only");
    return -1;
}

void*
obj9_msgSend(void *receiver, char *method, ulong selector, void *args)
{
	return (void*)(uintptr)obj9_msgSendN(receiver, method, selector, args, args != nil ? 1 : 0);
}

/* First method-table row matching a method name; the ret column tells
 * send() whether a dispatch result is text or a number. */
static char*
o9_method_ret_type(char *method)
{
	O9MethodStore *s = o9_method_store();
	TabIter *it;
	TabRow *row;
	const char *v;

	if(s == nil || s->tab == nil || method == nil)
		return nil;
	it = tab_search(s->tab, "method", method);
	if(it == nil)
		return nil;
	row = tab_iter_next(it);
	tab_iter_close(it);
	if(row == nil)
		return nil;
	v = tab_get(row, "ret");
	return (char*)v;
}

/* send(handle, line) builtin: code as text for local object handles.
 * Network APIs exchange Tabula data through exports/imports; object
 * method dispatch is intentionally local-only. */
O9String*
o9_send(void *client, O9String *line)
{
	o9_Object *obj = client;
	char buf[1024];
	char *f[16], *v, *ret, *cline;
	vlong args[8], rv;
	int nf, i, nargs;

	if(client == nil || line == nil)
		return nil;
	cline = o9_string_cstr(line);
	if(cline == nil)
		return nil;
	if(obj->dispatch_chan == nil && obj->fd >= 0){
		free(cline);
		return o9_string_take(smprint("error: object method dispatch is local-only; exchange Tabula data over 9P"));
	}
	strncpy(buf, cline, sizeof buf - 1);
	buf[sizeof buf - 1] = '\0';
	free(cline);
	nf = tokenize(buf, f, nelem(f));
	if(nf < 3 || strcmp(f[0], "method") != 0)
		return o9_string_take(smprint("error: send wants 'method <inst> <name> [argN=v ...]'"));
	nargs = 0;
	for(i = 3; i < nf && nargs < nelem(args); i++){
		v = strchr(f[i], '=');
		args[nargs] = strtoll(v != nil ? v+1 : f[i], nil, 0);
		nargs++;
	}
	rv = obj9_msgSendN(obj, f[2], o9_hash(f[2]),
		nargs > 0 ? args : nil, nargs);
	ret = o9_method_ret_type(f[2]);
	if(ret != nil && (strcmp(ret, "string") == 0 || strcmp(ret, "O9String*") == 0)){
		if(rv == 0)
			return o9_string_from_c("");
		return o9_string_retain((O9String*)(uintptr)rv);
	}
	return o9_string_take(smprint("%lld", rv));
}

/*
 * obj9_msgSend_name — compatibility wrapper around counted local dispatch.
 */
void*
obj9_msgSend_name(void *receiver, char *method, ulong selector, void *args)
{
	USED(selector);
	return (void*)(uintptr)obj9_msgSendN(receiver, method, selector, args, args != nil ? 1 : 0);
}

void
o9_ledger_update(void *client, ulong id, int delta)
{
	o9_Object *obj = client;
	USED(id);
	if(obj == nil) return;
	if(delta > 0){
		while(delta--) o9_atomic_inc(&obj->ref);
	} else {
		while(delta++) o9_atomic_dec(&obj->ref);
	}
}

long
o9_ledger_value(void *client, ulong id)
{
	o9_Object *obj = client;
	USED(id);
	if(obj == nil) return 0;
	return obj->ref;
}

void
o9_clunk(int fd)
{
	close(fd);
}

/*
 * o9_connect — dial and 9P handshake for Tabula transport.
 *
 * Distance selects the transport:
 *   near (0) -> IL   (reliable sequenced datagrams, built for 9P; the
 *                     low-latency LAN-realm transport)
 *   far  (1) -> TCP  (wide area)
 * If addr already carries a transport (has a '!' before the host, or is
 * a /srv path), it is dialed as-is.  Otherwise the distance's transport
 * is prepended: "host!service" -> "il!host!service" for near.
 */
int
o9_connect(void *client, char *addr, char *srvname, int distance)
{
	o9_Object *obj = client;
	char dialaddr[256], uname[64], *u;
	uchar buf[256], rbuf[256], *p;
	int fd, n, msize, ulen, alen;

	if(addr == nil) return -1;

	/* Prepend the distance's transport unless one is already given. */
	if(addr[0] == '/' || strncmp(addr, "il!", 3) == 0 ||
	   strncmp(addr, "tcp!", 4) == 0 || strncmp(addr, "net!", 4) == 0){
		snprint(dialaddr, sizeof dialaddr, "%s", addr);
	} else if(distance == 0){
		snprint(dialaddr, sizeof dialaddr, "il!%s", addr);	/* near = IL */
	} else {
		snprint(dialaddr, sizeof dialaddr, "tcp!%s", addr);	/* far = TCP */
	}

	if(addr[0] == '/')
		fd = open(dialaddr, ORDWR);
	else
		fd = dial(dialaddr, nil, nil, nil);
	if(fd < 0) return -1;

	obj->fd = fd;
	if(srvname)
		strncpy(obj->srvname, srvname, sizeof(obj->srvname)-1);

	/* Tversion */
	msize = 4096;
	buf[0] = 0; buf[1] = 0; buf[2] = 0; buf[3] = 0; /* len (fill later) */
	buf[4] = 100; /* Tversion */
	buf[5] = 0; buf[6] = 0; /* tag = 0 */
	PUT4(buf+7, msize);
	n = strlen("9P2000");
	buf[11] = n; buf[12] = 0; /* string len */
	memmove(buf+13, "9P2000", n);
	PUT4(buf, 13+n);
	if(o9_9p_rpc(fd, buf, 13+n, rbuf, sizeof rbuf, 101) < 0)
		goto fail;

	/* Tattach root fid 1. */
	PUT4(buf, 0); /* len */
	buf[4] = 104; /* Tattach */
	buf[5] = 0; buf[6] = 0; /* tag */
	PUT4(buf+7, 1); /* fid */
	PUT4(buf+11, NOFID); /* afid */
	u = getuser();
	if(u == nil || u[0] == '\0')
		u = "none";
	snprint(uname, sizeof uname, "%s", u);
	ulen = strlen(uname);
	alen = 1;
	p = buf + 15;
	PUT2(p, ulen);
	p += 2;
	memmove(p, uname, ulen);
	p += ulen;
	PUT2(p, alen);
	p += 2;
	*p++ = '/';
	PUT4(buf, p - buf);
	if(o9_9p_rpc(fd, buf, p - buf, rbuf, sizeof rbuf, 105) < 0)
		goto fail;

	obj->shm_base = nil;
	obj->table = nil;
	obj->dispatch_chan = nil;
	obj->distance = distance;
	return 0;

fail:
	close(fd);
	obj->fd = -1;
	return -1;
}

/*
 * o9_array_get — read vlong at line index idx from line-based data.
 * Lines are separated by '\\n'. Returns 0 if idx out of range.
 */
vlong
o9_array_get(char *data, vlong idx)
{
	vlong i;
	char *p, *end, *q;
	long v;

	if(data == nil || idx < 0)
		return 0;
	p = data;
	for(i = 0; i < idx; i++){
		p = strchr(p, '\n');
		if(p == nil) return 0;
		p++;
	}
	/* An empty or whitespace-only line is line zero, not the next line.
	 * strtol would otherwise skip the newline and parse the following
	 * entry. */
	q = p;
	while(*q == ' ' || *q == '\t')
		q++;
	if(*q == '\n' || *q == '\0')
		return 0;
	v = strtol(p, &end, 0);
	return (vlong)v;
}

/*
 * o9_array_set — set vlong at line index idx.
 * Always rebuilds the buffer (correct, O(n)).
 */
void
o9_array_set(char **data, vlong idx, vlong val)
{
	char buf[32];
	char *dp, *new, *p, *line;
	vlong i, curlen, newsize;

	if(data == nil) return;
	dp = *data;

	/* Count lines; a trailing newline terminates the last line, it does
	 * not start a new one */
	if(dp == nil || dp[0] == '\0')
		curlen = 0;
	else {
		curlen = 0;
		for(p = dp; *p; p++)
			if(*p == '\n') curlen++;
		if(p[-1] != '\n') curlen++;
	}

	snprint(buf, sizeof buf, "%lld\n", val);

	if(idx < curlen){
		/* Replace — rebuild line by line without mutating the old buffer */
		char *q;
		int linelen;

		newsize = strlen(dp) + strlen(buf) + 2;
		new = mallocz(newsize, 1);
		q = new;
		p = dp;
		for(i = 0; i < curlen; i++){
			line = strchr(p, '\n');
			linelen = line ? line - p : strlen(p);
			if(i == idx){
				memmove(q, buf, strlen(buf));
				q += strlen(buf);
			} else {
				memmove(q, p, linelen);
				q += linelen;
				*q++ = '\n';
			}
			p = line ? line + 1 : p + linelen;
		}
		*q = '\0';
		free(dp);
		*data = new;
	} else {
		/* Extend: pad with empty lines, then append */
		int need = (int)(idx - curlen + 1);
		newsize = (dp ? strlen(dp) : 0) + need * 2 + 32;
		new = mallocz(newsize, 1);
		if(dp)
			strcpy(new, dp);
		else
			new[0] = '\0';
		p = new + strlen(new);
		if(p > new && p[-1] != '\n')
			*p++ = '\n';
		for(i = curlen; i < idx; i++){
			strcpy(p, "\n");
			p++;
		}
		strcpy(p, buf);
		if(dp) free(dp);
		*data = new;
	}
}

/*
 * o9_array_len — count lines in data.
 */
vlong
o9_array_len(char *data)
{
	vlong n;
	char *p;

	if(data == nil || data[0] == '\0') return 0;
	n = 0;
	for(p = data; *p; p++)
		if(*p == '\n') n++;
	if(p[-1] != '\n') n++;
	return n;
}

/*
 * o9_slice_init — initialize slice with element size.
 */
void
o9_slice_init(O9Slice *s, int elemsize)
{
	memset(s, 0, sizeof(O9Slice));
	s->elemsize = elemsize;
}

/*
 * o9_slice_append — append value to slice, expanding cap if needed.
 */
void
o9_slice_append(O9Slice *s, void *val)
{
	if(s->len >= s->cap){
		s->cap = s->cap ? s->cap * 2 : 8;
		s->data = realloc(s->data, s->cap * s->elemsize);
	}
	memmove((char*)s->data + (s->len * s->elemsize), val, s->elemsize);
	s->len++;
}

/*
 * o9_slice_get — get pointer to element at idx.
 */
void*
o9_slice_get(O9Slice *s, vlong idx)
{
	if(idx < 0 || idx >= s->len) return nil;
	return (char*)s->data + (idx * s->elemsize);
}

/*
 * o9_slice_set — copy value to element at idx.
 */
void
o9_slice_set(O9Slice *s, vlong idx, void *val)
{
	if(idx < 0 || idx >= s->len) return;
	memmove((char*)s->data + (idx * s->elemsize), val, s->elemsize);
}

/*
 * o9_slice_setgrow — set element at idx, growing and zero-filling gaps.
 * This backs fixed-looking TyArray syntax (`a[2] = 9`) while keeping the
 * storage representation the same O(1) slice used by List<T>.
 */
void
o9_slice_setgrow(O9Slice *s, vlong idx, void *val)
{
	vlong oldcap, newcap;
	void *ndata;

	if(s == nil || val == nil || idx < 0 || s->elemsize <= 0)
		return;
	if(idx >= s->cap){
		oldcap = s->cap;
		newcap = oldcap > 0 ? oldcap : 8;
		while(idx >= newcap)
			newcap *= 2;
		ndata = realloc(s->data, newcap * s->elemsize);
		if(ndata == nil)
			return;
		s->data = ndata;
		memset((char*)s->data + oldcap * s->elemsize, 0,
			(newcap - oldcap) * s->elemsize);
		s->cap = newcap;
	}
	if(idx >= s->len){
		memset((char*)s->data + s->len * s->elemsize, 0,
			(idx + 1 - s->len) * s->elemsize);
		s->len = idx + 1;
	}
	memmove((char*)s->data + idx * s->elemsize, val, s->elemsize);
}

/*
 * o9_slice_free — free slice data.
 */
void
o9_slice_free(O9Slice *s)
{
	if(s == nil || s->cap < 0) return;
	free(s->data);
}

/*
 * ========================================================================
 * Goose-style Data Stack (O9DataStack)
 * ========================================================================
 */

O9DataStack*
o9_datastack_create(uintptr capacity)
{
	O9DataStack *ds;
	char *buf;

	if(capacity < 1024)
		capacity = 1024;
	capacity = (capacity + 7) & ~7;
	ds = mallocz(sizeof *ds, 1);
	if(ds == nil)
		return nil;
	buf = malloc(capacity);
	if(buf == nil){
		free(ds);
		return nil;
	}
	ds->base = buf;
	ds->top = buf;
	ds->limit = buf + capacity;
	ds->is_growing = 0;
	ds->grow_head = nil;
	return ds;
}

void
o9_datastack_destroy(O9DataStack *ds)
{
	if(ds == nil)
		return;
	if(ds->base != nil)
		free(ds->base);
	free(ds);
}

void*
o9_datastack_mark(O9DataStack *ds)
{
	if(ds == nil)
		return nil;
	return (void*)ds->top;
}

void
o9_datastack_reset(O9DataStack *ds, void *mark)
{
	if(ds == nil || mark == nil)
		return;
	if((char*)mark < ds->base || (char*)mark > ds->limit)
		return;
	ds->top = (char*)mark;
	ds->is_growing = 0;
	ds->grow_head = nil;
}

void*
o9_datastack_alloc(O9DataStack *ds, uintptr size, uintptr align)
{
	char *p;
	uintptr rem;

	if(ds == nil || size == 0)
		return nil;
	if(align == 0)
		align = sizeof(void*);

	p = ds->top;
	rem = (uintptr)p % align;
	if(rem != 0)
		p += align - rem;

	if(p + size > ds->limit)
		return nil;

	if(ds->is_growing){
		ds->is_growing = 0;
		ds->grow_head = nil;
	}

	ds->top = p + size;
	return (void*)p;
}

O9String*
o9_datastack_string(O9DataStack *ds, const char *data, vlong len)
{
	O9String *s;
	char *payload;
	uintptr need;

	if(ds == nil)
		return nil;
	if(len < 0)
		len = data != nil ? strlen(data) : 0;

	need = sizeof(O9String) + len + 1;
	s = (O9String*)o9_datastack_alloc(ds, need, sizeof(void*));
	if(s == nil)
		return nil;

	payload = (char*)(s + 1);
	if(data != nil && len > 0)
		memmove(payload, data, len);
	payload[len] = '\0';

	s->data = payload;
	s->len = len;
	s->ref = -1;
	return s;
}

void
o9_datastack_slice_begin(O9DataStack *ds, O9Slice *s, int elemsize)
{
	char *p;
	uintptr rem;

	if(ds == nil || s == nil || elemsize <= 0)
		return;

	p = ds->top;
	rem = (uintptr)p % sizeof(void*);
	if(rem != 0)
		p += sizeof(void*) - rem;

	ds->top = p;
	s->data = (void*)p;
	s->len = 0;
	s->cap = (ds->limit - p) / elemsize;
	s->elemsize = elemsize;

	ds->is_growing = 1;
	ds->grow_head = s;
}

void*
o9_datastack_slice_push(O9DataStack *ds, O9Slice *s, const void *elem)
{
	char *dest;

	if(ds == nil || s == nil || elem == nil)
		return nil;
	if(!ds->is_growing || ds->grow_head != s)
		return nil;
	if(ds->top + s->elemsize > ds->limit)
		return nil;

	dest = ds->top;
	memmove(dest, elem, s->elemsize);
	ds->top += s->elemsize;
	s->len++;
	return (void*)dest;
}

void
o9_datastack_slice_end(O9DataStack *ds, O9Slice *s)
{
	if(ds == nil || s == nil)
		return;
	if(ds->is_growing && ds->grow_head == s){
		s->cap = -s->len;
		ds->is_growing = 0;
		ds->grow_head = nil;
	}
}

O9DataStack*
o9_current_datastack(void)
{
	O9ProcCtx *ctx;

	ctx = o9_proc_ctx();
	if(ctx->dstack == nil)
		ctx->dstack = o9_datastack_create(1024 * 1024);
	return ctx->dstack;
}

/*
 * ========================================================================
 * C Interop Scratchpad (O9DataFrame)
 * ========================================================================
 */

void
o9_frame_enter(O9DataFrame *f, O9DataStack *ds)
{
	if(f == nil)
		return;
	if(ds == nil)
		ds = o9_current_datastack();
	f->ds = ds;
	f->mark = ds->top;
	f->sealed = 0;
}

void*
o9_frame_alloc(O9DataFrame *f, uintptr size, uintptr align)
{
	if(f == nil || f->ds == nil)
		return nil;
	return o9_datastack_alloc(f->ds, size, align);
}

char*
o9_frame_scratch_str(O9DataFrame *f, O9String *s)
{
	char *p;
	vlong len;

	if(f == nil || s == nil)
		return "";
	len = o9_string_len(s);
	p = (char*)o9_frame_alloc(f, len + 1, 1);
	if(p == nil)
		return "";
	if(len > 0)
		memmove(p, o9_string_data(s), len);
	p[len] = '\0';
	return p;
}

O9String*
o9_frame_seal_string(O9DataFrame *f, const char *data, vlong len)
{
	O9String *out;
	char *payload;
	uintptr need;

	if(f == nil || f->ds == nil)
		return nil;
	if(len < 0)
		len = data != nil ? strlen(data) : 0;

	need = sizeof(O9String) + len + 1;
	if(f->mark + need > f->ds->limit)
		return nil;

	/* Compact return value down to f->mark: all intermediate scratch is popped! */
	out = (O9String*)f->mark;
	payload = (char*)(out + 1);

	/* Copy payload first using memmove to safely handle any overlap with scratch data */
	if(data != nil && len > 0 && payload != data)
		memmove(payload, data, len);
	payload[len] = '\0';

	out->data = payload;
	out->len = len;
	out->ref = -1;

	f->ds->top = f->mark + need;
	f->sealed = 1;
	return out;
}

void
o9_frame_exit(O9DataFrame *f)
{
	if(f == nil || f->ds == nil)
		return;
	if(!f->sealed){
		o9_datastack_reset(f->ds, f->mark);
	}
}



static void
o9_chan_drop_string(void *p)
{
	O9String *s;

	if(p == nil)
		return;
	s = *(O9String**)p;
	o9_string_release(s);
}

static void
o9_chan_drop_slice(void *p)
{
	O9Slice *s;

	s = (O9Slice*)p;
	if(s != nil)
		free(s->data);
}

O9ChanMsg*
o9_chan_pack(void *src, int n)
{
	O9ChanMsg *m;

	if(n < 0)
		n = 0;
	m = mallocz(sizeof(O9ChanMsg) + n, 1);
	if(m == nil)
		return nil;
	m->n = n;
	if(src != nil && n > 0)
		memmove(m->data, src, n);
	return m;
}

O9ChanMsg*
o9_chan_pack_string(O9String *s)
{
	O9String *r;
	O9ChanMsg *m;

	r = o9_string_retain(s);
	m = o9_chan_pack(&r, sizeof r);
	if(m == nil){
		o9_string_release(r);
		return nil;
	}
	m->drop = o9_chan_drop_string;
	return m;
}

O9ChanMsg*
o9_chan_pack_slice(O9Slice *s)
{
	O9Slice tmp;
	vlong nbytes;
	O9ChanMsg *m;

	memset(&tmp, 0, sizeof tmp);
	if(s != nil){
		tmp.len = s->len;
		tmp.cap = s->len;
		tmp.elemsize = s->elemsize;
		nbytes = tmp.len * tmp.elemsize;
		if(nbytes > 0 && s->data != nil){
			tmp.data = malloc(nbytes);
			if(tmp.data == nil)
				return nil;
			memmove(tmp.data, s->data, nbytes);
		}
	}
	m = o9_chan_pack(&tmp, sizeof tmp);
	if(m == nil){
		free(tmp.data);
		return nil;
	}
	m->drop = o9_chan_drop_slice;
	return m;
}

int
o9_chan_take(O9ChanMsg *m, void *dst, int n)
{
	if(m == nil || dst == nil || n < 0 || n != m->n)
		return -1;
	if(n > 0)
		memmove(dst, m->data, n);
	m->taken = 1;
	return 0;
}

void
o9_chan_free(O9ChanMsg *m)
{
	if(m == nil)
		return;
	if(!m->taken && m->drop != nil)
		m->drop(m->data);
	free(m);
}

static int
o9_dict_cell_size(int n)
{
	return n > 0 ? n : sizeof(void*);
}

void
o9_dict_init_typed(O9Dict *d, int keysz, int valsz, int keykind, int valkind)
{
	if(d == nil)
		return;
	memset(d, 0, sizeof(O9Dict));
	d->keysz = o9_dict_cell_size(keysz);
	d->valsz = o9_dict_cell_size(valsz);
	d->keykind = keykind;
	d->valkind = valkind;
}

void
o9_dict_init(O9Dict *d)
{
	o9_dict_init_typed(d, sizeof(O9String*), sizeof(char*),
		O9DICT_STRING, O9DICT_CSTR);
}

static void
o9_dict_defaults(O9Dict *d)
{
	if(d != nil && d->keysz <= 0)
		o9_dict_init(d);
}

static void
o9_dict_cell_drop(int kind, void *cell)
{
	if(cell == nil)
		return;
	switch(kind){
	case O9DICT_STRING:
		o9_string_release(*(O9String**)cell);
		break;
	case O9DICT_CSTR:
		free(*(char**)cell);
		break;
	}
}

static void
o9_dict_cell_copy(int kind, void *dst, void *src, int n)
{
	O9String *os;
	char *cs;

	memset(dst, 0, n);
	if(src == nil)
		return;
	switch(kind){
	case O9DICT_STRING:
		os = *(O9String**)src;
		os = o9_string_retain(os);
		memmove(dst, &os, sizeof os);
		break;
	case O9DICT_CSTR:
		cs = *(char**)src;
		cs = cs != nil ? strdup(cs) : nil;
		memmove(dst, &cs, sizeof cs);
		break;
	default:
		memmove(dst, src, n);
		break;
	}
}

static ulong
o9_dict_hash_bytes(void *s, vlong n)
{
	uchar *p;
	ulong h;
	vlong i;

	if(s == nil)
		return 0;
	p = s;
	h = 5381;
	for(i = 0; i < n; i++)
		h = ((h << 5) + h) + p[i];
	return h & 63;
}

static ulong
o9_dict_hash_cell(O9Dict *d, void *key)
{
	O9String *os;
	char *cs;

	if(d == nil || key == nil)
		return 0;
	switch(d->keykind){
	case O9DICT_STRING:
		os = *(O9String**)key;
		return o9_dict_hash_bytes(o9_string_data(os), o9_string_len(os));
	case O9DICT_CSTR:
		cs = *(char**)key;
		return o9_dict_hash_bytes(cs, cs != nil ? strlen(cs) : 0);
	default:
		return o9_dict_hash_bytes(key, d->keysz);
	}
}

static int
o9_dict_keyeq(O9Dict *d, void *a, void *b)
{
	O9String *as, *bs;
	char *ac, *bc;
	vlong n;

	if(d == nil || a == nil || b == nil)
		return 0;
	switch(d->keykind){
	case O9DICT_STRING:
		as = *(O9String**)a;
		bs = *(O9String**)b;
		n = o9_string_len(as);
		return n == o9_string_len(bs) &&
			memcmp(o9_string_data(as), o9_string_data(bs), n) == 0;
	case O9DICT_CSTR:
		ac = *(char**)a;
		bc = *(char**)b;
		if(ac == nil || bc == nil)
			return ac == bc;
		return strcmp(ac, bc) == 0;
	default:
		return memcmp(a, b, d->keysz) == 0;
	}
}

void*
o9_dict_getp(O9Dict *d, void *key)
{
	O9DictEntry *e;

	if(d == nil || key == nil)
		return nil;
	o9_dict_defaults(d);
	for(e = d->buckets[o9_dict_hash_cell(d, key)]; e; e = e->next)
		if(o9_dict_keyeq(d, e->key, key))
			return e->val;
	return nil;
}

int
o9_dict_getv(O9Dict *d, void *key, void *out)
{
	void *p;

	if(out == nil)
		return 0;
	o9_dict_defaults(d);
	memset(out, 0, d != nil ? d->valsz : 0);
	p = o9_dict_getp(d, key);
	if(p == nil)
		return 0;
	memmove(out, p, d->valsz);
	return 1;
}

void
o9_dict_setv(O9Dict *d, void *key, void *val)
{
	ulong h;
	O9DictEntry *e;

	if(d == nil || key == nil)
		return;
	o9_dict_defaults(d);
	h = o9_dict_hash_cell(d, key);
	for(e = d->buckets[h]; e; e = e->next){
		if(o9_dict_keyeq(d, e->key, key)){
			o9_dict_cell_drop(d->valkind, e->val);
			o9_dict_cell_copy(d->valkind, e->val, val, d->valsz);
			return;
		}
	}
	e = mallocz(sizeof(O9DictEntry), 1);
	if(e == nil)
		return;
	e->key = mallocz(d->keysz, 1);
	e->val = mallocz(d->valsz, 1);
	if(e->key == nil || e->val == nil){
		free(e->key);
		free(e->val);
		free(e);
		return;
	}
	o9_dict_cell_copy(d->keykind, e->key, key, d->keysz);
	o9_dict_cell_copy(d->valkind, e->val, val, d->valsz);
	e->next = d->buckets[h];
	d->buckets[h] = e;
}

int
o9_dict_hask(O9Dict *d, void *key)
{
	return o9_dict_getp(d, key) != nil;
}

void*
o9_dict_getsk(O9Dict *d, O9String *key)
{
	O9String *k;

	k = key;
	return o9_dict_getp(d, &k);
}

static void
o9_dict_int_key(O9Dict *d, vlong key, void *out, int nout)
{
	int n;

	memset(out, 0, nout);
	if(d == nil)
		return;
	n = d->keysz;
	if(n > (int)sizeof key)
		n = sizeof key;
	if(n > nout)
		n = nout;
	memmove(out, &key, n);
}

void*
o9_dict_geti(O9Dict *d, vlong key)
{
	uchar buf[16];

	o9_dict_defaults(d);
	o9_dict_int_key(d, key, buf, sizeof buf);
	return o9_dict_getp(d, buf);
}

int
o9_dict_hasi(O9Dict *d, vlong key)
{
	return o9_dict_geti(d, key) != nil;
}

void*
o9_dict_getd(O9Dict *d, double key)
{
	uchar buf[16];
	int n;

	o9_dict_defaults(d);
	memset(buf, 0, sizeof buf);
	if(d == nil)
		return nil;
	n = d->keysz;
	if(n > (int)sizeof key)
		n = sizeof key;
	if(n > (int)sizeof buf)
		n = sizeof buf;
	memmove(buf, &key, n);
	return o9_dict_getp(d, buf);
}

int
o9_dict_hasd(O9Dict *d, double key)
{
	return o9_dict_getd(d, key) != nil;
}

void*
o9_dict_gets(O9Dict *d, O9String *key)
{
	O9String *k;
	void *p;

	k = key;
	p = o9_dict_getp(d, &k);
	if(p == nil)
		return nil;
	if(d->valkind == O9DICT_STRING || d->valkind == O9DICT_CSTR ||
	   d->valsz == sizeof(void*))
		return *(void**)p;
	return p;
}

void
o9_dict_sets(O9Dict *d, O9String *key, void *val)
{
	O9String *k, *sv;
	char *cv;
	void *pv;

	k = key;
	o9_dict_defaults(d);
	switch(d->valkind){
	case O9DICT_STRING:
		sv = val;
		o9_dict_setv(d, &k, &sv);
		break;
	case O9DICT_CSTR:
		cv = val;
		o9_dict_setv(d, &k, &cv);
		break;
	default:
		if(d->valsz == sizeof(void*)){
			pv = val;
			o9_dict_setv(d, &k, &pv);
		}else
			o9_dict_setv(d, &k, val);
		break;
	}
}

int
o9_dict_hass(O9Dict *d, O9String *key)
{
	O9String *k;

	k = key;
	return o9_dict_hask(d, &k);
}

void*
o9_dict_get(O9Dict *d, char *key)
{
	O9String tmp;

	if(key == nil)
		return nil;
	memset(&tmp, 0, sizeof tmp);
	tmp.data = key;
	tmp.len = strlen(key);
	tmp.ref = 1;
	return o9_dict_gets(d, &tmp);
}

void
o9_dict_set(O9Dict *d, char *key, void *val)
{
	O9String *tmp;

	if(key == nil)
		return;
	tmp = o9_string_from_c(key);
	if(tmp == nil)
		return;
	o9_dict_sets(d, tmp, val);
	o9_string_release(tmp);
}

int
o9_dict_has(O9Dict *d, char *key)
{
	O9String tmp;

	if(key == nil)
		return 0;
	memset(&tmp, 0, sizeof tmp);
	tmp.data = key;
	tmp.len = strlen(key);
	tmp.ref = 1;
	return o9_dict_hass(d, &tmp);
}

static char*
o9_dict_hex_cell(void *cell, int n)
{
	static char x[] = "0123456789abcdef";
	uchar *p;
	char *s;
	int i;

	s = mallocz(2 + n*2 + 1, 1);
	if(s == nil)
		return strdup("");
	p = cell;
	s[0] = '0';
	s[1] = 'x';
	for(i = 0; i < n; i++){
		s[2+i*2] = x[p[i]>>4];
		s[3+i*2] = x[p[i]&15];
	}
	return s;
}

static char*
o9_dict_cell_text(int kind, void *cell, int n)
{
	O9String *os;
	char *cs;
	vlong iv;
	double dv;

	if(cell == nil)
		return strdup("");
	switch(kind){
	case O9DICT_STRING:
		os = *(O9String**)cell;
		return strdup(o9_string_data(os));
	case O9DICT_CSTR:
		cs = *(char**)cell;
		return strdup(cs != nil ? cs : "");
	case O9DICT_INT:
		iv = 0;
		memmove(&iv, cell, n < (int)sizeof iv ? n : (int)sizeof iv);
		return smprint("%lld", iv);
	case O9DICT_DOUBLE:
		dv = 0;
		memmove(&dv, cell, n < (int)sizeof dv ? n : (int)sizeof dv);
		return smprint("%g", dv);
	default:
		return o9_dict_hex_cell(cell, n);
	}
}

static void
o9_dict_append(char **buf, int *len, int *cap, char *s)
{
	int n, need;
	char *nbuf;

	if(s == nil)
		s = "";
	n = strlen(s);
	need = *len + n + 1;
	if(need > *cap){
		while(*cap < need)
			*cap *= 2;
		nbuf = realloc(*buf, *cap);
		if(nbuf == nil)
			return;
		*buf = nbuf;
	}
	memmove(*buf + *len, s, n);
	*len += n;
	(*buf)[*len] = '\0';
}

char*
o9_dict_serialize(O9Dict *d)
{
	char *buf, *ks, *vs;
	int i, len, cap;
	O9DictEntry *e;

	if(d == nil)
		return strdup("");
	o9_dict_defaults(d);
	cap = 128;
	len = 0;
	buf = mallocz(cap, 1);
	if(buf == nil)
		return strdup("");
	for(i = 0; i < 64; i++){
		for(e = d->buckets[i]; e; e = e->next){
			ks = o9_dict_cell_text(d->keykind, e->key, d->keysz);
			vs = o9_dict_cell_text(d->valkind, e->val, d->valsz);
			o9_dict_append(&buf, &len, &cap, ks);
			o9_dict_append(&buf, &len, &cap, ":");
			o9_dict_append(&buf, &len, &cap, vs);
			o9_dict_append(&buf, &len, &cap, "\n");
			free(ks);
			free(vs);
		}
	}
	return buf;
}

static int
o9_dict_hexval(int c)
{
	if(c >= '0' && c <= '9')
		return c - '0';
	if(c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if(c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

static void
o9_dict_parse_cell(int kind, int n, char *text, void *out)
{
	O9String *os;
	char *cs;
	vlong iv;
	double dv;
	int i, hi, lo, off;
	uchar *p;

	memset(out, 0, n);
	if(text == nil)
		text = "";
	switch(kind){
	case O9DICT_STRING:
		os = o9_string_from_c(text);
		memmove(out, &os, sizeof os);
		break;
	case O9DICT_CSTR:
		cs = strdup(text);
		memmove(out, &cs, sizeof cs);
		break;
	case O9DICT_INT:
		iv = strtoll(text, nil, 0);
		memmove(out, &iv, n < (int)sizeof iv ? n : (int)sizeof iv);
		break;
	case O9DICT_DOUBLE:
		dv = strtod(text, nil);
		memmove(out, &dv, n < (int)sizeof dv ? n : (int)sizeof dv);
		break;
	default:
		p = out;
		off = strncmp(text, "0x", 2) == 0 ? 2 : 0;
		for(i = 0; i < n && text[off+i*2] && text[off+i*2+1]; i++){
			hi = o9_dict_hexval(text[off+i*2]);
			lo = o9_dict_hexval(text[off+i*2+1]);
			if(hi < 0 || lo < 0)
				break;
			p[i] = (hi << 4) | lo;
		}
		break;
	}
}

void
o9_dict_deserialize(O9Dict *d, char *buf)
{
	char *l, *next, *p, *key, *val;

	if(d == nil || buf == nil)
		return;
	o9_dict_defaults(d);
	key = mallocz(d->keysz, 1);
	val = mallocz(d->valsz, 1);
	if(key == nil || val == nil){
		free(key);
		free(val);
		return;
	}
	for(l = buf; *l; l = next){
		next = strchr(l, '\n');
		if(next)
			*next++ = '\0';
		else
			next = l + strlen(l);
		p = strchr(l, ':');
		if(p == nil)
			continue;
		*p++ = '\0';
		o9_dict_parse_cell(d->keykind, d->keysz, l, key);
		o9_dict_parse_cell(d->valkind, d->valsz, p, val);
		o9_dict_setv(d, key, val);
		o9_dict_cell_drop(d->keykind, key);
		o9_dict_cell_drop(d->valkind, val);
	}
	free(key);
	free(val);
}

void
o9_dict_free(O9Dict *d)
{
	int i;
	O9DictEntry *e, *next;

	if(d == nil)
		return;
	o9_dict_defaults(d);
	for(i = 0; i < 64; i++){
		for(e = d->buckets[i]; e; e = next){
			next = e->next;
			o9_dict_cell_drop(d->keykind, e->key);
			o9_dict_cell_drop(d->valkind, e->val);
			free(e->key);
			free(e->val);
			free(e);
		}
		d->buckets[i] = nil;
	}
}

/* =========================================================================
 * Async 9P Router / Mini CSP Backplane
 * ========================================================================= */

#define O9_MAX_OBJECTS 256

typedef struct O9ObjEntry O9ObjEntry;
struct O9ObjEntry {
	u32int gen;
	int active;
	char class[64];
	char oid[64];
	void *inst;
	Channel *dispatch_chan;
	void *mb;
};

static struct {
	Lock lk;
	O9ObjEntry entries[O9_MAX_OBJECTS];
	int hash_tab[O9_MAX_OBJECTS];
	int inited;
} o9_objtab;

static u32int
o9_objtab_register(char *class, char *oid, void *inst, Channel *dispatch_chan)
{
	int i, step, h, free_slot, slot_idx;
	u32int handle;

	if(class == nil || oid == nil)
		return 0;

	lock(&o9_objtab.lk);
	if(!o9_objtab.inited){
		for(i = 0; i < O9_MAX_OBJECTS; i++)
			o9_objtab.hash_tab[i] = -1;
		o9_objtab.inited = 1;
	}

	h = (int)((o9_hash(class) ^ o9_hash(oid)) & (O9_MAX_OBJECTS - 1));
	free_slot = -1;
	for(step = 0; step < O9_MAX_OBJECTS; step++){
		slot_idx = (h + step) & (O9_MAX_OBJECTS - 1);
		i = o9_objtab.hash_tab[slot_idx];
		if(i == -1){
			if(free_slot < 0)
				free_slot = slot_idx;
			break;
		}
		if(i == -2){
			if(free_slot < 0)
				free_slot = slot_idx;
			continue;
		}
		if(o9_objtab.entries[i].active &&
		   strcmp(o9_objtab.entries[i].class, class) == 0 &&
		   strcmp(o9_objtab.entries[i].oid, oid) == 0){
			if(inst != nil)
				o9_objtab.entries[i].inst = inst;
			if(dispatch_chan != nil)
				o9_objtab.entries[i].dispatch_chan = dispatch_chan;
			handle = (o9_objtab.entries[i].gen << 16) | (u32int)(i & 0xFFFF);
			unlock(&o9_objtab.lk);
			return handle;
		}
	}

	if(free_slot < 0){
		unlock(&o9_objtab.lk);
		return 0;
	}

	/* Find free entry in entries[] */
	i = -1;
	for(step = 0; step < O9_MAX_OBJECTS; step++){
		if(!o9_objtab.entries[step].active){
			i = step;
			break;
		}
	}
	if(i < 0){
		unlock(&o9_objtab.lk);
		return 0;
	}

	o9_objtab.hash_tab[free_slot] = i;
	o9_objtab.entries[i].gen++;
	if(o9_objtab.entries[i].gen == 0)
		o9_objtab.entries[i].gen = 1;
	o9_objtab.entries[i].active = 1;
	strncpy(o9_objtab.entries[i].class, class, sizeof o9_objtab.entries[i].class - 1);
	o9_objtab.entries[i].class[sizeof o9_objtab.entries[i].class - 1] = '\0';
	strncpy(o9_objtab.entries[i].oid, oid, sizeof o9_objtab.entries[i].oid - 1);
	o9_objtab.entries[i].oid[sizeof o9_objtab.entries[i].oid - 1] = '\0';
	o9_objtab.entries[i].inst = inst;
	o9_objtab.entries[i].dispatch_chan = dispatch_chan;
	o9_objtab.entries[i].mb = nil;
	handle = (o9_objtab.entries[i].gen << 16) | (u32int)(i & 0xFFFF);
	unlock(&o9_objtab.lk);
	return handle;
}

static O9ObjEntry*
o9_objtab_resolve(u32int handle)
{
	int i;
	u32int gen;

	if(handle == 0)
		return nil;
	i = (int)(handle & 0xFFFF);
	gen = handle >> 16;
	if(i < 0 || i >= O9_MAX_OBJECTS)
		return nil;

	/* Direct lockless validation: gen check is atomic */
	if(o9_objtab.entries[i].active && o9_objtab.entries[i].gen == gen)
		return &o9_objtab.entries[i];
	return nil;
}

static void
o9_objtab_unregister(char *class, char *oid)
{
	int step, h, slot_idx, i;

	if(class == nil || oid == nil)
		return;

	lock(&o9_objtab.lk);
	if(!o9_objtab.inited){
		unlock(&o9_objtab.lk);
		return;
	}
	h = (int)((o9_hash(class) ^ o9_hash(oid)) & (O9_MAX_OBJECTS - 1));
	for(step = 0; step < O9_MAX_OBJECTS; step++){
		slot_idx = (h + step) & (O9_MAX_OBJECTS - 1);
		i = o9_objtab.hash_tab[slot_idx];
		if(i == -1)
			break;
		if(i >= 0 && o9_objtab.entries[i].active &&
		   strcmp(o9_objtab.entries[i].class, class) == 0 &&
		   strcmp(o9_objtab.entries[i].oid, oid) == 0){
			o9_objtab.entries[i].active = 0;
			o9_objtab.entries[i].gen++;
			o9_objtab.entries[i].dispatch_chan = nil;
			o9_objtab.entries[i].inst = nil;
			o9_objtab.entries[i].mb = nil;
			o9_objtab.hash_tab[slot_idx] = -2;
			break;
		}
	}
	unlock(&o9_objtab.lk);
}

typedef struct O9Mailbox O9Mailbox;
struct O9Mailbox {
	char target_class[64];
	char oid[64];
	u32int handle;
	Channel *dispatch_chan;
	Channel *replyc;          /* Dedicated pre-allocated duplex reply channel */
	O9RingChannel ring;
	u16int next_tag;
	int worker_running;
	int in_flight;
	int closed;
	O9Mailbox *next;
};

static struct {
	QLock lk;
	O9Mailbox *mailboxes;
} o9_router;

int
o9_tring_submit(O9TRing *ring, const O9Slot *slot)
{
	int ret = -1;
	lock(&ring->lk);
	if((ring->head - ring->tail) < O9_RING_SIZE){
		ring->slots[ring->head & O9_RING_MASK] = *slot;
		ring->head++;
		ret = 0;
	}
	unlock(&ring->lk);
	return ret;
}

int
o9_tring_consume(O9TRing *ring, O9Slot *out)
{
	int ret = 0;
	lock(&ring->lk);
	if(ring->tail != ring->head){
		*out = ring->slots[ring->tail & O9_RING_MASK];
		ring->tail++;
		ret = 1;
	}
	unlock(&ring->lk);
	return ret;
}

int
o9_tring_len(O9TRing *ring)
{
	int len;
	lock(&ring->lk);
	len = (int)(ring->head - ring->tail);
	unlock(&ring->lk);
	return len;
}

int
o9_rring_complete(O9RRing *ring, const O9Comp *comp)
{
	int ret = -1;
	lock(&ring->lk);
	if((ring->head - ring->tail) < O9_RING_SIZE){
		ring->comps[ring->head & O9_RING_MASK] = *comp;
		ring->head++;
		ret = 0;
	}
	unlock(&ring->lk);
	return ret;
}

int
o9_rring_poll(O9RRing *ring, O9Comp *out)
{
	int ret = 0;
	lock(&ring->lk);
	if(ring->tail != ring->head){
		*out = ring->comps[ring->tail & O9_RING_MASK];
		ring->tail++;
		ret = 1;
	}
	unlock(&ring->lk);
	return ret;
}

static O9Mailbox*
o9_router_get_mailbox_locked(char *target_class, char *oid, Channel *dispatch_chan, u32int handle)
{
	O9Mailbox *mb;

	for(mb = o9_router.mailboxes; mb != nil; mb = mb->next){
		if(strcmp(mb->target_class, target_class) == 0 && strcmp(mb->oid, oid) == 0){
			if(dispatch_chan != nil)
				mb->dispatch_chan = dispatch_chan;
			if(handle != 0){
				mb->handle = handle;
				mb->closed = 0;
			}
			if(mb->replyc == nil)
				mb->replyc = chancreate(sizeof(void*), 1);
			return mb;
		}
	}
	mb = mallocz(sizeof(O9Mailbox), 1);
	if(mb == nil)
		return nil;
	strncpy(mb->target_class, target_class != nil ? target_class : "", sizeof mb->target_class - 1);
	mb->target_class[sizeof mb->target_class - 1] = '\0';
	strncpy(mb->oid, oid != nil ? oid : "", sizeof mb->oid - 1);
	mb->oid[sizeof mb->oid - 1] = '\0';
	mb->dispatch_chan = dispatch_chan;
	mb->handle = handle;
	mb->replyc = chancreate(sizeof(void*), 1);
	mb->next = o9_router.mailboxes;
	o9_router.mailboxes = mb;
	return mb;
}

static O9Reply*
o9_router_error_reply(char *error)
{
	O9Reply *reply;

	reply = mallocz(sizeof(O9Reply), 1);
	if(reply != nil)
		reply->err = error;
	return reply;
}

static void
o9_router_fail_request(void *r, O9RouterCompleteFn complete)
{
	O9Slot slot;

	memset(&slot, 0, sizeof slot);
	slot.r = r;
	if(complete != nil)
		complete(&slot, nil);
}

static void
o9_router_worker(void *v)
{
	O9Mailbox *mb = v;
	O9Slot slot;
	O9ObjEntry *ent;
	O9Msg m;
	O9Reply *reply;
	O9Comp comp;
	int send_ok;

	for(;;){
		if(mb->closed)
			break;

		if(!o9_tring_consume(&mb->ring.t_ring, &slot)){
			int idle;
			int got = 0;
			for(idle = 0; idle < 50; idle++){
				if(mb->closed)
					break;
				sleep(0);
				if(o9_tring_consume(&mb->ring.t_ring, &slot)){
					got = 1;
					break;
				}
			}
			if(mb->closed)
				break;
			if(!got){
				qlock(&o9_router.lk);
				if(o9_tring_len(&mb->ring.t_ring) == 0){
					mb->worker_running = 0;
					qunlock(&o9_router.lk);
					break;
				}
				qunlock(&o9_router.lk);
				continue;
			}
		}

		/* Connect descriptor to Object Table */
		ent = o9_objtab_resolve(slot.handle);
		if(ent == nil || ent->dispatch_chan == nil || chanclosing(ent->dispatch_chan) >= 0 || mb->closed){
			reply = o9_router_error_reply("actor terminated");
			comp.tag = slot.tag;
			comp.status = 1;
			comp.reply = reply;
			o9_rring_complete(&mb->ring.r_ring, &comp);
			if(slot.complete != nil)
				slot.complete(&slot, reply);
			if(slot.extra_args != nil)
				free(slot.extra_args);
			continue;
		}

		/* Setup message with dedicated mailbox duplex reply channel */
		memset(&m, 0, sizeof m);
		m.sel = slot.sel;
		m.args = (slot.nargs > 4 && slot.extra_args != nil) ? slot.extra_args : slot.args;
		m.nargs = slot.nargs;
		m.caller = slot.caller;
		m.blessed = (slot.flags & 1);
		m.replyc = mb->replyc;
		m.sync = nil;
		m.task = nil;

		mb->in_flight = 1;

		send_ok = sendp(ent->dispatch_chan, &m);
		if(send_ok < 0){
			reply = o9_router_error_reply("actor terminated");
		}else{
			reply = recvp(mb->replyc);
			if(reply == nil)
				reply = o9_router_error_reply("actor terminated");
		}

		mb->in_flight = 0;

		/* Push completion to R-ring */
		comp.tag = slot.tag;
		comp.status = (reply != nil && reply->err == nil) ? 0 : 1;
		comp.reply = reply;
		o9_rring_complete(&mb->ring.r_ring, &comp);

		/* Complete the 9P request */
		if(slot.complete != nil)
			slot.complete(&slot, reply);
		if(slot.extra_args != nil)
			free(slot.extra_args);
	}

	qlock(&o9_router.lk);
	mb->worker_running = 0;
	if(!mb->closed && o9_tring_len(&mb->ring.t_ring) > 0){
		mb->worker_running = 1;
		proccreate(o9_router_worker, mb, 32768);
	}
	qunlock(&o9_router.lk);
}

int
o9_router_submit(void *r, char *target_class, char *target_oid, void *target_inst,
	void *dispatch_chan, ulong sel, vlong *args, int nargs,
	char *caller, int blessed, O9RouterCompleteFn complete, void *aux)
{
	O9Slot slot;
	O9Mailbox *mb;
	Channel *dc = dispatch_chan;
	u32int handle;
	int idx;

	if(dc == nil || chanclosing(dc) >= 0){
		o9_router_fail_request(r, complete);
		return -1;
	}

	handle = o9_objtab_register(target_class, target_oid, target_inst, dc);
	if(handle == 0){
		o9_router_fail_request(r, complete);
		return -1;
	}

	memset(&slot, 0, sizeof slot);
	slot.r = r;
	slot.handle = handle;
	slot.sel = sel;
	slot.flags = blessed ? 1 : 0;
	slot.nargs = nargs;
	if(nargs > 0 && args != nil){
		if(nargs <= 4){
			memmove(slot.args, args, sizeof(vlong) * nargs);
		}else{
			slot.extra_args = mallocz(sizeof(vlong) * nargs, 1);
			if(slot.extra_args == nil){
				o9_router_fail_request(r, complete);
				return -1;
			}
			memmove(slot.extra_args, args, sizeof(vlong) * nargs);
		}
	}
	if(caller != nil){
		strncpy(slot.caller, caller, sizeof slot.caller - 1);
		slot.caller[sizeof slot.caller - 1] = '\0';
	}
	if(target_class != nil){
		strncpy(slot.target_class, target_class, sizeof slot.target_class - 1);
		slot.target_class[sizeof slot.target_class - 1] = '\0';
	}
	if(target_oid != nil){
		strncpy(slot.target_oid, target_oid, sizeof slot.target_oid - 1);
		slot.target_oid[sizeof slot.target_oid - 1] = '\0';
	}
	slot.complete = complete;
	slot.aux = aux;

	qlock(&o9_router.lk);
	idx = (int)(handle & 0xFFFF);
	mb = o9_objtab.entries[idx].mb;
	if(mb == nil || mb->closed){
		mb = o9_router_get_mailbox_locked(target_class, target_oid, dc, handle);
		if(mb != nil)
			o9_objtab.entries[idx].mb = mb;
	}else{
		if(dc != nil)
			mb->dispatch_chan = dc;
		mb->handle = handle;
	}

	if(mb == nil || mb->closed){
		qunlock(&o9_router.lk);
		if(slot.extra_args != nil)
			free(slot.extra_args);
		o9_router_fail_request(r, complete);
		return -1;
	}

	slot.tag = mb->next_tag++;
	if(o9_tring_submit(&mb->ring.t_ring, &slot) < 0){
		qunlock(&o9_router.lk);
		if(slot.extra_args != nil)
			free(slot.extra_args);
		o9_router_fail_request(r, complete);
		return -1;
	}

	if(!mb->worker_running){
		mb->worker_running = 1;
		if(proccreate(o9_router_worker, mb, 32768) < 0){
			mb->worker_running = 0;
			o9_tring_consume(&mb->ring.t_ring, &slot);
			qunlock(&o9_router.lk);
			if(slot.extra_args != nil)
				free(slot.extra_args);
			o9_router_fail_request(r, complete);
			return -1;
		}
	}
	qunlock(&o9_router.lk);
	return 0;
}

void
o9_router_unregister_actor(char *target_class, char *oid)
{
	O9Mailbox *mb;
	O9Slot slot;
	O9Reply *reply;

	if(target_class == nil || oid == nil)
		return;

	o9_objtab_unregister(target_class, oid);

	qlock(&o9_router.lk);
	for(mb = o9_router.mailboxes; mb != nil; mb = mb->next){
		if(strcmp(mb->target_class, target_class) == 0 && strcmp(mb->oid, oid) == 0){
			mb->closed = 1;
			mb->dispatch_chan = nil;
			if(mb->in_flight && mb->replyc != nil){
				reply = o9_router_error_reply("actor terminated");
				nbsendp(mb->replyc, reply);
			}
			while(o9_tring_consume(&mb->ring.t_ring, &slot)){
				reply = o9_router_error_reply("actor terminated");
				if(slot.complete != nil)
					slot.complete(&slot, reply);
				if(slot.extra_args != nil)
					free(slot.extra_args);
			}
			break;
		}
	}
	qunlock(&o9_router.lk);
}

int
o9_router_dump(char *buf, int nbuf)
{
	O9Mailbox *mb;
	char *p, *ep;
	int n;

	if(buf == nil || nbuf <= 0)
		return 0;
	p = buf;
	ep = buf + nbuf;
	qlock(&o9_router.lk);
	for(mb = o9_router.mailboxes; mb != nil && p < ep; mb = mb->next){
		p = seprint(p, ep, "%s.%s\tin_flight=%d\tqueued=%d\n",
			mb->target_class, mb->oid, mb->in_flight, o9_tring_len(&mb->ring.t_ring));
	}
	qunlock(&o9_router.lk);
	n = (int)(p - buf);
	return n;
}
