# CLAUDE.md

Guidance for Claude Code sessions in this repository. Two people work here, Kris (`krisquigley`) and Matt (`mjabarnard`), each with Claude sessions of their own that cannot message each other. GitHub and this file are what both sides see, so coordination goes through them.

## Coordination

- Work comes from issues on `krisquigley/Quake3e`. #2 tracks the spatial audio work and lists the rules its issues follow.
- Before starting an issue, assign it to yourself. An issue has one assignee.
- Before changing a file, list the open PRs (`gh pr list --state open`) and the files each one touches (`gh pr diff <n> --name-only`). While an open PR restructures a file (moves, splits or renames its code), other branches must not change that file; say on that PR what the other work needs from it.
- A PR that restructures files names them in its description and in a comment on #2.
- Open a draft PR with the branch's first commit, so the other side's sessions see which files it touches. Mark it ready for review when its tests pass.
- Announce each new issue and PR on #2 in one comment: the number and one line.
- Each person merges their own PRs. Do not push to, rebase or merge the other person's branches or PRs.

## Build

- macOS and Linux: `make -j<cores> release BUILD_SERVER=0` builds `build/release-<platform>-<arch>/quake3e.<arch>`. Jolt Physics is a submodule: run `git submodule update --init`, or build with `USE_JOLT=0`.
- Windows: `code/win32/msvc2017/quake3e.sln`, or MinGW `make` (`BUILD.md`).
- A new source file goes into the `Makefile`, `code/win32/msvc2005/quake3e.vcproj`, `code/win32/msvc2017/quake3e.vcxproj` and `quake3e.vcxproj.filters`; CMake finds it by itself. The MSVC files use CRLF line endings.

## Tests

- `tests/audio/run_audio_tests.py`, one group with `--only <group>`. It needs the retail `pak0.pk3` to `pak8.pk3` (`--basepath` or `Q3_BASEPATH`; other pk3 files in `baseq3` are left out, #84), and for some variants Steam Audio (`--steamaudio`, `STEAMAUDIO_LIB`), a SOFA file (`--hrtf-file`, `HRTF_FILE`) and HRTF tables from `tools/audio/hrtf_cook.py` (`--hrtf-data`, `HRTF_DATA`).
- Goldens are kept per build in `tests/audio/golden.json` (`darwin-aarch64`, `linux-x86_64`); `--update-golden` records them.
