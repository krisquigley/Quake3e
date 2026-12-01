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
tests/skeleton/run_skeleton_tests.py      # about 20 s
```

Builds `skel_test.c` with `code/skeleton/skel.c` using gcc and clang at -O0 and -O2, and
once with AddressSanitizer and UndefinedBehaviorSanitizer. Then:

1. the model loads with the right joints, parents and animations; a model with only a
   base pose loads too
2. 83 poses match the reference in every build (worst relative error about 5e-6). They
   cover looping and clamped frames, negative, NaN and infinite frames, the whole frame
   list, layered blends, joint subtrees, weights of 0, NaN and over 1, and refused
   arguments
3. 15 damaged files are refused with the right reason
4. every truncation of the file and 20000 random corruptions load or are refused, with
   no memory errors under the sanitizers
5. every build gives the same hash over 1764 poses, bit for bit

## In the engine: `run_qvm_skeleton.py`

```sh
make release qvm-pk3
tests/skeleton/run_qvm_skeleton.py        # needs retail baseq3 in ~/Downloads/q3a (--basepath)
```

Installs the test model as `models/skeltest/skeltest.iqm` and runs `BG_SkeletonSelfTest`
(`code/game/bg_skeleton.c`). The game QVM runs in a dedicated server and the cgame plus
game in a headless client, each interpreted and compiled, with a map change in between.
The test registers models (including the same one twice and a missing one), looks up
joints and animations, and checks that a batch stops when its results don't fit. Then
it poses the model across its frames, placed in the world, and blended.

- Every run, server and client, gives the same pose hash.
- The cgame compares each joint with the renderer's `trap_R_LerpTag` for the same model.
  At whole frames, and placed in the world, they agree to 3e-5 units with identical axes.
- Between frames the renderer uses slerp and the module nlerp. The test model swings
  joints up to 130 degrees a frame so the difference shows: 2.8 units at most. That
  must equal what `iqm.py` predicts from the two methods. For real animations the
  difference is small: 0.01 degrees for a joint turning 20 degrees in a frame, 0.3 for
  60.

By hand: `skeltest` in the server console, or `cg_skeltest` in the client, with the model
installed.

## Why nlerp

Poses feed hit detection, which is re-simulated for rollback on every machine. Slerp
needs `acos` and `sin`, which differ between C libraries. Nlerp uses only arithmetic
and `sqrt`, so with `-ffp-contract=off` every build gives the same bits, as step 5 checks.
