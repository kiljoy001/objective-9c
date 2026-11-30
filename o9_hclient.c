#include <u.h>
#include <libc.h>
#include "o9_hclient.h"
#include "o9_hyperbee.h"

void randombytes(u8*, u64);

static int
get24(u8 *p)
{
	return p[0] | p[1] << 8 | p[2] << 16;
}

static int
readall(int fd, u8 *p, int n)
{
	int m, off;

	for(off = 0; off < n; off += m){
		m = read(fd, p + off, n - off);
		if(m <= 0)
			return -1;
	}
	return 0;
}

static int
readframe(int fd, u8 *buf, int max)
{
	u8 hdr[3];
	int n;

	if(readall(fd, hdr, 3) < 0)
		return -1;
	n = get24(hdr);
	if(n < 0 || n + 3 > max)
		return -1;
	memmove(buf, hdr, 3);
	if(readall(fd, buf + 3, n) < 0)
		return -1;
	return n + 3;
}

static int
writeall(int fd, u8 *p, int n)
{
	int m, off;

	for(off = 0; off < n; off += m){
		m = write(fd, p + off, n - off);
		if(m <= 0)
			return -1;
	}
	return 0;
}

static void
pmwrite(void *ctx, u8 *buf, int len)
{
	HXHyper *h;
	u8 *frame;
	int n;

	h = ctx;
	frame = mallocz(len + 32, 1);
	if(frame == nil)
		sysfatal("hyperclient: %r");
	n = ns_write(&h->ns, frame, buf, len);
	if(n < 0 || writeall(h->fd, frame, n) < 0)
		sysfatal("hyperclient write: %r");
	free(frame);
}

int
hcx_pump(HXHyper *h)
{
	int n, tag;

	n = readframe(h->fd, h->buf, sizeof h->buf);
	if(n < 0)
		return -1;
	n = ns_read(&h->ns, h->msg, h->buf, n, &tag);
	if(n < 0)
		return -1;
	return pm_recv(&h->pm, h->msg, n);
}

static int
pumpcb(void *ctx)
{
	return hcx_pump(ctx);
}

static HXCore*
corefor(HXHyper *h, PMChan *c)
{
	if(c->idlen != 32)
		return nil;
	if(memcmp(c->id, h->drive.meta.discovery, 32) == 0)
		return &h->drive.meta;
	if(memcmp(c->id, h->drive.blob.discovery, 32) == 0)
		return &h->drive.blob;
	return nil;
}

static void
onopen(void *ctx, PMChan *c, u8 *hs, int hslen)
{
	HXHyper *h;
	HXCore *core;

	h = ctx;
	core = corefor(h, c);
	if(core == nil)
		return;
	if(hx_onopen(core, c, hs, hslen) < 0){
		snprint(h->err, sizeof h->err, "%s", core->err);
		return;
	}
	c->userdata = core;
}

static void
onmsg(void *ctx, PMChan *c, int type, u8 *buf, int len)
{
	HXCore *core;

	USED(ctx);
	core = c->userdata;
	if(core != nil)
		hx_onmsg(core, c, type, buf, len);
}

int
hcx_dial(HXHyper *h, char *addr)
{
	u8 seed[32];
	int n, fd;

	memset(h, 0, sizeof *h);
	randombytes(seed, sizeof seed);
	fd = dial(addr, nil, nil, nil);
	if(fd < 0){
		snprint(h->err, sizeof h->err, "dial %s: %r", addr);
		return -1;
	}
	h->fd = fd;
	ns_init(&h->ns, 1, seed, nil);
	memset(seed, 0, sizeof seed);
	if(ns_write_handshake(&h->ns, h->buf, &n) < 0 || writeall(fd, h->buf, n) < 0)
		goto fail;
	if(readframe(fd, h->buf, sizeof h->buf) < 0
	|| ns_read_handshake(&h->ns, h->buf, get24(h->buf) + 3) < 0)
		goto fail;
	if(ns_write_handshake(&h->ns, h->buf, &n) < 0 || writeall(fd, h->buf, n) < 0)
		goto fail;
	if(ns_write_id(&h->ns, h->buf, &n) < 0 || writeall(fd, h->buf, n) < 0)
		goto fail;
	if(readframe(fd, h->buf, sizeof h->buf) < 0
	|| ns_read_id(&h->ns, h->buf, get24(h->buf) + 3) < 0)
		goto fail;
	pm_init(&h->pm, pmwrite, h, onopen, onmsg, nil);
	return 0;

fail:
	snprint(h->err, sizeof h->err, "handshake: %r");
	close(fd);
	h->fd = -1;
	return -1;
}

int
hcx_attach(HXHyper *h, u8 *drivekey)
{
	return hcx_attach_enc(h, drivekey, nil);
}

int
hcx_attach_enc(HXHyper *h, u8 *drivekey, u8 *enckey)
{
	return hcx_attach_enc_version(h, drivekey, enckey, 0);
}

