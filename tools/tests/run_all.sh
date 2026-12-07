#!/bin/sh
# Builds and runs the small regression tests in tools/tests, each with the
# command in its own header, from the repository root. Linux with gcc, clang,
# and the ALSA and libcurl headers. Exit status 1 when any fails.
#
#     tools/tests/run_all.sh [work dir [test ...]]
#
# With test names, only those run: the macOS job (.github/workflows/macos.yml)
# runs tracer_parts and tracer_parts_clang_O0, which need no Linux headers.
# A name that isn't a test fails.
#
# The tests run at once, each into its own log in the work dir; when they have
# all finished, each reports pass or FAIL in the order below, with its time,
# and the log of each that failed.

set -u
cd "$(dirname "$0")/../.."
ROOT=$(pwd)
OUT=${1:-${TMPDIR:-/tmp}/q3e-unit-tests}
[ $# -gt 0 ] && shift
ONLY=" $* "
ran=" "
mkdir -p "$OUT"
failed=0

check() {
	name=$1
	shift
	case "$ONLY" in
	"  "|*" $name "*) ;;
	*) return ;;
	esac
	ran="$ran$name "
	rm -f "$OUT/$name.status"
	(
		start=$(date +%s)
		if "$@" > "$OUT/$name.log" 2>&1; then result=pass; else result=FAIL; fi
		echo "$result $(( $(date +%s) - start ))" > "$OUT/$name.status"
	) &
}

# capsule_clip built, then its three parts at once, each with its own work dir
# and log; the logs in order
capsule_clip() {
	rm -f "$OUT"/capsule-clip/release-linux-*/quake3e.ded.*
	make -j"$(nproc)" BUILD_CLIENT=0 USE_SDL=0 USE_CURL=0 USE_JOLT=0 BUILD_DIR="$OUT/capsule-clip" \
		LDFLAGS="$ROOT/tools/tests/capsule_clip.c -Wl,--wrap=main -lm -ldl" || return 1
	for part in shapes brushes patches; do
		{
			"$OUT"/capsule-clip/release-linux-*/quake3e.ded.* "$OUT/capsule-clip-run-$part" $part \
				> "$OUT/capsule_clip-$part.log" 2>&1
			echo $? > "$OUT/capsule_clip-$part.status"
		} &
	done
	wait
	status=0
	for part in shapes brushes patches; do
		echo "== $part"
		cat "$OUT/capsule_clip-$part.log"
		[ "$(cat "$OUT/capsule_clip-$part.status")" = 0 ] || status=1
	done
	return $status
}

check audio_threads sh -c "gcc -O2 -fno-strict-aliasing -DUSE_ALSA_STATIC -Werror=incompatible-pointer-types \
	-ffunction-sections -fdata-sections tools/tests/audio_threads.c -Wl,--gc-sections \
	-Wl,--wrap=snd_pcm_mmap_commit -Wl,--wrap=snd_pcm_writei -lasound -pthread -o '$OUT/audio-test' \
	&& timeout 10 '$OUT/audio-test'"
check download_url sh -c "gcc -O2 -fno-strict-aliasing -DUSE_CURL -ffunction-sections -fdata-sections \
	tools/tests/download_url.c code/client/cl_curl.c code/qcommon/q_shared.c -Wl,--gc-sections -lcurl \
	-o '$OUT/download-test' && '$OUT/download-test'"
check extension_validation sh -c "gcc -O2 -fno-strict-aliasing -fsanitize=address,pointer-compare \
	-ffunction-sections -fdata-sections tools/tests/extension_validation.c code/qcommon/files.c \
	code/qcommon/q_shared.c -Wl,--gc-sections -o '$OUT/extension-test' \
	&& ASAN_OPTIONS=detect_invalid_pointer_pairs=2 '$OUT/extension-test'"
check bvh_simd sh -c "gcc -O2 -ffp-contract=off -Wall -DBVH_SCALAR_COPY -c tools/tests/bvh_simd.c -o '$OUT/bvh-scalar.o' \
	&& gcc -O2 -ffp-contract=off -Wall tools/tests/bvh_simd.c '$OUT/bvh-scalar.o' -lm -o '$OUT/bvh-test' && '$OUT/bvh-test'"
