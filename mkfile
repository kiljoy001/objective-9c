# root mkfile — build and install o9 toolchain
# Targets:
#   mk            — build o9c compiler + libo9.a
#   mk install    — install o9c, o9.h, libo9.a, stdlib, o9build, and o9proj
#   mk uninstall  — remove files installed by mk install
#   mk clean      — clean build artifacts

</$objtype/mkfile

default:V: o9c libo9.a

STDLIB_MODULES=\
	stdlib/9p.o9\
	stdlib/buffer.o9\
	stdlib/bytes.o9\
	stdlib/cli.o9\
	stdlib/collections.o9\
	stdlib/config.o9\
	stdlib/dat.o9\
	stdlib/dir.o9\
	stdlib/draw.o9\
	stdlib/file.o9\
	stdlib/format.o9\
	stdlib/gemini.o9\
	stdlib/hypercore.o9\
	stdlib/hyperdrive.o9\
	stdlib/io.o9\
	stdlib/log.o9\
	stdlib/math.o9\
	stdlib/namespace.o9\
	stdlib/net.o9\
	stdlib/path.o9\
	stdlib/process.o9\
	stdlib/random.o9\
	stdlib/result.o9\
	stdlib/rune.o9\
	stdlib/service.o9\
	stdlib/string.o9\
	stdlib/sync.o9\
	stdlib/testing.o9\
	stdlib/time.o9\
	stdlib/view.o9\

# === o9c compiler ===
CFILES=\
	o9c/y.tab.$O\
	o9c/o9_type.$O\

GRAMMAR_PARTS=\
	o9c/grammar.d/00-ast-globals.y\
	o9c/grammar.d/01-symbols.y\
	o9c/grammar.d/02-type-helpers.y\
	o9c/grammar.d/03-yacc-decls.y\
	o9c/grammar.d/10-grammar-rules.y\
	o9c/grammar.d/20-ast-construction.y\
	o9c/grammar.d/21-source-map.y\
	o9c/grammar.d/30-lexer.y\
	o9c/grammar.d/40-codegen.y\
	o9c/grammar.d/50-app-facade.y\
	o9c/grammar.d/60-prescan.y\
	o9c/grammar.d/70-typecheck.y\
	o9c/grammar.d/80-ast-dump.y\
	o9c/grammar.d/90-import-resolution.y\
	o9c/grammar.d/91-cdeps.y\
	o9c/grammar.d/92-import-resolution-continued.y\
	o9c/grammar.d/99-main.y\

o9c/grammar.y:	$GRAMMAR_PARTS
	cat $GRAMMAR_PARTS > o9c/grammar.y

o9c/y.tab.h o9c/y.tab.c: o9c/grammar.y o9c/o9_type.h
	cd o9c; yacc -d grammar.y >o9_yacc.$pid >[2=1]; st=$status; cat o9_yacc.$pid; if(! ~ $st '') exit $st; if(grep -s 'conflicts:' o9_yacc.$pid) exit conflicts; rm -f o9_yacc.$pid

o9c/y.tab.$O:	o9c/y.tab.c
	cd o9c; $CC -o y.tab.$O y.tab.c

o9c:V:	$CFILES
	cd o9c; $LD -o o9c y.tab.$O o9_type.$O

# o9_type.o — the live type-builtin table, linked into o9c (above).
o9c/o9_type.$O:	o9c/o9_type.c o9c/o9_type.h
	cd o9c; $CC -o o9_type.$O o9_type.c

ast-test:V:	o9c type-test
	rc ./o9c/test/production_ast.rc

run-test:V:	o9c libo9.a
	rc ./o9c/test/run_e2e.rc

hypercore-test:V:	o9c libo9.a
	rc ./o9c/test/run_hypercore.rc

hypercore-c-test:V:
	rc ./o9c/test/run_hypercore_c.rc

plan9-c-test:V:	o9c libo9.a
	rc ./o9c/test/run_plan9_c.rc

source-map-test:V:	o9c libo9.a
	rc ./o9c/test/run_source_map.rc

ext-test:V:	o9c libo9.a
	rc ./o9c/test/run_ext.rc

export-test:V:	o9c libo9.a
	rc ./o9c/test/run_export.rc

tabula-transport-test:V:	o9c libo9.a
	rc ./o9c/test/run_tabula_transport.rc

session-test:V:	o9c libo9.a
	rc ./o9c/test/run_session.rc

view-test:V:	o9c libo9.a
	rc ./o9c/test/run_view.rc