int
hcx_attach_enc_version(HXHyper *h, u8 *drivekey, u8 *enckey, uvlong version)
{
	u8 blobkey[32], mk[32], hdrkey[32];
	HXManifest *cm;
	PMChan *pc;
	int tries;

	cm = nil;
	memmove(h->drivekey, drivekey, 32);
	hdv_setup_enc(&h->drive, &h->pm, drivekey, nil, h->ns.hash, enckey);
	if(version != 0)
		hdv_checkout(&h->drive, version);
	h->drive.meta.pump = pumpcb;
	h->drive.meta.pumpctx = h;
	hx_open(&h->drive.meta);

	tries = 0;
	while(h->drive.meta.remoteLength == 0 && !h->drive.meta.failed && tries++ < 1000)
		if(hcx_pump(h) < 0)
			break;
	if(h->drive.meta.remoteLength == 0){
		snprint(h->err, sizeof h->err, "no meta sync: %s", h->drive.meta.err);
		return -1;
	}

	if(h->drive.meta.remoteHasManifest){
		hx_request_manifest(&h->drive.meta);
		tries = 0;
		while(!h->drive.meta.manDone && !h->drive.meta.failed && tries++ < 1000)
			if(hcx_pump(h) < 0)
				break;
		if(!h->drive.meta.manDone){
			snprint(h->err, sizeof h->err, "no manifest: %s", h->drive.meta.err);
			return -1;
		}
		hx_manifest_key(mk, &h->drive.meta.man);
		if(memcmp(mk, drivekey, 32) != 0){
			snprint(h->err, sizeof h->err, "manifest does not match drive key");
			return -1;
		}
		hx_verify_use(&h->drive.meta, &h->drive.meta.man, 0);
		cm = mallocz(sizeof *cm, 1);
		if(cm == nil || hx_content_manifest(&h->drive.meta, cm) < 0){
			snprint(h->err, sizeof h->err, "content manifest");
			free(cm);
			return -1;
		}
		hx_manifest_key(blobkey, cm);
		if(hb_content_feed(&h->drive.meta, hdrkey) < 0
		|| memcmp(hdrkey, blobkey, 32) != 0){
			snprint(h->err, sizeof h->err, "content key mismatch");
			free(cm->signers);
			free(cm);
			return -1;
		}
		memmove(h->contentkey, blobkey, 32);
	} else {
		hx_verify_compat(&h->drive.meta);
		if(hb_content_feed(&h->drive.meta, blobkey) < 0){
			snprint(h->err, sizeof h->err, "no content feed");
			return -1;
		}
		memmove(h->contentkey, blobkey, 32);
	}

	{
		uvlong bv = 0;

		if(version != 0 && hdv_blobversion(&h->drive, &bv) < 0){
			snprint(h->err, sizeof h->err, "blob version");
			return -1;
		}
		hdv_checkoutblob(&h->drive, bv);
		if(version != 0 && bv == 0){
			h->attached = 1;
			return 0;
		}
	}
	hdv_setupblob(&h->drive, &h->pm, blobkey, h->ns.hash);
	if(cm != nil)
		hx_verify_use(&h->drive.blob, cm, 1);
	else
		hx_verify_compat(&h->drive.blob);
	h->drive.blob.pump = pumpcb;
	h->drive.blob.pumpctx = h;
	pc = pm_pending(&h->pm, h->drive.blob.discovery, 32);
	if(pc != nil){
		if(hx_onopen(&h->drive.blob, pc, pc->hs, pc->hslen) < 0){
			snprint(h->err, sizeof h->err, "blob handshake: %s", h->drive.blob.err);
			return -1;
		}
		pc->userdata = &h->drive.blob;
	} else
		hx_open(&h->drive.blob);

	tries = 0;
	while(h->drive.blob.remoteLength == 0 && !h->drive.blob.failed && tries++ < 1000)
		if(hcx_pump(h) < 0)
			break;
	if(h->drive.blob.remoteLength == 0){
		snprint(h->err, sizeof h->err, "no content sync: %s", h->drive.blob.err);
		return -1;
	}
	h->attached = 1;
	return 0;
}

int
hcx_read(HXHyper *h, char *path, u8 **data, int *len)
{
	if(!h->attached)
		return -1;
	if(hdv_get(&h->drive, path, data, len) < 0){
		snprint(h->err, sizeof h->err, "read %s failed", path);
		return -1;
	}
	return 0;
}

int
hcx_readdir(HXHyper *h, char *path, void (*cb)(void*,char*,int), void *ctx)
{
	if(!h->attached)
		return -1;
	if(hdv_list(&h->drive, path, cb, ctx) < 0){
		snprint(h->err, sizeof h->err, "list %s failed", path);
		return -1;
	}
	return 0;
}

void
hcx_close(HXHyper *h)
{
	hx_free(&h->drive.meta);
	hx_free(&h->drive.blob);
	if(h->fd >= 0)
		close(h->fd);
	h->fd = -1;
}
