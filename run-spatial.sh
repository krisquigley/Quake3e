#!/bin/bash
# Runs Quake3e with the spatial sound engine (HRTF, occlusion, reflections).
#
#   ./run-spatial.sh                     CPMA, "reflections" sound profile
#   ./run-spatial.sh +map q3dm6          extra arguments are passed to the game
#   Q3_GAME=baseq3 ./run-spatial.sh      plain Quake III instead of CPMA
#   Q3_PROFILE=hrtf ./run-spatial.sh     another sound profile: classic, pan, hrtf,
#                                        reflections-low, reflections, reflections-high
#
# Paths can be overridden with Q3_BASEPATH, STEAMAUDIO_LIB and HRTF_FILE.
#
# Bots: add the CPMA ones in game with /addbot arQon, /addbot rat or /addbot aph
# (the id bots like Sarge are weaker). They think every server frame (40 Hz)
# instead of every 100 ms, at the hardest skill.
#   Q3_STRAFEJUMP=1 ./run-spatial.sh     experimental bot strafe-jumping

set -e
cd "$(dirname "$0")"

ENGINE=build/release-linux-x86_64/quake3e.x64
Q3_BASEPATH=${Q3_BASEPATH:-$HOME/Downloads/q3a}
Q3_GAME=${Q3_GAME:-cpma}
Q3_PROFILE=${Q3_PROFILE:-reflections}
Q3_STRAFEJUMP=${Q3_STRAFEJUMP:-0}
STEAMAUDIO_LIB=${STEAMAUDIO_LIB:-$HOME/workspace/steamaudio-4.8.1/steamaudio/lib/linux-x64/libphonon.so}
HRTF_FILE=${HRTF_FILE:-$HOME/workspace/hrtf-sadie2/D1_HRIR_SOFA/D1_48K_24bit_256tap_FIR_SOFA.sofa}

if [ ! -x "$ENGINE" ]; then
    echo "Building the engine first..."
    make -j"$(nproc)" release
fi
for f in "$Q3_BASEPATH/baseq3/pak0.pk3" "$STEAMAUDIO_LIB" "$HRTF_FILE"; do
    [ -e "$f" ] || { echo "Missing: $f (see the comments at the top of $0)" >&2; exit 1; }
done

GAME_ARGS=()
[ "$Q3_GAME" != baseq3 ] && GAME_ARGS=(+set fs_game "$Q3_GAME")

BOT_ARGS=(
    +set sv_fps 40                  # server frames per second (default 20)
    +set bot_thinktime 25           # bots decide every 25 ms (default 100)
    +set g_spSkill 5                # skill 5 (nightmare) for /addbot without a skill
    +set bot_challenge 1            # CPMA's default, in case a config changed it
    +set bot_rocketjump 1
    +set bot_predictobstacles 1
    +set bot_strafejump "$Q3_STRAFEJUMP"
)

exec "$ENGINE" \
    +set fs_basepath "$Q3_BASEPATH" \
    "${GAME_ARGS[@]}" \
    "${BOT_ARGS[@]}" \
    +set sv_pure 0 \
    +set s_steamAudioLib "$STEAMAUDIO_LIB" \
    +set s_hrtfFile "$HRTF_FILE" \
    +s_profile "$Q3_PROFILE" \
    "$@"