filetree-test:V:	libo9.a
	$CC -I. -o o9c/test/filetree_test.$O o9c/test/filetree_test.c
	$LD -o o9c/test/filetree_test o9c/test/filetree_test.$O libo9.a /$objtype/lib/libndb.a
	o9c/test/filetree_test

session-stress-test:V:	o9c libo9.a
	rc ./o9c/test/run_session_stress.rc

session-concurrent-test:V:	o9c libo9.a
	mk session-test session-stress-test

queue-saturation-test:V:	o9c libo9.a
	rc ./o9c/test/run_queue_saturation.rc

draw-window-demo:V:	o9c libo9.a
	rc ./o9c/test/run_draw_window.rc

draw-button-demo:V:	o9c libo9.a
	rc ./o9c/test/run_draw_button.rc

draw-textinput-demo:V:	o9c libo9.a
	rc ./o9c/test/run_draw_textinput.rc

draw-table-demo:V:	o9c libo9.a
	rc ./o9c/test/run_draw_table.rc

draw-menu-demo:V:	o9c libo9.a
	rc ./o9c/test/run_draw_menu.rc

draw-scrollbar-demo:V:	o9c libo9.a
	rc ./o9c/test/run_draw_scrollbar.rc

sessreuse-test:V:	o9c libo9.a
	rc ./o9c/test/run_sessreuse.rc

ctlargs-test:V:	o9c libo9.a
	rc ./o9c/test/run_ctlargs.rc

ctlquote-test:V:	o9c libo9.a
	rc ./o9c/test/run_ctlquote.rc

auth-test:V:	o9c libo9.a
	rc ./o9c/test/run_auth.rc

debug-test:V:	o9c libo9.a
	rc ./o9c/test/run_debug.rc

vault-server-test:V:	o9c libo9.a
	rc ./o9c/test/run_vault_server.rc

issue-test:V:	o9c libo9.a
	rc ./o9c/test/run_issue_regressions.rc

function-object-contract-test:V:	o9c libo9.a
	rc ./o9c/test/run_function_object_contract.rc

net-9p-test:V:	o9c libo9.a
	rc ./o9c/test/run_net_9p.rc

type-test:V:	o9c/o9_type.$O
	$CC -I. -Io9c o9c/test/o9_type_test.c
	$LD -o o9c/test/o9_type_test o9_type_test.$O o9c/o9_type.$O
	o9c/test/o9_type_test

# === native unit tests (o9test harness) ===
# o9test is the unit-test library: checks keep running after a failure and
# the run reports every broken check at once, instead of sysfatal stopping
# at the first one. See o9c/test/o9test.h.
O9TESTDIR=o9c/test

o9test.$O:	$O9TESTDIR/o9test.c $O9TESTDIR/o9test.h
	$CC -I. -I$O9TESTDIR -o o9test.$O $O9TESTDIR/o9test.c

# The harness proves itself before anything trusts it: both the passing
# and the failing arm of every check. Expected failure noise from its
# internal scratch runs goes to stderr and is discarded here.
o9test-selftest:V:	o9test.$O
	$CC -I. -I$O9TESTDIR $O9TESTDIR/o9test_selftest.c
	$LD -o $O9TESTDIR/o9test_selftest o9test_selftest.$O o9test.$O
	$O9TESTDIR/o9test_selftest >[2]/dev/null

runtime-helpers-test:V:	libo9.a o9test.$O
	$CC -I. -I$O9TESTDIR $O9TESTDIR/runtime_helpers_test.c
	$LD -o $O9TESTDIR/runtime_helpers_test runtime_helpers_test.$O o9test.$O libo9.a
	$O9TESTDIR/runtime_helpers_test

# These two existed as source but were wired to no target, so nothing ran
# them.
runtime-registry-test:V:	libo9.a
	$CC -I. $O9TESTDIR/runtime_registry_test.c
	$LD -o $O9TESTDIR/runtime_registry_test runtime_registry_test.$O libo9.a
	$O9TESTDIR/runtime_registry_test

runtime-9p-rpc-test:V:	libo9.a
	$CC -I. $O9TESTDIR/runtime_9p_rpc_test.c
	$LD -o $O9TESTDIR/runtime_9p_rpc_test runtime_9p_rpc_test.$O libo9.a
	$O9TESTDIR/runtime_9p_rpc_test

runtime-router-test:V:	libo9.a
	$CC -I. $O9TESTDIR/runtime_router_test.c
	$LD -o $O9TESTDIR/runtime_router_test runtime_router_test.$O libo9.a
	$O9TESTDIR/runtime_router_test

runtime-router-bench:V:	libo9.a
	$CC -I. $O9TESTDIR/runtime_router_bench.c
	$LD -o $O9TESTDIR/runtime_router_bench runtime_router_bench.$O libo9.a
	$O9TESTDIR/runtime_router_bench

