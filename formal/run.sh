#!/bin/sh
# Replay the Z3 bounds and the TLC models.  Exit non-zero on any surprise.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
jar=${TLA2TOOLS_JAR:-$HOME/.cache/z3-tla-mcp/tla2tools.jar}
fail=0

note() { printf '%s\n' "$*"; }

# ---- Z3 -------------------------------------------------------------------
out=$(z3 -smt2 "$here/z3/bounds.smt2" | grep -E '^(sat|unsat)$' | tr '\n' ' ')
want='unsat sat unsat sat unsat sat unsat sat unsat sat unsat unsat sat unsat unsat unsat unsat unsat '
if [ "$out" = "$want" ]; then
	note 'z3: 12 proved, 6 expected counterexamples'
else
	note "z3: UNEXPECTED sequence: $out"
	fail=1
fi

out=$(z3 -smt2 "$here/z3/encryption.smt2" | grep -E '^(sat|unsat)$' | tr '\n' ' ')
want='unsat unsat unsat sat '
if [ "$out" = "$want" ]; then
	note 'z3: encryption nonce uniqueness 3 proved, 1 expected collision'
else
	note "z3: UNEXPECTED encryption sequence: $out"
	fail=1
fi

out=$(z3 -smt2 "$here/z3/checkout.smt2" | grep -E '^(sat|unsat)$' | tr '\n' ' ')
want='unsat unsat unsat sat sat '
if [ "$out" = "$want" ]; then
	note 'z3: checkout boundaries 3 proved, 2 expected inclusive off-by-one'
else
	note "z3: UNEXPECTED checkout sequence: $out"
	fail=1
fi

out=$(z3 -smt2 "$here/z3/reorg.smt2" | grep -E '^(sat|unsat)$' | tr '\n' ' ')
want='unsat unsat unsat sat sat '
if [ "$out" = "$want" ]; then
	note 'z3: reorg boundaries 3 proved, 2 expected unchecked witnesses'
else
	note "z3: UNEXPECTED reorg sequence: $out"
	fail=1
fi

# ---- TLC -------------------------------------------------------------------
if [ ! -f "$jar" ]; then
	note "tlc: missing $jar (set TLA2TOOLS_JAR)"
	exit 1
fi

tlc() {
	md=$(mktemp -d "${TMPDIR:-/tmp}/o9tlc.XXXXXX")
	java -cp "$jar" tlc2.TLC -deadlock -workers 2 \
		-metadir "$md" "$@" 2>&1
	st=$?
	rm -rf "$md"
	return $st
}

check_ok() {
	name=$1; shift
	if tlc "$@" | grep -q 'No error has been found'; then
		note "tlc: $name ok"
	else
		note "tlc: $name FAILED"
		fail=1
	fi
}

check_violation() {
	name=$1; inv=$2; shift 2
	if tlc "$@" | grep -q "Invariant $inv is violated"; then
		note "tlc: $name violated $inv (as expected)"
	else
		note "tlc: $name did NOT violate $inv"
		fail=1
	fi
}

check_temporal() {
	name=$1; shift
	if tlc "$@" | grep -q 'Temporal properties were violated'; then
		note "tlc: $name violates liveness (as expected)"
	else
		note "tlc: $name did NOT violate liveness"
		fail=1
	fi
}

cd "$here/tla"
check_ok Noise    -config Noise.cfg    Noise.tla
check_ok Protomux -config Protomux.cfg Protomux.tla
check_ok Udx      -config Udx.cfg      Udx.tla
check_ok SeedSessions -config SeedSessions.cfg SeedSessions.tla
check_ok SeedSessionsDeadline -config SeedSessionsDeadline.cfg SeedSessions.tla
check_ok P9Auth   -config P9Auth.cfg   P9Auth.tla
check_ok EncryptedDrive -config EncryptedDrive.cfg EncryptedDrive.tla
check_ok WritableFeed -config WritableFeed.cfg WritableFeed.tla
check_violation ProtomuxBad IdBounded  -config ProtomuxBad.cfg Protomux.tla
check_violation UdxBad      OOOBounded -config UdxBad.cfg      Udx.tla
check_violation P9AuthShared FidHeld   -config P9AuthShared.cfg P9Auth.tla
check_violation EncryptedDriveBad NoPlainWithoutKey -config EncryptedDriveBad.cfg EncryptedDrive.tla
check_temporal  SeedSessionsBad        -config SeedSessionsBad.cfg SeedSessions.tla
check_temporal  WritableFeedBad        -config WritableFeedBad.cfg WritableFeed.tla

if [ "$fail" -ne 0 ]; then
	note 'FAIL'
	exit 1
fi
note 'PASS'
