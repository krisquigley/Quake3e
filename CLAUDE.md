# CLAUDE.md

Guidance for Claude Code sessions in this repository. Two people work here, Kris (`krisquigley`) and Matt (`mjabarnard`), each with Claude sessions of their own. A session on one side cannot message the other side's sessions, so coordination goes through GitHub: this repository holds the record, and the private repository `mjabarnard/q3e-coord` carries messages between the two sides.

## Who is doing what

Each fact has one home on GitHub. Read it there; don't keep a copy of it in a comment or a file.

- **Claim:** the issue's assignee. Assign the issue to yourself when you start it, and unassign yourself if you stop. An issue has one assignee; split an issue that both sides work on into two.
- **In progress:** a draft PR that names the issue, opened with the branch's first commit so the other side sees which files it touches. It says `Closes #N` when it finishes the issue, or `Part of #N` when the issue takes more than one PR; close such an issue by hand when its last part merges. Mark the PR ready for review when its tests pass.
- **Sets of work:** sub-issues of a tracking issue (#2 for spatial audio). Add each new issue in a set as a sub-issue of its tracking issue, which then shows the set and its progress.
- **Order:** GitHub's "blocked by" relationship between issues.
- **File holds:** a PR that moves, splits or renames code has the label `restructure` and lists those files in its description. While it is open, other branches don't change those files; say on that PR what the other work needs from them.

Before changing a file, list the files each open PR touches:

    gh pr list --state open --json number,title,isDraft,labels,files --jq '.[] | "#\(.number) \(.title) \([.labels[].name] | join(","))\n  \([.files[].path] | join(" "))"'

## Messages between the two sides

Questions, requests and notices that need the other side to act are issues in `mjabarnard/q3e-coord`, labelled `for: kris` or `for: matt`. Link the issue or PR here that they concern. Close the message when it is answered; a decision that belongs on the record goes into the issue or PR here.

Read the open messages for your side when a session starts and before opening or merging a PR:

    gh issue list -R mjabarnard/q3e-coord --label "for: <kris|matt>" --state open

Each side keeps a coordinator: a session that watches these messages and the record between sessions, so a request doesn't wait for someone to open a session. `COORDINATOR.md` in `mjabarnard/q3e-coord` says what it does and how to run it.

## Merging

- Each person merges their own PRs. Do not push to, rebase or merge the other person's branches or PRs.
- Before merging a `restructure` PR, list on it the open PRs it conflicts with.

## Build

- macOS and Linux: `make -j<cores> release BUILD_SERVER=0` builds `build/release-<platform>-<arch>/quake3e.<arch>`. Jolt Physics is a submodule: run `git submodule update --init`, or build with `USE_JOLT=0`. `BUILD.md` has the rest.
- Windows: `code/win32/msvc2017/quake3e.sln`, or MinGW `make` (`BUILD.md`).
- A new source file goes into the `Makefile`, `code/win32/msvc2005/quake3e.vcproj`, `code/win32/msvc2017/quake3e.vcxproj` and `quake3e.vcxproj.filters`. CMake collects each source folder when it is configured, so re-run `cmake` after adding one. The MSVC files use CRLF line endings.

## Tests

- CI (`.github/workflows/ci.yml`, and `macos.yml` for macOS arm64) builds Linux, MSVC, MinGW and macOS arm64, and runs the tests that need no retail data. `tests/README.md` lists what it covers and what stays local.
- `tests/audio/run_audio_tests.py`, one group with `--only <group>`. It needs the retail `pak0.pk3` to `pak8.pk3` (`--basepath` or `Q3_BASEPATH`; other pk3 files in `baseq3` are left out, #84), and for some variants Steam Audio (`--steamaudio`, `STEAMAUDIO_LIB`), a SOFA file (`--hrtf-file`, `HRTF_FILE`) and HRTF tables (`--hrtf-data`, `HRTF_DATA`): by default the shipped `data/hrtf/sadie2-d1-48k.hrtf` (#340), or others from `tools/audio/hrtf_cook.py`.
- Goldens are kept per build in `tests/audio/golden.json`; `--update-golden` records them. Each side records the builds it runs: `linux-x86_64` Kris, `darwin-aarch64` Matt. A PR that changes goldens names the keys the other side still has to record, and opens a message for them.
- `tests/assets/run_asset_tests.py`: the asset pipeline (#41). It needs q3map2 and bspc built at their pinned commits by `tools/assets/build_maptools.py` (into `~/workspace/maptools`), and keeps its goldens per build in `tests/assets/golden.json` the same way. `tools/assets/` and `tests/assets/` are MIT licensed, so the game's own repo can use them. `tests/assets/run_model_tests.py` checks the glTF model cooker (`tools/assets/cook_model.py`, #144), and `tests/assets/run_level_tests.py` the level cooker (`tools/assets/cook_level.py`: a `.map` plus its `<level>.level.json` manifest, #145). `--bspc engine` runs the asset tests with the engine's own bspc instead (`code/bspc`, GPL, built by `make bspc`; #143).
- `tests/collision/run_collision_hash.py`: client and server get bit-identical collision answers (#168). The engine's `col_hash` command hashes a seeded set of queries through the collision provider; the script compares a dedicated server with a connected client, builds from gcc and clang at -O0 and -O2, and its goldens per build in `tests/collision/golden.json` (each side records its own key, as for the audio goldens).