# Host/native edge suite: strings, arrays, slices, dicts, channels,
# FileTree ownership/path rules, and Vault.open_tab temporary-file cleanup.
# The host-only CI path uses tools/host_test.sh because it excludes
# o9_view.c (9front File layout); this target is for a native 9front tree.
runtime-edges-test:V:	libo9.a o9test.$O
	$CC -I. -I$O9TESTDIR $O9TESTDIR/host_runtime_test.c
	$LD -o $O9TESTDIR/host_runtime_test host_runtime_test.$O o9test.$O libo9.a
	$O9TESTDIR/host_runtime_test

# Every native unit suite in one target.
unit-test:V:
	mk o9test-selftest
	mk type-test
	mk runtime-helpers-test
	mk runtime-registry-test
	mk runtime-9p-rpc-test
	mk runtime-router-test

invariant-test:V:
	python3 tools/o9invariant.py run --keep-going

o9mutgrid-test:V:	o9c libo9.a
	rc ./o9c/test/run_o9mutgrid.rc

o9mutjournal-test:V:	o9c libo9.a
	rc ./o9c/test/run_o9mutjournal.rc

o9mutreplay-test:V:	o9c libo9.a
	rc ./o9c/test/run_o9mutreplay.rc

o9mutagent-test:V:
	rc ./o9c/test/run_o9mutagent.rc

crap-test:V:	libo9.a
	rc ./o9c/test/run_crap.rc

prop-test:V:	o9c libo9.a
	rc ./o9c/test/run_prop_scalar.rc o9c/test/prop/scalar prop-scalar
	rc ./o9c/test/run_prop_scalar.rc o9c/test/prop/width prop-width
	rc ./o9c/test/run_prop_scalar.rc o9c/test/prop/stdlib prop-stdlib

verify:V:	o9c libo9.a
	mk unit-test
	mk ast-test
	mk plan9-c-test
	mk source-map-test
	mk run-test
	mk prop-test
	mk export-test
	mk tabula-transport-test
	mk session-concurrent-test
	mk queue-saturation-test
	mk ctlargs-test
	mk ctlquote-test
	mk auth-test
	mk debug-test
	mk vault-server-test
	mk issue-test
	mk net-9p-test
	mk crypto-test
	mk tab-test
	mk crap-test

crypto-test:V:	libo9.a
	$CC -I. o9c/test/crypto_test.c
	$LD -o o9c/test/crypto_test crypto_test.$O libo9.a
	o9c/test/crypto_test

tab-test:V:	libo9.a
	$CC -I. -I$LIBTABDIR o9c/test/tab_test.c
	$LD -o o9c/test/tab_test tab_test.$O libo9.a
	o9c/test/tab_test

# Host-side gates.  These are separate from `mk verify` because they use
# plan9port (9c/9l on Linux) and exclude the 9front-only view/facade code;
# native generated-C, facade, auth, and 9vm/hardware tests still belong to
# verify.
compiler-smoke-test:V:	o9c
	python3 tools/o9c_check.py --compiler o9c/o9c --timeout 5

compiler-fuzz-test:V:	o9c
	python3 tools/o9c_check.py --compiler o9c/o9c --timeout 3 --fuzz 100

host-test:V:
	sh tools/host_test.sh

# === runtime library ===
RUNTIME_OBJ=\
	o9_dispatch.$O\
	o9_runtime.$O\
	o9_filetree.$O\
	o9_view.$O\
	o9_tab_discard.$O\
	o9_crypto.$O\
	o9_hypercore.$O\
	o9_hypercore_lang.$O\
	o9_noise.$O\
	o9_secretstream.$O\
	o9_nstream.$O\
	o9_wire.$O\
	o9_protomux.$O\
	o9_hcwire.$O\
	o9_hyperbee.$O\
	o9_hdrive.$O\
	o9_hclient.$O\
	o9_dht.$O\
	o9_udx9.$O\
	o9_punch.$O\
	o9_holepunch.$O\
	o9_hswarm.$O\
	o9_swarmproc.$O\
	o9_seedproc.$O\
	tweetnacl_p9.$O\
	monocypher.$O\

