# Skeleton tests

Checks for `code/skeleton` (#47): IQM skeletons and animations, poses blended from
layers, exposed to game and cgame modules as `trap_SkeletonBatch_KQ`
(`code/skeleton/skel_batch.h`).

`iqm.py` writes the test model: seven joints with a branch, three animations (looping,
not looping, a single frame), one joint whose channels never change, and two frames
stored with negated quaternions. It also holds a double-precision reference of the
pose rules, with both the engine's nlerp and the renderer's slerp.

## Pose code: `run_skeleton_tests.py`

```sh
tests/skeleton/run_skeleton_tests.py      # about 30 s
```

Builds `skel_test.c` with `code/skeleton/skel.c` in several ways. All of them use the
Makefile's `SKEL_CFLAGS` after their own flags:

- gcc and clang at -O0 and -O2
- the Makefile's release flags for x86-64 MinGW (`-ffast-math`) and 32-bit x86
  (`-m32 -march=i586 -ffast-math`, x87 unless told otherwise); the 32-bit build is
  skipped if `gcc -m32` doesn't work here
- AddressSanitizer and UndefinedBehaviorSanitizer

Then:

1. The model loads with the right joints, parents and animations. A model with only a
   base pose loads too. Joint and animation names longer than 63 characters are cut,
   not refused.
2. Memory stays in proportion to the file. Frames stay quantised and are decoded when
   sampled, so an 18 KB file declaring 128 joints × 8192 frames takes 25 KB, not 42 MB.
3. 107 poses match the reference in every build (worst relative error about 5e-6).
   They cover:
   - looping and clamped frames;
   - negative, NaN, infinite and huge frames (2.7e16, 3.4e38);
   - the whole frame list;
   - layered blends and joint subtrees;
   - weights of 0, NaN and over 1;
   - refused arguments.
4. 15 damaged files are refused with the right reason.
5. Every truncation of the file and 20000 random corruptions load or are refused,
   posed with ordinary and extreme frames and weights, with no memory errors or
   undefined behaviour under the sanitizers.
6. Every build gives the same hash over 1764 poses, bit for bit. Two control builds,
   with the release flags but without `SKEL_CFLAGS`, must give different hashes, which
   shows the check can tell.

Not yet checked: ARM64, and MSVC, whose projects set `/fp:precise`, plus SSE2 on Win32.

## In the engine: `run_qvm_skeleton.py`

```sh
make release qvm-pk3
tests/skeleton/run_qvm_skeleton.py        # needs retail baseq3 in ~/Downloads/q3a (--basepath)
```

Installs the test model as `models/skeltest/skeltest.iqm` and runs `BG_SkeletonSelfTest`
(`code/game/bg_skeleton.c`). The game QVM runs in a dedicated server and the cgame plus
game in a headless client, each interpreted and compiled, with a map change in between.
The test:

- registers the model twice (same handle), a missing model and an empty name (both
  refused, the engine carries on);
- reads `trap_SkeletonBatch_KQ_version`;
- looks up joints and animations;
- checks that a batch stops when its results don't fit;
- poses the model across its frames, placed in the world, and blended.

What must hold:

- Every run on this machine, server and client, interpreted and compiled, gives the same
  pose hash. Across machines that depends on how `skel.c` is compiled, which step 6
  above covers.
- The cgame compares each joint with the renderer's `trap_R_LerpTag` for the same model.
  At whole frames, and placed in the world, they agree to 3e-5 units with identical axes.
- Between frames the renderer uses slerp and the module nlerp. The test model swings
  joints up to 130 degrees a frame so the difference shows (2.8 units at most), and it
  must equal what `iqm.py` predicts from the two methods.

The client must be built: the script stops (exit 2) rather than skip the renderer
comparison. By hand: `skeltest` in the server console, or `cg_skeltest` in the client,
with the model installed.

## Why nlerp

Poses feed hit detection, which is re-simulated for rollback on every machine. Slerp
needs `acos` and `sin`, which differ between C libraries. Nlerp uses only arithmetic,
`sqrt` and `fmod`, which IEEE 754 defines exactly, so a strictly compiled build gives
the same bits everywhere.

For real animations the cost is small. The largest difference from slerp, for a joint
turning a given angle in one frame (the rotation error is twice the error in the
quaternion's angle):

| turn per frame | 20° | 60° | 90° |
|---|---|---|---|
| nlerp vs slerp | 0.01° | 0.3° | 0.9° |
