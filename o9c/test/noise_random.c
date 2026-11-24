/*
 * randombytes shim for the standalone Noise vector test.
 *
 * The runtime gets randombytes from o9_hypercore.c; this test links only
 * the handshake, so provide a deterministic filler (the vectors set their
 * own static and ephemeral keys, so it is never actually used).
 */
#include <u.h>
#include <libc.h>
#include "tweetnacl_p9.h"

void
randombytes(u8 *p, u64 n)
{
	memset(p, 0x5a, n);
}