# libtab is a git submodule at ./libtab (see .gitmodules), pinned to a
# commit on its main branch. One library, one set of sources; this used
# to carry a stale vendored snapshot that drifted behind upstream's
# text-encoding fix and the three files it grew (tab_emit, tab_text,
# tab_writer), so a build here was a build against bugs already fixed.
# Capture upstream updates and fixes with:
#   git submodule update --remote libtab      # advance to latest main
#   git add libtab                            # record the new pointer
# A fresh clone needs: git submodule update --init
LIBTABDIR=libtab
LIBTAB_OBJ=\
	libtab_tab_error.$O\
	libtab_tab_create.$O\
	libtab_tab_row.$O\
	libtab_tab_rowmap.$O\
	libtab_tab_iter.$O\
	libtab_tab_codec.$O\
	libtab_tab_open.$O\
	libtab_tab_serialize.$O\
	libtab_tab_persist.$O\
	libtab_tab_emit.$O\
	libtab_tab_text.$O\
	libtab_tab_writer.$O\

# Arch switch: dispatch offsets are pointer-width dependent, so each
# supported platform ships its own o9_dispatch_$objtype.s. Add a new
# platform by dropping o9_dispatch_<objtype>.s next to these; no other
# wiring is needed ($AS/$objtype come from /$objtype/mkfile).
o9_dispatch.$O:	o9_dispatch_$objtype.s
	$AS -o o9_dispatch.$O o9_dispatch_$objtype.s

o9_runtime.$O:	o9_runtime.c o9.h
	$CC -I$LIBTABDIR o9_runtime.c

o9_filetree.$O:	o9_filetree.c o9.h
	$CC o9_filetree.c

o9_view.$O:	o9_view.c o9.h
	$CC o9_view.c

o9_tab_discard.$O:	o9_tab_discard.c
	$CC -I$LIBTABDIR o9_tab_discard.c

o9_crypto.$O:	o9_crypto.c o9.h monocypher.h
	$CC o9_crypto.c

o9_hypercore.$O:	o9_hypercore.c o9_hypercore.h tweetnacl_p9.h monocypher.h
	$CC o9_hypercore.c

o9_hypercore_lang.$O:	o9_hypercore_lang.c o9.h o9_hypercore.h monocypher.h
	$CC o9_hypercore_lang.c

o9_noise.$O:	o9_noise.c o9_noise.h tweetnacl_p9.h monocypher.h
	$CC -DMONO_PLAN9 o9_noise.c

o9_secretstream.$O:	o9_secretstream.c o9_secretstream.h tweetnacl_p9.h monocypher.h
	$CC -DMONO_PLAN9 o9_secretstream.c

o9_nstream.$O:	o9_nstream.c o9_nstream.h o9_noise.h o9_secretstream.h monocypher.h
	$CC -DMONO_PLAN9 o9_nstream.c

o9_wire.$O:	o9_wire.c o9_nstream.h o9_noise.h o9_secretstream.h o9.h monocypher.h
	$CC -DMONO_PLAN9 o9_wire.c

o9_protomux.$O:	o9_protomux.c o9_protomux.h tweetnacl_p9.h
	$CC o9_protomux.c

o9_hcwire.$O:	o9_hcwire.c o9_hcwire.h o9_protomux.h o9_nstream.h o9_hypercore.h tweetnacl_p9.h monocypher.h
	$CC -DMONO_PLAN9 o9_hcwire.c

o9_hyperbee.$O:	o9_hyperbee.c o9_hyperbee.h o9_hcwire.h tweetnacl_p9.h monocypher.h
	$CC -DMONO_PLAN9 o9_hyperbee.c

o9_hdrive.$O:	o9_hdrive.c o9_hdrive.h o9_hcwire.h o9_hyperbee.h tweetnacl_p9.h monocypher.h
	$CC -DMONO_PLAN9 o9_hdrive.c

o9_hclient.$O:	o9_hclient.c o9_hclient.h o9_nstream.h o9_protomux.h o9_hdrive.h
	$CC -DMONO_PLAN9 o9_hclient.c

o9_udx9.$O:	o9_udx9.c o9_udx9.h tweetnacl_p9.h
	$CC o9_udx9.c

o9_punch.$O:	o9_punch.c o9_punch.h o9_dht.h o9_udx9.h
	$CC -DMONO_PLAN9 o9_punch.c

o9_holepunch.$O:	o9_holepunch.c o9_holepunch.h o9_dht.h monocypher.h tweetnacl_p9.h
	$CC -DMONO_PLAN9 o9_holepunch.c

o9_dht.$O:	o9_dht.c o9_dht.h o9_punch.h tweetnacl_p9.h monocypher.h
	$CC -DMONO_PLAN9 o9_dht.c

o9_swarmproc.$O:	o9_swarmproc.c o9_swarmproc.h o9_hswarm.h o9.h monocypher.h
	$CC -DMONO_PLAN9 o9_swarmproc.c

o9_seedproc.$O:	o9_seedproc.c o9_seedproc.h
	$CC o9_seedproc.c

