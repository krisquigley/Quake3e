#!/bin/bash
# Runs Quake3e with the spatial sound engine (HRTF, occlusion, reflections).
#
#   ./run-spatial.sh                     CPMA, "reflections" sound profile
#   ./run-spatial.sh +map q3dm6          extra arguments are passed to the game
#   Q3_GAME=baseq3 ./run-spatial.sh      plain Quake III instead of CPMA
#   Q3_PROFILE=hrtf ./run-spatial.sh     another sound profile: classic, pan, hrtf,
#                                        reflections-low, reflections, reflections-high
#
# Works on Linux and macOS. Paths can be overridden with ENGINE, Q3_BASEPATH,
# STEAMAUDIO_LIB and HRTF_FILE.
#
# Bots: see run-bots.sh.

set -e
cd "$(dirname "$0")"

# the Makefile's naming: build/release-<platform>-<arch>/quake3e.<ext>
PLATFORM=$(uname | tr '[:upper:]' '[:lower:]')
ARCH=$(uname -m)
[ "$ARCH" = arm64 ] && ARCH=aarch64
EXT=$ARCH
[ "$PLATFORM" = linux ] && [ "$ARCH" = x86_64 ] && EXT=x64
ENGINE=${ENGINE:-build/release-$PLATFORM-$ARCH/quake3e.$EXT}
if [ "$PLATFORM" = darwin ]; then
    PHONON=osx/libphonon.dylib
    NCPU=$(sysctl -n hw.ncpu)
else
    PHONON=linux-x64/libphonon.so
    NCPU=$(nproc)
fi
Q3_BASEPATH=${Q3_BASEPATH:-$HOME/Downloads/q3a}
Q3_GAME=${Q3_GAME:-cpma}
Q3_PROFILE=${Q3_PROFILE:-reflections}
STEAMAUDIO_LIB=${STEAMAUDIO_LIB:-$HOME/workspace/steamaudio-4.8.1/steamaudio/lib/$PHONON}
HRTF_FILE=${HRTF_FILE:-$HOME/workspace/hrtf-sadie2/D1_HRIR_SOFA/D1_48K_24bit_256tap_FIR_SOFA.sofa}

if [ ! -x "$ENGINE" ]; then
    echo "Building the engine first..."
    make -j"$NCPU" release
fi
for f in "$Q3_BASEPATH/baseq3/pak0.pk3" "$STEAMAUDIO_LIB" "$HRTF_FILE"; do
    [ -e "$f" ] || { echo "Missing: $f (see the comments at the top of $0)" >&2; exit 1; }
done

GAME_ARGS=()
[ "$Q3_GAME" != baseq3 ] && GAME_ARGS=(+set fs_game "$Q3_GAME")

exec "$ENGINE" \
    +set fs_basepath "$Q3_BASEPATH" \
    "${GAME_ARGS[@]}" \
    +set sv_pure 0 \
    +set s_steamAudioLib "$STEAMAUDIO_LIB" \
    +set s_hrtfFile "$HRTF_FILE" \
    +s_profile "$Q3_PROFILE" \
    "$@"