check amb_fft sh -c "gcc -O2 -ffp-contract=off -Wall -DFFT_SCALAR_COPY -c tools/tests/amb_fft.c -o '$OUT/fft-scalar.o' \
	&& gcc -O2 -ffp-contract=off -Wall tools/tests/amb_fft.c '$OUT/fft-scalar.o' code/client/snd_sh.c -lm -o '$OUT/amb-fft-test' \
	&& '$OUT/amb-fft-test'"
check tracer_parts sh -c "gcc -O2 -ffp-contract=off -Wall tools/tests/tracer_parts.c code/client/snd_tracer.c \
	code/client/snd_sp_bvh.c code/qcommon/q_shared.c code/qcommon/q_math.c -lm -pthread -o '$OUT/tracer-parts-test' \
	&& '$OUT/tracer-parts-test'"
# the same fixed hashes with the other compiler and no optimisation (#352)
check tracer_parts_clang_O0 sh -c "clang -O0 -ffp-contract=off -Wall tools/tests/tracer_parts.c code/client/snd_tracer.c \
	code/client/snd_sp_bvh.c code/qcommon/q_shared.c code/qcommon/q_math.c -lm -pthread -o '$OUT/tracer-parts-clang' \
	&& '$OUT/tracer-parts-clang'"
check png_header_layout gcc -fsyntax-only tools/tests/png_header_layout.c
check snd_loop_handle sh -c "gcc -O2 -fno-strict-aliasing -ffunction-sections -fdata-sections tools/tests/snd_loop_handle.c \
	code/qcommon/q_shared.c -Wl,--gc-sections -o '$OUT/snd-loop-handle' && '$OUT/snd-loop-handle'"
check snd_emitter sh -c "gcc -O2 -fno-strict-aliasing -ffunction-sections -fdata-sections tools/tests/snd_emitter.c \
	code/qcommon/q_shared.c code/qcommon/q_math.c -Wl,--gc-sections -o '$OUT/snd-emitter' && '$OUT/snd-emitter'"
check zlib_allocators sh -c "gcc -O2 -ffunction-sections -fdata-sections tools/tests/zlib_allocators.c \
	-Wl,--gc-sections -o '$OUT/zlib-test' && '$OUT/zlib-test'"
# these three link the dedicated server with the test's own main (Jolt left out:
# the LDFLAGS would reach its CMake build)
check bot_move_result sh -c "make -j\$(nproc) BUILD_CLIENT=0 USE_SDL=0 USE_CURL=0 USE_JOLT=0 BUILD_DIR='$OUT/bot-move-result' \
	LDFLAGS='$ROOT/tools/tests/bot_move_result.c -Wl,--wrap=main -lm -ldl' \
	&& '$OUT'/bot-move-result/release-linux-*/quake3e.ded.*"
check capsule_clip capsule_clip
check native_dispatch sh -c "make -j\$(nproc) BUILD_CLIENT=0 USE_SDL=0 USE_CURL=0 USE_JOLT=0 BUILD_DIR='$OUT/native-dispatch' \
	CC=clang LDFLAGS='$ROOT/tools/tests/native_dispatch.c -Wl,--wrap=main -lm -ldl' \
	&& '$OUT'/native-dispatch/release-linux-*/quake3e.ded.*"
wait
for name in $ran; do
	if [ -f "$OUT/$name.status" ]; then
		read -r result secs < "$OUT/$name.status"
	else
		result=FAIL secs=?
	fi
	echo "$result $name (${secs} s)"
	if [ "$result" != pass ]; then
		cat "$OUT/$name.log"
		failed=1
	fi
done
for name in $ONLY; do
	case "$ran" in
	*" $name "*) ;;
	*) echo "FAIL $name: no such test in tools/tests/run_all.sh"; failed=1 ;;
	esac
done
exit $failed