o9hxdrive.$O:	o9hxdrive.c o9_hswarm.h o9_dht.h o9_udx9.h o9_punch.h o9_holepunch.h monocypher.h tweetnacl_p9.h
	$CC -DMONO_PLAN9 o9hxdrive.c

HXWIRELIB=o9_hswarm.$O o9_hypercore.$O o9_noise.$O o9_secretstream.$O \
	o9_nstream.$O o9_protomux.$O o9_hcwire.$O o9_hyperbee.$O \
	o9_hdrive.$O o9_dht.$O o9_udx9.$O o9_punch.$O o9_holepunch.$O \
	tweetnacl_p9.$O monocypher.$O

HXWIREOBJ=o9hxdrive.$O o9_hswarm.$O o9_noise.$O o9_secretstream.$O \
	o9_nstream.$O o9_protomux.$O o9_hcwire.$O o9_hyperbee.$O \
	o9_hdrive.$O o9_dht.$O o9_udx9.$O o9_punch.$O o9_holepunch.$O \
	tweetnacl_p9.$O monocypher.$O

o9hxdrive:V: $HXWIREOBJ
	$LD -o o9hxdrive $HXWIREOBJ /$objtype/lib/libndb.a

o9hxseed.$O:	o9hxseed.c o9_hcwire.h o9_hypercore.h o9_hxseednet.h monocypher.h tweetnacl_p9.h
	$CC -DMONO_PLAN9 o9hxseed.c

o9_hxseednet.$O:	o9_hxseednet.c o9_hxseednet.h o9_hcwire.h o9_dht.h o9_punch.h o9_udx9.h o9_holepunch.h o9_hypercore.h monocypher.h tweetnacl_p9.h
	$CC -DMONO_PLAN9 o9_hxseednet.c

HXSEEDOBJ=o9hxseed.$O o9_hxseednet.$O $HXWIRELIB

o9hxseed:V: $HXSEEDOBJ
	$LD -o o9hxseed $HXSEEDOBJ /$objtype/lib/libndb.a

o9_hswarm.$O:	o9_hswarm.c o9_hswarm.h o9_dht.h o9_udx9.h o9_punch.h o9_holepunch.h o9_noise.h o9_secretstream.h o9_protomux.h o9_hdrive.h o9_hcwire.h monocypher.h tweetnacl_p9.h
	$CC -DMONO_PLAN9 o9_hswarm.c

tweetnacl_p9.$O:	tweetnacl_p9.c tweetnacl_p9.h
	$CC tweetnacl_p9.c

monocypher.$O:	monocypher.c monocypher.h
	$CC -DMONO_PLAN9 monocypher.c

libtab_tab_error.$O:	$LIBTABDIR/tab_error.c $LIBTABDIR/libtab.h $LIBTABDIR/tab_internal.h
	$CC -I$LIBTABDIR -o $target $LIBTABDIR/tab_error.c

libtab_tab_create.$O:	$LIBTABDIR/tab_create.c $LIBTABDIR/libtab.h $LIBTABDIR/tab_internal.h
	$CC -I$LIBTABDIR -o $target $LIBTABDIR/tab_create.c

libtab_tab_row.$O:	$LIBTABDIR/tab_row.c $LIBTABDIR/libtab.h $LIBTABDIR/tab_internal.h
	$CC -I$LIBTABDIR -o $target $LIBTABDIR/tab_row.c

libtab_tab_rowmap.$O:	$LIBTABDIR/tab_rowmap.c $LIBTABDIR/libtab.h $LIBTABDIR/tab_internal.h
	$CC -I$LIBTABDIR -o $target $LIBTABDIR/tab_rowmap.c

libtab_tab_iter.$O:	$LIBTABDIR/tab_iter.c $LIBTABDIR/libtab.h $LIBTABDIR/tab_internal.h
	$CC -I$LIBTABDIR -o $target $LIBTABDIR/tab_iter.c

libtab_tab_codec.$O:	$LIBTABDIR/tab_codec.c $LIBTABDIR/libtab.h $LIBTABDIR/tab_internal.h
	$CC -I$LIBTABDIR -o $target $LIBTABDIR/tab_codec.c

libtab_tab_open.$O:	$LIBTABDIR/tab_open.c $LIBTABDIR/libtab.h $LIBTABDIR/tab_internal.h
	$CC -I$LIBTABDIR -o $target $LIBTABDIR/tab_open.c

libtab_tab_serialize.$O:	$LIBTABDIR/tab_serialize.c $LIBTABDIR/libtab.h $LIBTABDIR/tab_internal.h
	$CC -I$LIBTABDIR -o $target $LIBTABDIR/tab_serialize.c

