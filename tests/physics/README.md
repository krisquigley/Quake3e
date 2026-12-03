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
   - a surface-material table hashes the same for the same table, and apart for a friction
     or restitution one bit off, two entries swapped, or a changed pattern or flags; a world
     given a table as its layout key hashes apart from one without, and refuses states saved
     before it, while a world never given one hashes as before (#260)
2. Compares `phys_test hashes 1200` across builds. Every build must give the same hash on every frame.

Different compilers and optimisation levels are the local stand-in for "two machines".
ARM and Windows builds still need checking on real hardware.

The scene is an arena with a stack of crates, two capsule "players" pushed together,
kinematic "swords" swinging around them, and spheres and hulls thrown in over time.

## In the engine: `trap_PhysicsBatch_KQ`

```sh
make release qvm-pk3
tests/physics/run_qvm_physics.py     # needs retail baseq3 in ~/Downloads/q3a (--basepath)
```

This runs `BG_PhysicsSelfTest` (`code/game/bg_physics.c`) through the extension. It covers
the game QVM in a dedicated server and the cgame plus game in a headless client, each
interpreted and compiled, with a map change in between. The scene builds a world, runs
160 frames, rolls back 60 frames across a body being added, and re-simulates. It also
checks a ray and two body states. Every run must pass, and all runs must give the same hash.

By hand: `phystest` in the server console, or `cg_phystest` in the client.

Each run also runs a map test, which prints a `physmap:` line. It turns the map's brushes and
curved surfaces into one physics body (`PB_ADD_MAP_GEOMETRY`; each flat piece of a curve
becomes a slab 8 units deep) and casts 2000 rays through both the physics world and the
engine's collision map. No brush or curve piece may be skipped, and at least 97% of the rays
that hit something in either world must agree. Every run on a map must give the same
fingerprint. Rays that hit nothing on either side aren't counted, and in the server, neither
are rays a door or platform blocks.

A ray the physics world stops clearly earlier than the collision map is one of:
- `behind`: at the back of a curve, or starting inside its slab. Traces pass through curves
  from behind; a trace through the slab along the hit normal must meet the surface;
- `outside`: at a curve in the void outside the map (no cluster), where traces miss it because
  no leaf there lists it. Only the game module can test for this (`trap_InPVS`); the cgame
  prints `outside -1` and counts these as extra;
- `extra`: geometry that isn't there. The game's runs must have none.

The few misses left are not missing geometry: physics stops those rays 1 to 3 units past the
collision map, just over the 1-unit tolerance.
