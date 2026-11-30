#!/bin/bash
# Runs Quake3e with settings for strong bots. Add the CPMA ones in game with
# /addbot arQon, /addbot rat or /addbot aph (the id bots like Sarge are
# weaker). They think every server frame (40 Hz) instead of every 100 ms,
# at the hardest skill.
#
#   ./run-bots.sh                        CPMA
#   ./run-bots.sh +map q3dm6             extra arguments are passed to the game
#   Q3_GAME=baseq3 ./run-bots.sh         plain Quake III instead of CPMA
#   Q3_STRAFEJUMP=1 ./run-bots.sh        experimental bot strafe-jumping
#
# Starts through run-spatial.sh (spatial sound) when it is there, otherwise
# the engine directly. The game data path can be overridden with Q3_BASEPATH.

set -e
cd "$(dirname "$0")"

Q3_STRAFEJUMP=${Q3_STRAFEJUMP:-0}

BOT_ARGS=(
    +set sv_fps 40                  # server frames per second (default 20)
    +set bot_thinktime 25           # bots decide every 25 ms (default 100)
    +set g_spSkill 5                # skill 5 (nightmare) for /addbot without a skill
    +set bot_challenge 1            # CPMA's default, in case a config changed it
    +set bot_rocketjump 1
    +set bot_predictobstacles 1
    +set bot_strafejump "$Q3_STRAFEJUMP"
)

if [ -x run-spatial.sh ]; then
    exec ./run-spatial.sh "${BOT_ARGS[@]}" "$@"
fi

ENGINE=build/release-linux-x86_64/quake3e.x64
Q3_BASEPATH=${Q3_BASEPATH:-$HOME/Downloads/q3a}
Q3_GAME=${Q3_GAME:-cpma}

if [ ! -x "$ENGINE" ]; then
    echo "Building the engine first..."
    make -j"$(nproc)" release
fi
[ -e "$Q3_BASEPATH/baseq3/pak0.pk3" ] || { echo "Missing: $Q3_BASEPATH/baseq3/pak0.pk3 (set Q3_BASEPATH)" >&2; exit 1; }

GAME_ARGS=()
[ "$Q3_GAME" != baseq3 ] && GAME_ARGS=(+set fs_game "$Q3_GAME")

exec "$ENGINE" \
    +set fs_basepath "$Q3_BASEPATH" \
    "${GAME_ARGS[@]}" \
    +set sv_pure 0 \
    "${BOT_ARGS[@]}" \
    "$@"