libtab_tab_persist.$O:	$LIBTABDIR/tab_persist.c $LIBTABDIR/libtab.h $LIBTABDIR/tab_internal.h
	$CC -I$LIBTABDIR -o $target $LIBTABDIR/tab_persist.c

# The three files that arrived with the text-encoding fix and the
# streaming writer. tab_open and tab_serialize call into the first two,
# so they are not optional; tab_writer needs nothing beyond what
# tab_persist already required (rename, fsync, getpid), and its BLAKE2b
# comes from the monocypher.$O already in RUNTIME_OBJ -- the two
# monocypher.h copies differ only in stdint typedef spellings, same
# widths, so the ctx layout matches.
libtab_tab_emit.$O:	$LIBTABDIR/tab_emit.c $LIBTABDIR/libtab.h $LIBTABDIR/tab_internal.h
	$CC -I$LIBTABDIR -o $target $LIBTABDIR/tab_emit.c

libtab_tab_text.$O:	$LIBTABDIR/tab_text.c $LIBTABDIR/libtab.h $LIBTABDIR/tab_internal.h
	$CC -I$LIBTABDIR -o $target $LIBTABDIR/tab_text.c

libtab_tab_writer.$O:	$LIBTABDIR/tab_writer.c $LIBTABDIR/libtab.h $LIBTABDIR/tab_internal.h $LIBTABDIR/monocypher.h
	$CC -DMONO_PLAN9 -I$LIBTABDIR -o $target $LIBTABDIR/tab_writer.c

libo9.a:	$RUNTIME_OBJ $LIBTAB_OBJ
	ar r libo9.a $RUNTIME_OBJ $LIBTAB_OBJ

