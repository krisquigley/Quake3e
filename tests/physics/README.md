# Physics tests

Checks for `code/physics` (Jolt Physics behind the C API in `phys_public.h`).

```sh
git submodule update --init          # once, for code/thirdparty/JoltPhysics
tests/physics/run_physics_tests.py   # about 30 s the first time
```

The script builds `phys_test` with gcc and clang (whichever are installed), each at
Release (-O2) and Debug (-O0, Jolt asserts on), under `~/.cache/quake3e-tests/physics`. Then it:

1. Runs `phys_test check` in every build:
   - basics: rays, gravity in game units, resting contact, removing bodies
   - two identical runs give the same state hash every frame
   - save, simulate 30 frames, restore, re-simulate gives the same hashes and contacts, three times over
   - a restored world equals a fresh run to the same frame
   - truncated, corrupt or mismatched states are refused and leave the world unchanged
2. Compares `phys_test hashes 1200` across builds. Every build must give the same hash on every frame.

Different compilers and optimisation levels are the local stand-in for "two machines".
ARM and Windows builds still need checking on real hardware.

The scene is an arena with a stack of crates, two capsule "players" pushed together,
kinematic "swords" swinging around them, and spheres and hulls thrown in over time.
