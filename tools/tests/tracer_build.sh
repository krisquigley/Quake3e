#!/bin/sh
# Builds tools/tests/tracer_parts.c against the tracer as the Makefile compiles
# it for the make variables given (PLATFORM, ARCH, CC, ...), and runs it: the
# tracer's fields must be the fixed hashes whatever the build's flags (#357).
# snd_tracer.c, snd_sp_bvh.c, q_shared.c and q_math.c are compiled with the
# Makefile's own commands for the client, and the test itself with an
# ordinary client file's (snd_sp_fill.c's), as the engine's callers are: on
# MinGW that is -ffast-math and -flto, with x87 maths on 32-bit x86.
#
#     tools/tests/tracer_build.sh <work dir> [make variables]
#
# The MinGW CI job runs it for x86_64 and x86. On Linux, PLATFORM=mingw32
# with CC=/usr/bin/gcc (and ARCH=x86 for -m32, with 32-bit libraries) gives
# MinGW's flags to the host compiler.

set -eu
cd "$(dirname "$0")/../.."
OUT=$1
shift
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)

# the commands, not run, all of them (-B) even when the objects are there
# (USE_JOLT=0: its CMake build would run under -n)
make -B -n release BUILD_SERVER=0 USE_JOLT=0 USE_SDL=0 V=1 BUILD_DIR="$OUT/build" "$@" > "$OUT/make.txt"
grep -E -- "-o [^ ]*/client/(snd_tracer|snd_sp_bvh|q_shared|q_math)\.o -c " "$OUT/make.txt" > "$OUT/compile.sh"
if [ "$(wc -l < "$OUT/compile.sh")" -ne 4 ]; then
	echo "expected the four files' commands in $OUT/make.txt" >&2
	exit 1
fi
caller=$(grep -E -- "-o [^ ]*/client/snd_sp_fill\.o -c " "$OUT/make.txt" | sed -e 's/ -o [^ ]* -c [^ ]*$//' -e 's/ -MMD -MP//')
[ -n "$caller" ] || { echo "no command for snd_sp_fill.c in $OUT/make.txt" >&2; exit 1; }
objs=$(sed -e 's/.* -o \([^ ]*\) -c .*/\1/' "$OUT/compile.sh" | tr '\n' ' ')

for o in $objs; do
	mkdir -p "$(dirname "$o")"
done
sh -e "$OUT/compile.sh"

case "$caller" in
*-DMINGW=1*) libs="" ;;
*) libs="-pthread" ;;
esac
echo "$caller tools/tests/tracer_parts.c $objs -Wl,--gc-sections -lm $libs -o '$OUT/tracer-parts'" > "$OUT/link.sh"
sh -e "$OUT/link.sh"

# the maths flags each was built with
fp() {
	echo "$1" | tr ' ' '\n' | grep -E -- '^-(O[0-9s]?|m32|m64|march=.*|msse2|mfpmath=.*|f(no-)?fast-math|ffp-contract=.*|f(no-)?lto)$' | tr '\n' ' '
}
echo "tracer:  $(fp "$(grep -E -- '/client/snd_tracer\.o ' "$OUT/compile.sh")")"
echo "q_math:  $(fp "$(grep -E -- '/client/q_math\.o ' "$OUT/compile.sh")")"
echo "callers: $(fp "$caller")"
"$OUT/tracer-parts"