# === install ===
install:V: o9c libo9.a o9hxdrive o9hxseed
	if(! cp o9c/o9c /$objtype/bin/o9c) echo 'warning: could not install /'$objtype'/bin/o9c; using /bin/o9c' >[1=2]
	if(! cp o9c/o9c /bin/o9c){
		echo 'warning: could not install /bin/o9c; using '$home'/bin/'$objtype'/o9c' >[1=2]
		if(! test -d $home/bin) mkdir $home/bin
		if(! test -d $home/bin/$objtype) mkdir $home/bin/$objtype
		cp o9c/o9c $home/bin/$objtype/o9c
		chmod +x $home/bin/$objtype/o9c
	}
	if(test -e /bin/o9c) chmod +x /bin/o9c
	if(! cp o9hxseed /bin/o9hxseed){
		echo 'warning: could not install /bin/o9hxseed; using '$home'/bin/o9hxseed' >[1=2]
		if(! test -d $home/bin) mkdir $home/bin
		cp o9hxseed $home/bin/o9hxseed
		chmod +x $home/bin/o9hxseed
	}
	if(! cp o9hxdrive /bin/o9hxdrive){
		echo 'warning: could not install /bin/o9hxdrive; using '$home'/bin/o9hxdrive' >[1=2]
		if(! test -d $home/bin) mkdir $home/bin
		cp o9hxdrive $home/bin/o9hxdrive
		chmod +x $home/bin/o9hxdrive
	}
	if(! cp o9build /rc/bin/o9build){
		echo 'warning: could not install /rc/bin/o9build; using '$home'/bin/rc/o9build' >[1=2]
		if(! test -d $home/bin) mkdir $home/bin
		if(! test -d $home/bin/rc) mkdir $home/bin/rc
		cp o9build $home/bin/rc/o9build
		chmod +x $home/bin/rc/o9build
	}
	if(test -e /rc/bin/o9build) chmod +x /rc/bin/o9build
	if(! cp o9plumb /rc/bin/o9plumb){
		echo 'warning: could not install /rc/bin/o9plumb; using '$home'/bin/rc/o9plumb' >[1=2]
		if(! test -d $home/bin) mkdir $home/bin
		if(! test -d $home/bin/rc) mkdir $home/bin/rc
		cp o9plumb $home/bin/rc/o9plumb
		chmod +x $home/bin/rc/o9plumb
	}
	if(test -e /rc/bin/o9plumb) chmod +x /rc/bin/o9plumb
	if(! cp o9plumbbuild /rc/bin/o9plumbbuild){
		echo 'warning: could not install /rc/bin/o9plumbbuild; using '$home'/bin/rc/o9plumbbuild' >[1=2]
		if(! test -d $home/bin) mkdir $home/bin
		if(! test -d $home/bin/rc) mkdir $home/bin/rc
		cp o9plumbbuild $home/bin/rc/o9plumbbuild
		chmod +x $home/bin/rc/o9plumbbuild
	}
	if(test -e /rc/bin/o9plumbbuild) chmod +x /rc/bin/o9plumbbuild
	if(! cp o9proj /rc/bin/o9proj){
		echo 'warning: could not install /rc/bin/o9proj; using '$home'/bin/rc/o9proj' >[1=2]
		if(! test -d $home/bin) mkdir $home/bin
		if(! test -d $home/bin/rc) mkdir $home/bin/rc
		cp o9proj $home/bin/rc/o9proj
		chmod +x $home/bin/rc/o9proj
	}
	if(test -e /rc/bin/o9proj) chmod +x /rc/bin/o9proj
	if(! cp o9_dispatch_$objtype.s /sys/src/cmd/o9_dispatch.s) echo 'warning: could not install /sys/src/cmd/o9_dispatch.s' >[1=2]
	if(! cp o9_runtime.c /sys/src/cmd/o9_runtime.c) echo 'warning: could not install /sys/src/cmd/o9_runtime.c' >[1=2]
	if(! cp o9_tab_discard.c /sys/src/cmd/o9_tab_discard.c) echo 'warning: could not install /sys/src/cmd/o9_tab_discard.c' >[1=2]
	if(! cp o9.h /sys/include/o9.h){
		echo 'warning: could not install /sys/include/o9.h; using '$home'/include/o9.h' >[1=2]
		if(! test -d $home/include) mkdir $home/include
		cp o9.h $home/include/o9.h
	}
	if(! cp libo9.a /$objtype/lib/libo9.a){
		echo 'warning: could not install /'$objtype'/lib/libo9.a; using '$home'/lib/o9/libo9.a' >[1=2]
		if(! test -d $home/lib) mkdir $home/lib
		if(! test -d $home/lib/o9) mkdir $home/lib/o9
		cp libo9.a $home/lib/o9/libo9.a
	}
	if(! @{
		if(! test -d /sys/lib/o9) mkdir /sys/lib/o9
		if(! test -d /sys/lib/o9/stdlib) mkdir /sys/lib/o9/stdlib
		rm -f /sys/lib/o9/stdlib/*
		cp $STDLIB_MODULES /sys/lib/o9/stdlib
	}){
		echo 'warning: could not install /sys/lib/o9/stdlib; using '$home'/lib/o9/stdlib' >[1=2]
		if(! test -d $home/lib) mkdir $home/lib
		if(! test -d $home/lib/o9) mkdir $home/lib/o9
		if(! test -d $home/lib/o9/stdlib) mkdir $home/lib/o9/stdlib
		rm -f $home/lib/o9/stdlib/*
		cp $STDLIB_MODULES $home/lib/o9/stdlib
	}
	if(! @{
		if(! test -d /sys/lib/plumb) mkdir /sys/lib/plumb
		cp plumb/o9 /sys/lib/plumb/o9
	}){
		echo 'warning: could not install /sys/lib/plumb/o9; using '$home'/lib/plumb/o9' >[1=2]
		if(! test -d $home/lib) mkdir $home/lib
		if(! test -d $home/lib/plumb) mkdir $home/lib/plumb
		cp plumb/o9 $home/lib/plumb/o9
	}
	@ echo ''
	@ echo '=== o9 toolchain installed ==='
	@ echo '  o9c      -> /bin/o9c or '$home'/bin/'$objtype'/o9c'
	@ echo '  o9build  -> /rc/bin/o9build or '$home'/bin/rc/o9build'
	@ echo '  o9plumb  -> /rc/bin/o9plumb or '$home'/bin/rc/o9plumb'
	@ echo '  o9plumbbuild -> /rc/bin/o9plumbbuild or '$home'/bin/rc/o9plumbbuild'
	@ echo '  o9proj   -> /rc/bin/o9proj or '$home'/bin/rc/o9proj'
	@ echo '  o9.h     -> /sys/include/o9.h or '$home'/include/o9.h'
	@ echo '  libo9.a  -> /'$objtype'/lib/libo9.a or '$home'/lib/o9/libo9.a'
	@ echo '  stdlib   -> /sys/lib/o9/stdlib or '$home'/lib/o9/stdlib'
	@ echo '  plumbing -> /sys/lib/plumb/o9 or '$home'/lib/plumb/o9'
	@ echo ''
	@ echo 'Usage:'
	@ echo '  o9build source.o9'
	@ echo '  o9proj myapp'
	@ echo '  o9plumb'

uninstall:V:
	if(! rm -f /$objtype/bin/o9c) echo 'warning: could not remove /'$objtype'/bin/o9c' >[1=2]
	if(! rm -f /bin/o9c) echo 'warning: could not remove /bin/o9c' >[1=2]
	if(! rm -f $home/bin/$objtype/o9c) echo 'warning: could not remove '$home'/bin/'$objtype'/o9c' >[1=2]
	if(! rm -f /rc/bin/o9build) echo 'warning: could not remove /rc/bin/o9build' >[1=2]
	if(! rm -f $home/bin/rc/o9build) echo 'warning: could not remove '$home'/bin/rc/o9build' >[1=2]
	if(! rm -f /rc/bin/o9plumb) echo 'warning: could not remove /rc/bin/o9plumb' >[1=2]
	if(! rm -f $home/bin/rc/o9plumb) echo 'warning: could not remove '$home'/bin/rc/o9plumb' >[1=2]
	if(! rm -f /rc/bin/o9plumbbuild) echo 'warning: could not remove /rc/bin/o9plumbbuild' >[1=2]
	if(! rm -f $home/bin/rc/o9plumbbuild) echo 'warning: could not remove '$home'/bin/rc/o9plumbbuild' >[1=2]
	if(! rm -f /rc/bin/o9proj) echo 'warning: could not remove /rc/bin/o9proj' >[1=2]
	if(! rm -f /bin/o9proj) echo 'warning: could not remove /bin/o9proj' >[1=2]
	if(! rm -f $home/bin/rc/o9proj) echo 'warning: could not remove '$home'/bin/rc/o9proj' >[1=2]
	if(! rm -f /sys/include/o9.h) echo 'warning: could not remove /sys/include/o9.h' >[1=2]
	if(! rm -f $home/include/o9.h) echo 'warning: could not remove '$home'/include/o9.h' >[1=2]
	if(! rm -f /$objtype/lib/libo9.a) echo 'warning: could not remove /'$objtype'/lib/libo9.a' >[1=2]
	if(! rm -f $home/lib/o9/libo9.a) echo 'warning: could not remove '$home'/lib/o9/libo9.a' >[1=2]
	if(! rm -f /sys/src/cmd/o9_dispatch.s) echo 'warning: could not remove /sys/src/cmd/o9_dispatch.s' >[1=2]
	if(! rm -f /sys/src/cmd/o9_runtime.c) echo 'warning: could not remove /sys/src/cmd/o9_runtime.c' >[1=2]
	if(! rm -f /sys/src/cmd/o9_tab_discard.c) echo 'warning: could not remove /sys/src/cmd/o9_tab_discard.c' >[1=2]
	if(! rm -f /sys/lib/o9/stdlib/*.o9) echo 'warning: could not remove /sys/lib/o9/stdlib/*.o9' >[1=2]
	if(! rm -f $home/lib/o9/stdlib/*.o9) echo 'warning: could not remove '$home'/lib/o9/stdlib/*.o9' >[1=2]
	if(! rm -f /sys/lib/plumb/o9) echo 'warning: could not remove /sys/lib/plumb/o9' >[1=2]
	if(! rm -f $home/lib/plumb/o9) echo 'warning: could not remove '$home'/lib/plumb/o9' >[1=2]
	if(test -d /sys/lib/o9/stdlib) if(! rm /sys/lib/o9/stdlib >[2]/dev/null) echo 'warning: leaving /sys/lib/o9/stdlib' >[1=2]
	if(test -d $home/lib/o9/stdlib) if(! rm $home/lib/o9/stdlib >[2]/dev/null) echo 'warning: leaving '$home'/lib/o9/stdlib' >[1=2]
	if(test -d /sys/lib/o9) if(! rm /sys/lib/o9 >[2]/dev/null) echo 'warning: leaving /sys/lib/o9' >[1=2]
	if(test -d $home/lib/o9) if(! rm $home/lib/o9 >[2]/dev/null) echo 'warning: leaving '$home'/lib/o9' >[1=2]
	@ echo '=== o9 toolchain uninstalled ==='

clean:V:
	rm -f o9c/grammar.y o9c/y.tab.* o9c/type.tab.* o9c/o9c o9c/o9type o9c/*.[$O]
	rm -f *.[$O] *.9 libo9.a
	rm -f o9c/test/*.[$O] o9c/test/crypto_test o9c/test/tab_test
	rm -f o9c/test/o9test_selftest o9c/test/runtime_helpers_test
	rm -f o9c/test/runtime_registry_test o9c/test/runtime_9p_rpc_test o9c/test/runtime_router_test o9c/test/runtime_router_bench
	rm -f o9c/test/o9_type_test
	rm -f o9c/test/artifacts/o9_draw_*.img o9c/test/artifacts/o9_draw_*.png
