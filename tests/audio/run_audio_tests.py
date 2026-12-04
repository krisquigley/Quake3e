#!/usr/bin/env python3
"""
Audio test harness for Quake3e (audio track, stage 1).

Runs the engine silent (SDL dummy audio) and, where SDL has a working
offscreen video driver, headless; elsewhere (macOS) SDL's default video
driver opens a 320x240 window for each run. Checks:

  positional  s_spatialTest renders a sound at fixed positions around the
              listener through the spatial backend. Checks left/right
              behaviour, reports whether height is audible, and compares the
              WAV against a golden hash.
  occlusion   Loads q3dm1 and renders a sound with occlusion off and on, for a
              source in the open, one under the floor and one across the map
              (positions derived from the map's spawn points). Checks the
              occlusion amount, that clear sounds are untouched, that
              blocked ones are quieter and muffled, and that several walls
              block more (lows included) than one thin floor. Then, in q3dm2,
              a sound behind a closed door: the door must block it, and only
              the door (the world alone leaves the path clear).
  reflection  With Steam Audio, loads q3dm1 and renders a footstep in two rooms
              as direct sound, direct plus reflections, and reflections only
              ("spatial-refl" variant). Checks the reverb level, decay time,
              that the tail is diffuse (ears decorrelated above 1 kHz) and that
              a second run measures the same (level, early decay time and
              T30). Steam Audio's ray tracing is
              randomised, so this compares measurements, not hashes; the other
              HRTF variants run with s_reflections 0 to stay bit-exact. The
              same at s_reflectionOrder 3 ("spatial-refl3-magls", with
              --hrtf-data), and with the engine's own late tail and no Steam
              Audio ("spatial-refl-engine", with --hrtf-data, #17, its rooms
              from the estimate, s_reflectionTail estimate), whose
              coherence must follow the tables' diffuse field as MagLS's does;
              and that tail with its rooms from the engine's tracer
              ("spatial-refl-field", s_reflectionTail field, #216, the
              default since #267). Both pin s_reflectionEarly none, the tail
              alone; "spatial-refl-default" plays the reflections' defaults
              (#340): that tail with the image sources and the early fill.
              A room traces 2,048 rays at most (#348): "spatial-refl-field"
              at s_reflectionRays 4096 must print the same rooms and render
              the same, bit for bit, as at 2048, and at 1024 render others.
              Steam Audio's own decoder at order 3 ("spatial-refl3", #124)
              must be in use and keep order 1's early level and tail
              correlation, measured against "spatial-refl" on the same
              machine rather than against a fixed limit (#135). With a
              source beside the listener, on the right at one place and on
              the left at another, its early part must lean to the source's
              side at least as far as order 1's does, and the source on the
              right must be heard further right than the one on the left.
              Then s_reflectionOrderTest (#12) at order 3: the
              split (order 3 for s_reflectionEarlyTime, order 1 after) must
              equal single effects to float rounding (no early part: order 1;
              an early part the whole response: order 3; at the early time,
              orders 0-1 against order 1 and orders 2-3 against order 3 for
              that time), and the share of the energy in orders 2 and 3
              after 0.05, 0.1 and 0.2 s, and how far the early simulation's
              orders 0-1 are from the main one's, are reported. It simulates
              on simulators of its own, so it leaves the live ones alone.
              Then s_reflectionBorrowTest (#105, with s_reflectionBlock 0):
              a slot must receive every new response from the simulation
              while the slot beside it starts new sounds whose positions
              aren't simulated yet, and a slot whose short first sound is
              followed by silence must be kept until its simulation.
              Then s_localSoundTest (#155), with no level loaded and in
              q3dm1: a sound started by S_StartLocalSound, on CHAN_ANNOUNCER
              or on CHAN_LOCAL_SOUND must feed no reflection slot, and with
              no level no sound may; the listener's own CHAN_BODY sound in
              the level must feed one.
  pathing     With Steam Audio, in q3dm1: a sound behind walls must also come
              round them (Steam Audio pathing, baked for the level on first
              use), a sound in the open must get nothing extra, and the saved
              bake must give the same result as a fresh one. A saved bake
              for another build of the map (its checksum changed, #237), or
              from before the bakes held it, is baked again, and the
              engine's graph baked while the demo plays (its map loaded as
              a client of another server loads it) is loaded by a local game
              on the same map. Then, on q3dm1
              and q3dm6, s_pathingCompare between spawn points whose straight
              line is blocked: the engine's own pathing (#87) against Steam
              Audio's, reported (who finds a way round, and the angle between
              the arrivals). At q3dm2's closed door, s_pathingDoorTest (#277):
              without the movers a path goes through the doorway; with the
              door standing, none that short; raised clear, it is back, at
              half halfway through its links' fade. The movers' updates'
              cost is reported. Standing on a q3dm6 jump pad, which is solid
              in the BSP but a trigger, no link is shut. On q3dm19, whose
              bobbing platforms never stop, the movers' cost is reported.
              A capture that follows a playback in the same engine (#318):
              the movers' fade must take its first step under the capture
              from the capture's clock, so the fade's time in all is the
              capture's frames after the first; the retail demo has no door,
              so its sound can't show it.
  imagesource The image sources (#16). s_imageSourceTest box builds shoebox rooms
              in code, each wall of another material: the faces must come out
              as the six walls, and the paths of orders 1 and 2 must be Allen
              and Berkley's images, one for one, with the same delays and
              gains per band to float rounding. Then an A/B with
              s_reflectionTest at the reflection test's places in q3dm1, with
              s_reflectionEarly steamaudio and imagesource, over Steam Audio's
              reflections at order 3 and over the engine's tail, into the
              order-3 early bus and into hoa5's: with Steam Audio the late
              part must stay as it was; over the engine's tail the image
              sources must add to the early part and be repeatable. The
              early parts' levels and the lag between them are reported.
              s_imageSourceTest mover (#229) places a panel as an inline
              model by poses (moved, turned, tilted): its paths must be those
              of the same panel built in place, it must block a wall's path,
              keep its paths' faces as it moves less than the edge, and go
              with no pose. s_imageSourceTest faces (#273): a floor split
              by a T-junction must be one face with no outline on the seam,
              a curved wall's faces must stay on their planes, and a patch
              must be in none. At q3dm2's door, s_reflectionTest: the closed
              door must reflect, and block the paths and the early fill
              through the doorway; the tail's room through it must not be
              heard, and the tracer's fields with the movers must be blocked
              by it, the same on any number of threads (#273).
              A one-sample click over the engine's tail checks that a new
              sound's attack keeps its reflections (#212): its image sources'
              first 10 ms must be heard, not faded in. Then the early fill
              (#212): a click at the same places through the engine's tail
              with the image sources, with s_reflectionFill 1 and 0. The
              fill must raise the first 10 and 20 ms, lower the first 100
              ms a little (the tail waits for the early part's end), within
              limits measured on both builds (#340), and leave the tail
              after the early part as it was. With
              s_reflectionFillDirection 1 (#253), at places beside q3dm1's
              spawns whose field comes from one side, the fill's interaural
              level difference must move toward that side and its interaural
              cross-correlation rise, against the isotropic fill.
              s_reflectionFillDirection 2 (#344), the fill at order 3 on
              hoa5's bus, at the same places: it must render on the bus, keep
              the isotropic fill's level per band, lean toward a lateral
              field's side, and lean the other way with the listener turned
              round; the tracer's order-3 fields must be the same on any
              number of threads.
              s_imageSourceTest air (#218): one tap off a floor, with
              s_airAbsorption off and on; its loss per band must follow ISO
              9613-1 at the tap's path length (500 and 1,000 units).
  field       The engine's tracer (#17, step 1): s_reflectionTest's energy
              fields on q3dm1, q3dm6, q3dm7, q3dm17 and q3tourney2, at three
              spawn points a map, the source 5 m ahead of each. The tracer must run
              on a worker, give every band a decay, and repeat itself exactly
              (and its fields match the golden). With Steam Audio its
              response at the same places is set beside the tracer's, its
              field recovered by fitting the response to its reconstructor's
              bands (the fit must leave little, and a round trip on a known
              field must come back): each place's energy per band, over
              1 s and over the first 50 ms, and EDT over all of them, must agree
              within loose bounds (its rays are randomised); each place's
              decay times, and the cost, are reported, with a table of them.
  motion      With Steam Audio, s_spatialSweepTest renders a turning listener
              and a passing source with the timing of live play, at several
              update rates, with the game thread's and the mixer thread's
              schedules, with s_hrtfInterpolation bilinear and nearest, and
              with s_spatialGlide 0, 1 and 2 (nearest); with the glides, the
              ITD track's lag behind glide 0's for the same sweep.
              Reports how the interaural time and level
              differences follow the movement: the largest step between
              10 ms windows, the deviation from a smoothed track, and the
              spectral change at mix block boundaries. Reported, not checked,
              apart from the renders being repeatable.
  distance    The distance cues of #15, off by default. Air absorption: a
              footstep at 500 and 1,000 units, with s_airAbsorption 0 and 1;
              each band's loss must be ISO 9613-1's (20 C, 50% humidity) on
              the same render. One-shot Doppler: s_spatialSweepTest's pass,
              with s_dopplerOneShot 0 and 1; the delay of one against the
              other, tracked in windows, gives the pitch, which must follow
              1 - v/c of the pass's distance, glided as the engine glides it
              (SP_DOPPLER_GLIDE) and behind by a lag of its updates; with
              stereo panning ("spatial") only, as an HRTF's delays between
              the ears change with direction and the track would take them
              for Doppler. Near field (#13), with the engine's renderers:
              s_spatialTest's placements at 0.25 and 0.5 m with s_nearField
              0 and 1; each ear's change per octave must be the rigid
              sphere's shelf for its distance and angle (nearfield.py), and
              at 2 m nothing may change; with s_nearFieldMaxBoost 3 the
              gains are held at it; s_spatialSweepTest's pass 10 units away
              may gain no ILD step within 30 ms of where it crosses the
              set's 1.2 m; the same pass with a source 192 units across
              keeps its ILD at closest approach; and tables without the
              shelves say so and render as off.
  width       s_spatialWidthTest: each HRTF variant's renderer with the spread
              bus (needs --hrtf-data, which the Steam Audio variants get here
              too), with sources of half-angle 0 to 180 degrees (#88).
              Averaged over sources all over the sphere, the level must stay
              within WIDTH_LEVEL_TOL_DB of point sources, and the interaural
              cross-correlation of a source ahead must fall by WIDTH_IACC_DROP
              from width 0 to 180 degrees. Then s_spatialSweepTest passes a
              source of radius WIDTH_MOTION_RADIUS 32 units from the listener,
              into its sphere and out again, against a point source: the
              renderer's pose may not jump between blocks, the level may not
              step or stray from the point's, the ILD may step no more than
              the point's, and the block boundaries may add no clicks.
  speakers    s_mapSpeakers on q3tourney1 and q3dm7 (#92): the engine's list of
              the map's looping target_speakers must match the map's
              entities, sounds and origins, every loop that baseq3's cgame
              adds with S_AddRealLoopingSound must match a speaker, and no
              other loop. With check, a loop of S_AddLoopingSound's kind
              (CPMA's speakers) must match at each speaker's origin, and
              not just off it. On q3dm0 and q3dm17 (#159): the one-shot
              speakers' sounds take the width with s_ambientOneShots 1, and
              the global speakers' play local with s_globalSpeakersLocal 1;
              neither with 0, except the narration (sound/feedback/), which
              is always local; nor anything else. Then s_levelKeyTest
              (#159): the same map name with another checksum must rebuild
              the speaker list, Steam Audio's reflections (spatial-refl), the
              engine's pathing (spatial-paths), and the image sources and
              the engine tail's rooms (spatial-refl-engine).
  cost        s_spatialCostTest: each HRTF variant's renderer alone, with 8,
              32 and 96 voices of pink noise moving at once; the time per mix
              block and the share of a core. Reported, not checked.
  demo        Plays a demo with video capture (fixed frame time, so audio is
              deterministic) through each backend and extracts the audio.
              Checks run-to-run determinism, golden hashes, and that the
              spatial backend matches the classic one in loudness and timing.
  pull        Rendering in the device callback (s_spatialDriver pull, #6),
              with SDL's dummy driver: q3dm1 plays at periods of 64 and 256
              frames, and s_info must show the callback rendering at that
              period with a block no larger; and a demo captured with pull on
              must give the push golden, as capture renders on the main
              thread. Every other test pins s_spatialDriver push.
  latency     s_latencyClick (#7): a demo is captured with two clicks, and
              each must start at the first sample of the block the command
              printed, in both ears, also with reflections on. s_info must
              print the output line (driver, period, latency below it).
  lead        Only with --only lead, as it runs for about half an hour.
              Plays q3dm6 with 8 bots (addbot) at 125 fps for --lead-seconds per
              setting, at s_spatialMixAhead 0.01, 0.015, 0.02 and 0.04 with
              s_spatialThread 0 and 1, through the system's audio device at
              s_volume 0 (SDL's dummy driver keeps different time); with
              --steamaudio the load includes HRTF, reflections, occlusion and
              pathing, without it the stereo-pan backend only. After a
              20 s warm-up it reports the underruns, the lowest mix lead
              before a fill, and the longest fill on the mixer thread. The
              waits count frames, so a setting fails if its wall-clock time
              is over 2 minutes longer than the play it measures (sleep, or a
              lower frame rate); on macOS, caffeinate -i keeps the computer
              awake.

Golden hashes depend on the compiler and CPU (floating point), so
golden.json keeps one table per build, named as the Makefile names the
release folder (linux-x86_64, darwin-aarch64, ...). Each host checks and
--update-golden records its own table; regenerate after an intended change.
The determinism and A/B checks are portable.

With --steamaudio (or STEAMAUDIO_LIB) pointing at the Steam Audio library
(libphonon.so, libphonon.dylib or phonon.dll), the
spatial backend is also tested with HRTF ("spatial-hrtf"), and height must
then be audible. Adding --hrtf-file (or HRTF_FILE) with a full-sphere SOFA
file (e.g. SADIE II D1_48K_24bit_256tap_FIR_SOFA.sofa) adds "spatial-sofa",
where directly below must also differ from 45 degrees below. Its goldens are
for SADIE's file as downloaded, not one cooked by tools/audio/hrtf_cook.py
(#280): the "hrtf-file" golden, the file's MD5, says which file was given.

Needs: python3, numpy, retail Quake 3 data (pak0.pk3 ... pak8.pk3). Other
pk3s in the data folder's baseq3 (higher-quality sounds, mods) are left out:
the tests run on a folder of links to pak0-pak8 in the work dir. A macOS
build's own baseq3 (make qvm-pk3's QVMs) isn't read either.

Example:
  tests/audio/run_audio_tests.py --basepath ~/Downloads/q3a

Without the retail data (tests/audio/run_retail_free.py, CI): --basegame
runs another base game folder of --basepath (fs_basegame), --sound plays
another sound from it in place of the retail footstep, and --no-golden leaves
the golden hashes unchecked, as they are renders of the retail sound. The
image-source A/B half is skipped when the game data has no q3dm1. --json
writes every result row.
"""

import argparse
import glob
import hashlib
import json
import math
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zipfile

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, "tools", "audio"))
from erb import erb_bands  # noqa: E402  (tools/audio, shared with the HRTF cooker)
from air import iso9613_db_per_m  # noqa: E402  (tools/audio, beside the engine's air absorption filter)
import nearfield  # noqa: E402  (tools/audio: the near-field shelves the cooker writes)
import hrtf_tables  # noqa: E402
sys.path.insert(0, os.path.join(REPO, "tests", "common"))
from engine_launch import engine_command, engine_env, headless_video_driver, host_build  # noqa: E402  (tests/common: every harness starts the engine through it)
GOLDEN = os.path.join(HERE, "golden.json")
# the HRTF tables shipped with the engine (data/hrtf, #340): s_hrtfData's
# default, and --hrtf-data's, so every build's goldens are of the same bytes
SHIPPED_HRTF = os.path.join(REPO, "data", "hrtf", "sadie2-d1-48k.hrtf")
SHIPPED_HRTF_PATH = "hrtf/sadie2-d1-48k.hrtf"   # s_hrtfData's default, in the game's file system or <binary dir>/baseq3
BASEGAME = "baseq3"     # the game data's folder under basepath (--basegame)

POSITIONAL_SOUND = "sound/player/footsteps/boot1.wav"
DEMO = "four"
OCCLUSION_MAP = "q3dm1"
REFL_VARIANT = "spatial-refl"
REFL_MAGLS_VARIANT = "spatial-refl-magls"     # the same, decoded by the engine's MagLS decoder (--hrtf-data)
REFL_VARIANTS = (REFL_VARIANT, REFL_MAGLS_VARIANT)
REFL3_VARIANT = "spatial-refl3-magls"       # spatial-refl-magls at s_reflectionOrder 3 (#12): the reflection test, and the demo test for its cost
REFL3_SA_VARIANT = "spatial-refl3"           # spatial-refl at s_reflectionOrder 3: Steam Audio's own decoder at order 3 (#124), the reflection test only
REFL_ENGINE_VARIANT = "spatial-refl-engine"  # the engine's late tail (#17) with the estimate's rooms, no Steam Audio (--hrtf-data); repeatable, so it has a demo golden
REFL_FIELD_VARIANT = "spatial-refl-field"    # that tail with its rooms from the tracer's fields (#216), the default (#267); repeatable too
# those two pin s_reflectionEarly none: the tail alone, as their goldens were recorded
REFL_DEFAULT_VARIANT = "spatial-refl-default"  # the reflections' defaults (#340): the field tail, the image sources and the early fill
ENGINE_TAIL_VARIANTS = (REFL_ENGINE_VARIANT, REFL_FIELD_VARIANT, REFL_DEFAULT_VARIANT)
# The engine's early part and reverb at the tones they were calibrated at
# against Steam Audio's (#261, #275). Their defaults are duller, chosen by
# ear (#275); a check of that calibration runs at these instead
CALIBRATED_TONES = ["+set", "s_reflectionEarlyTone", "1", "+set", "s_reflectionTailHighDecay", "1"]
REFL_MAGLS_VARIANTS = (REFL_MAGLS_VARIANT, REFL3_VARIANT) + ENGINE_TAIL_VARIANTS  # decoded by the tables' MagLS decoders
REFL_ORDER_TOLERANCE = 1e-5          # the order-3 split against single effects, relative to the peak
PATH_ENGINE_VARIANT = "spatial-refl-paths"  # spatial-refl with the engine's own pathing (#87)
PATHS_VARIANT = "spatial-paths"         # the engine's renderer and pathing, no Steam Audio (#87, --hrtf-data)
ENGINE_PATH_VARIANTS = (PATH_ENGINE_VARIANT, PATHS_VARIANT)
NOT_GOLDEN = REFL_VARIANTS + (REFL3_VARIANT, REFL3_SA_VARIANT, PATH_ENGINE_VARIANT)  # ray tracing is randomised
# spatial-refl-default is golden: under capture the image sources' checks
# and the early fill's traces run in step with the mix, as the tail's rooms
# do, not on their workers' clocks (#347)
REFLECTION_TEST_ONLY = (REFL3_SA_VARIANT,)   # not captured by the demo test
REFL_SPAWNS = (0, 3)                 # q3dm1 spawn points with open space 128 units ahead
REFL_BORROW_ROUNDS = 4               # s_reflectionBorrowTest's simulations (#105)
REFL_LEVEL_DB = (-20.0, 3.0)         # reflections relative to the direct sound, default s_reflectionGain
REFL_T60 = (0.2, 3.0)                # seconds
REFL_MAX_HF_CORR = 0.75              # ear correlation of the tail above 1 kHz (diffuse field)
# Expected to fail on this build while the engine says it runs this tracer
# (#135): Steam Audio 4.8.1's arm64 build decodes the tail with a SOFA HRTF
# at 0.80-0.83. The same input passes through the MagLS decoder, with Steam
# Audio's own HRTF, and on the library's x86-64 slice with either tracer.
# arm64's slice has no Embree, so it always runs the built-in tracer; one
# that gains Embree, or a tail back under the limit, is checked as anywhere
REFL_DIFFUSE_XFAIL = ("darwin-aarch64", "built-in ray tracer")
REFL_COHERENCE_RANGE = (100.0, 8000.0)  # Hz: the tail's coherence against the tables' COHR (MagLS decoder)
REFL_COHERENCE_RMS = 0.35            # RMS difference over the ERB bands: 0.25-0.28 at SA_DIFFUSE_GAIN 1, 0.37-0.76 at 0.5 or less
# Run to run, and the lane against no lane (separate simulations of
# randomised rays; Steam Audio 4.8.1 takes no seed): the level, and the decay
# as the early decay time (EDT, the energy decay curve's fit from 0 to -10 dB)
# and T30 (its fit from -5 to -35 dB), both relative. Not the decay-time
# check's T60, from where the curve crosses -5 and -25 dB: at spawn 3 the
# curve bends between those, so a run's crossing lands either side of the
# bend (0.93 s or 1.35 s), and on main 7 of 20 runs failed (#200): the
# repeatable checks at 20%, or the lane's at 30%.
# Measured on linux-x86_64 over 20 runs of the group: each variant's two runs
# (spatial-refl, -magls, refl3, refl3-magls) and each lane block against no
# lane, at spawns 0 and 3, the largest difference of any pair:
#   level 0.47 dB (lane 512, spawn 0), the two runs at most 0.24 dB
#   EDT  11.2% (lane 512, spawn 3), the two runs at most 8.4%; 90th
#        percentiles 1.9-7.8%
#   T30  20.5% (refl3, spawn 0), else at most 16%; 90th percentiles 5.5-12%
#   (the crossings' T60: 47.5%, lane 256 spawn 3)
# The EDT's limit is 1.8 times the largest EDT. The EDT's fit starts where the
# reflections segment does, so the lane's delay adds about 1% to the lane's EDT.
# spatial-refl-engine's two runs are identical (0 in each).
# T30, measured again for spatial-refl3 (#224), which failed at 30% on both
# builds. The decay has two slopes (EDT about 1.2-1.6 s, T30 about 0.9-1.3 s),
# and the knee lies inside T30's fit, which makes T30 the noisiest of the three.
# Largest difference of any pair, against the first run's T30:
#   linux-x86_64, 25 more runs (each variant's two runs and each lane block):
#     refl3 23.2% (spawn 3, one render at 0.92 s against 1.04-1.21 s), else
#     at most 17.0% (lane 512); no failures; level at most 0.60 dB (lane
#     512), EDT at most 9.8% (lane 512), refl3's 4.7%
#   darwin-aarch64, 10 runs (Matt, #224; from the printed figures, about +-1%;
#     no lane rows): refl3 34.4% (spawn 0, 0.90 s against 1.21 s: a
#     failure), else at most 24.8%; level at most 0.3 dB, EDT at most 4.5%
# At refl3's spawn 0 on darwin the T30 has two modes, 0.90-1.08 s and
# 1.18-1.30 s (on linux it stays 0.86-1.02 s), so a pair can be 1.44 times
# apart (1.30 s against 0.90 s). So T30 is checked as the ratio of the two,
# either way round, at most 1.6: the modes' ends seen so far, with room for
# their real ends being wider. The other variants and the lane rows share it:
# they run the same simulation, and darwin's reach 25%. The EDT does most of the
# work of catching a change in decay. Over the 300 pairs of the 25 linux runs,
# with the second render altered, the old 30% against the first run's T30 and
# this ratio fail: +15 dB/s of decay 266 and 255; 10 dB/s slower 136 and 121;
# +2 dB, +20 dB/s or 15 dB/s slower at least 297 each; nothing altered, none.
REFL_REPEAT_DB = 1.5                 # dB
REFL_REPEAT_EDT = 0.2                # relative
REFL_REPEAT_T30 = 0.6                # the T30s' ratio, larger over smaller, at most 1 + this
REFL3_EARLY = 0.1                    # s: s_reflectionEarlyTime's default, the part order 3 decodes at order 3
REFL3_SA_EARLY_DB = REFL_REPEAT_DB   # Steam Audio's decoder: the early part's level at order 3 against order 1's
# ...and the tail's ear correlation above 1 kHz, at most this much above
# order 1's (#258). Each side is the mean of two renders, and order 3's are
# separate simulations from order 1's, so Steam Audio's random rays move it.
# Order 3 minus order 1, per build (each the golden table's name, host_build):
#   linux-x86_64, 20 runs per HRTF (#259):
#     Steam Audio's own HRTF: spawn 0 +0.001 .. +0.030 (sd 0.008), spawn 3
#       +0.020 .. +0.061 (sd 0.009, 3 of 20 past the old 0.05); the two
#       spawns' mean +0.019 .. +0.035 (sd 0.005)
#     SADIE II D1: spawn 0 -0.056 .. -0.011, spawn 3 -0.005 .. +0.023; the
#       mean -0.026 .. 0.000
#   darwin-aarch64, M4 Max (#258, #281):
#     Steam Audio's own HRTF, 20 runs: spawn 0 -0.036 .. -0.004 (sd 0.008),
#       spawn 3 +0.057 .. +0.110 (sd 0.014, mean +0.076 against linux's
#       +0.042); the two spawns' mean +0.016 .. +0.052 (sd 0.009)
#     SADIE II D1, 10 runs: spawn 0 -0.015 .. -0.011, spawn 3 -0.005 ..
#       +0.003; the mean -0.010 .. -0.005
# Spawn 3 sits well above zero with Steam Audio's HRTF, so one row's limit has
# little room over the noise. Each build's limits are the largest rise seen
# plus three sd, to two places: linux each spawn 0.09 (0.061 + 0.027) and the
# mean 0.05 (0.035 + 0.015); darwin each spawn 0.15 (0.110 + 0.042) and the
# mean 0.08 (0.052 + 0.027). At linux's limits, 2 of darwin's 20 runs failed.
# Per build, so linux stays as sensitive as it was; a build with no data
# of its own gets the wider of each.
# With order 3's early part pulled toward one plane wave from straight up
# (a temporary linux build, 3 runs per HRTF and strength), the mean failed
# every run at full and at 3/4 strength with both HRTFs, at half strength
# every run with Steam Audio's HRTF and 1 of 3 with SADIE II's (its mean
# +0.045: SADIE's sits lower, so it has more room). The whole order-3
# response pulled a quarter of the way failed every row. Unaltered, none
# failed. Again on linux with this split (#281), the whole response pulled
# half way: rises +0.31 and +0.36, the mean +0.33, every row failed twice,
# well past darwin's limits too. Not yet run on darwin itself.
REFL3_SA_CORR = {                    # build: (each spawn, the mean over the spawns)
    "linux-x86_64": (0.09, 0.05),
    "darwin-aarch64": (0.15, 0.08),
}
# ...and left and right: s_reflectionTest's listener faces +x, so a source
# along -y is on the right and along +y on the left. At most of q3dm1's spawn
# points one side is in a wall within 128 units, which leaves the reflections
# silent; spawn 0 is open on the right and spawn 4 on the left. The early
# part's lean toward the source's side (its ILD, positive when the right ear is
# louder, times the side), on darwin-aarch64 at order 1 and order 3: with the
# SOFA, 2.0 and 2.7-2.9 dB at spawn 0, 3.0-3.1 and 4.3-4.4 dB at spawn 4; with
# Steam Audio's own HRTF, -0.9 and -0.5 dB (it leans left), 1.8 and 2.4 dB.
# Repeat runs agreed within 0.2 dB.
REFL3_SA_SIDES = ((0, 1), (4, -1))   # (spawn, side): 1 on the right, -1 on the left
REFL3_SA_SIDE_UNITS = 128            # the source's distance from the listener
REFL3_SA_LEAN_DB = 1.0               # order 3's lean toward the source's side, at least order 1's less this
REFL3_SA_APART_DB = 0.5              # order 3: the right place's ILD over the left place's, at least
# the reflection lane (#14): s_reflectionTest with s_reflectionBlock 0 (no
# lane) against each lane block; the reflections must come the lane's delay
# later, at the same level and decay (separate simulations: randomised rays)
LANE_BLOCKS = (256, 512)
LANE_LAG_MS = 1.5                    # the envelope's lag against no lane's, within this of the lane's delay
LANE_LAG_RANGE = 0.05                # seconds searched
# s_imageSourceTest box (#16): room size, source, listener
IS_BOXES = (((320, 256, 192), (100, 80, 60), (230, 170, 120)),
            ((500, 300, 200), (37, 250, 21), (400, 41, 177)),
            ((1024, 96, 400), (900, 10, 390), (12, 85, 7)))
IS_BOX_DELAY_REL = 1e-6              # delay difference relative to the path's delay (float rounding)
IS_BOX_GAIN_REL = 1e-6               # gain difference, relative
# s_reflectionTest with s_reflectionEarly steamaudio, then imagesource (#16):
# name -> (base variant, extra settings); the variants need --steamaudio and --hrtf-data
IS_AB_CASES = {
    "Steam Audio, order 3 early bus": ("spatial-refl3-magls", []),
    "Steam Audio, hoa5's bus": ("spatial-refl3-magls", ["+set", "s_hrtfRenderer", "hoa5"]),
    "engine tail, hoa5's bus": ("spatial-refl-engine", []),
    "engine tail, order 3 early bus": ("spatial-refl-engine", ["+set", "s_hrtfRenderer", "voice"]),
}
IS_AB_EARLY = 0.1                    # s_reflectionEarlyTime's default: the early part's end
IS_AB_LATE_FROM = 0.2                # s: the late part's energy is compared from here
IS_AB_KEEP_DB = 1.5                  # s_imageSourceHandOver keep: the early part's level against Steam Audio's alone (rays randomised)
# Steam Audio's late part with and without the image sources: two separate
# simulations, whose rays are randomised (#233). A row's dB against Steam
# Audio's alone, keep and cut, at both spawns of both cases:
#   linux-x86_64, 20 runs (160 rows): -1.37 to +0.70, sd 0.39; cut at
#     spawn 0 is centred near -0.5, the others near 0
#   linux-x86_64, 9 more runs with every core busy (72 rows): -1.75 to +0.55
#   darwin-aarch64, 10 runs (Matt, #233; 80 rows): -1.10 to +0.90
#   one linux run during #231: -1.95, which failed the old 1.5
# So a row is allowed 2.5 dB: room past -1.95. That alone would catch a 2 dB
# change in only 52 of 312 rows (-2 dB) or 20 (+2 dB). So a level change is
# caught by the mean of a case's two spawns, for keep and for cut: over the
# 39 runs it reaches 0.86 dB (linux -0.86 .. +0.38, darwin -0.52 .. +0.49),
# allowed 1.3.
# Every recorded row shifted by -2 dB fails that mean in 156 of 156 groups,
# +2 dB in 153, -1.5 dB 138, +1.5 dB 96; unshifted, none. With the engine's
# Steam Audio response scaled by +-2 dB under the image sources (keep and
# cut), all 16 means failed over four runs. Blind spots: cut sits near
# -0.25, so a rise has more room than a fall (+1.5 dB fails 96 means, -1.5
# 138); a change at one spawn only reaches the mean at half size, so only
# the 2.5 dB row guards it.
IS_AB_LATE_DB = 2.5                  # each row
IS_AB_LATE_MEAN_DB = 1.3             # the mean of a case's two spawns, for keep and for cut
IS_AB_ADDED_DB = -30.0               # over the engine's tail, what the image sources add to the early part, against the tail's there, at least
IS_AB_AHEAD = (128, 64)              # units from the listener to the source: the A/B's, and a second for Steam Audio's time origin
IS_AB_UNITS_PER_S = 340.0 * 32       # the speed of sound in units
IS_AB_ONSET_DB = 20.0                # an early part's onset: its envelope within this of its peak
IS_AB_REPEAT = 1e-4                  # the engine's tail with the image sources is repeatable: largest difference, of the peak
IS_CLICK = "sound/test/click.wav"     # written by the A/B: one sample at full scale, then 100 ms of silence
IS_CLICK_FIRST = 0.01                # s: the attack's window
IS_CLICK_MIN_DB = -30.0              # the image sources' energy in it over the direct sound's, at least (#212: about -16; faded in, -45)
AB_REFL_MIN_ENVELOPE_CORR = 0.75
AB_REFL_MAX_LEVEL_DIFF_DB = 3.0
EYE_HEIGHT = 26
# q3dm2: a closed double door (inline models *1 and *2, 64x20x194 each, at
# y -2526..-2506); the player is parked well away so it stays closed
DOOR_MAP = "q3dm2"
BOB_MAP = "q3dm19"          # twelve func_bobbing platforms, 300 to 670 units of travel, that never stop (#277)
BOB_SECONDS = 10
PAD_MAP = "q3dm6"           # jump pads (trigger_push) whose brushes are solid in the BSP, and no other brush entity (#277)
# q3dm7: a teleporter (trigger_teleport, 48x16x94) whose brush is solid in the
# BSP, with the floor clear either side along y (#297). q3dm6's jump pads are
# 8 units high on the floor, so no ray through one keeps the world clear.
TRIGGER_MAP = "q3dm7"
TRIGGER_OUT = 64            # the listener and the source stand this far out from its bounds
DOOR_PLAYER = (-1950, -2850, 40)
DOOR_LISTENER = (-1950, -2612, 60)
DOOR_SOURCE = (-1950, -2420, 60)
DOOR_OWN_SOURCE = (-1952, -2516, 97)    # *2's midpoint, where the cgame plays its own sounds (CG_SetEntitySoundPosition)
DOOR_OWN_MARKER = "pathingdoortest-own-sound"

# motion test: (mode, rate) for s_spatialSweepTest; yaw in deg/s, pass in units/s
MOTION_RUNS = (("yaw", 90), ("yaw", 360), ("yaw", 720), ("pass", 320))
MOTION_UPDATE_HZ = (60, 125, 250)
MOTION_SCHEDULES = ("frame", "device")     # game thread, mixer thread
MOTION_INTERPOLATIONS = ("bilinear", "nearest")    # s_hrtfInterpolation
MOTION_GLIDES = (0, 1, 2)                          # s_spatialGlide, rendered with nearest only
MOTION_LAG_RANGE = 0.05                            # seconds searched for the lag between ITD tracks
ITD_WINDOW = 0.010                         # seconds
TRACK_HOP = 0.0025                         # seconds between windows
ITD_MAX_FREQ = 1500.0                      # GCC-PHAT band
ITD_MAX_LAG = 0.001                        # seconds
ILD_BAND_RANGE = (250.0, 15000.0)          # Hz, one ERB per band
TRACK_SMOOTH_HZ = 10.0                     # cutoff of the smoother that stands in for the movement
ITD_DEVIATION_US = 20.0                    # windows further than this from the smoothed track are counted
MIX_BLOCK = 256                            # s_spatialBlock, pinned for every run
DEVICE_FRAMES = 512                        # SP_DEVICE_FRAMES in snd_spatial.c

# name -> extra engine arguments. "spatial" is pinned to stereo panning with
# occlusion and reflections off, so it stays directly comparable with the
# classic mixer: the engine's reflections, the default since #340, need no
# library, so they would otherwise play.
VARIANTS = {
    "base": ["+set", "s_backend", "base"],
    # the classic mixer hard-clips, so the limiter is off for the like-for-like comparison
    "spatial": ["+set", "s_backend", "spatial", "+set", "s_spatialHRTF", "0", "+set", "s_occlusion", "0", "+set", "s_limiter", "0",
                "+set", "s_reflections", "0"],
}

# s_spatialTest's placements (snd_spatial.c): forward, left, up
PLACEMENT_DIRS = {"front": (1, 0, 0), "right": (0, -1, 0), "back": (-1, 0, 0), "left": (0, 1, 0),
                  "above": (0, 0, 1), "below": (0, 0, -1), "front_up": (1, 0, 1), "front_down": (1, 0, -1)}
# the engine's own renderers against their tables (check_placements)
PLACEMENT_ITD_US = 10.0
PLACEMENT_ILD_DB = 0.1
PLACEMENT_WINDOW = 4096     # frames of each placement for the ITD
PLACEMENT_MARGIN = 16       # samples before the voice renderer's reference, so its fractional delays don't wrap

# the engine's own renderers, which --hrtf-data adds: variant -> (s_hrtfRenderer, how its start line begins)
OWN_RENDERERS = {"spatial-voice": ("voice", "voice renderer"),
                 "spatial-hoa5": ("hoa5", "order-5 Ambisonics renderer")}
# variants that render with an HRTF, and those whose HRTF covers the full sphere
HRTF_VARIANTS = ("spatial-hrtf", "spatial-sofa") + tuple(OWN_RENDERERS)
FULL_SPHERE_VARIANTS = ("spatial-sofa",) + tuple(OWN_RENDERERS)

# s_limiter's ceiling (SP_LIM_CEILING in snd_spatial.c)
LIMITER_CEILING = 0.98

# A/B thresholds between the classic and spatial backends on the demo
AB_MIN_ENVELOPE_CORR = 0.93
AB_MAX_LEVEL_DIFF_DB = 0.5
AB_HRTF_MIN_ENVELOPE_CORR = 0.85
AB_HRTF_MAX_LEVEL_DIFF_DB = 2.0


# ---------------------------------------------------------------------------
# helpers

class Results:
    def __init__(self):
        self.rows = []

    def write_json(self, path):
        with open(path, "w") as f:
            json.dump([dict(name=n, status=s, detail=d) for n, s, d in self.rows], f, indent=1)

    def add(self, name, status, detail=""):
        self.rows.append((name, status, detail))
        print(f"  [{status}] {name}" + (f": {detail}" if detail else ""), flush=True)

    @property
    def failed(self):
        return [r for r in self.rows if r[1] == "FAIL"]


def md5(path):
    h = hashlib.md5()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def tables_digest(path):
    """MD5 of an HRTF tables file's chunks but NOTE, whose text names the file
    and the day it was cooked, so the same tables give the same digest on any
    machine and day."""
    import hrtf_tables
    _, chunks = hrtf_tables.read(path)
    h = hashlib.md5()
    for cid, value in chunks.items():
        if cid != "NOTE":
            h.update(cid.encode("ascii") + str(value.shape).encode("ascii") + value.tobytes())
    return h.hexdigest()


def run_engine(args, home, extra, audio_device=False, timeout=None, default_tables=False):
    """The engine's output, run with extra after the harness's own settings.
    s_hrtfData is cleared first, unless default_tables: a variant names the
    tables it plays with, and the others play with none, as their goldens
    were recorded before the shipped tables became the default (#340)."""
    if not default_tables:
        extra = ["+set", "s_hrtfData", '""'] + extra
    if BASEGAME != "baseq3":
        # the engine writes to <home>/<fs_basegame>; the tests read <home>/baseq3
        os.makedirs(os.path.join(home, "baseq3"), exist_ok=True)
        if not os.path.lexists(os.path.join(home, BASEGAME)):
            os.symlink("baseq3", os.path.join(home, BASEGAME))
        extra = ["+set", "fs_basegame", BASEGAME] + extra
    env = engine_env()
    if not audio_device:
        env["SDL_AUDIODRIVER"] = "dummy"
    if args.video_driver:
        env["SDL_VIDEODRIVER"] = args.video_driver
    # only basepath's data (retail_base), nothing from beside a macOS build
    cmd = engine_command(args.engine, args.basepath, home) + [
        "+set", "r_mode", "-1", "+set", "r_customwidth", "320", "+set", "r_customheight", "240",
        "+set", "r_fullscreen", "0", "+set", "in_nograb", "1", "+set", "com_skipIdLogo", "1",
        # the goldens and the block-boundary measurements are for 256-frame
        # blocks, mixed ahead into the device's buffer (the pull test sets its own)
        "+set", "s_spatialBlock", str(MIX_BLOCK), "+set", "s_spatialDriver", "push",
    ] + extra
    p = subprocess.run(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       text=True, errors="replace", timeout=timeout or args.timeout)
    return p.stdout


def exec_script(home, name, lines):
    """Writes console commands to <home>/baseq3/<name>.cfg and returns the
    arguments that run it. The engine keeps at most 32 "+" commands from its
    command line (MAX_CONSOLE_LINES in code/qcommon/common.c), so long
    command lists go through a config file."""
    os.makedirs(os.path.join(home, "baseq3"), exist_ok=True)
    with open(os.path.join(home, "baseq3", name + ".cfg"), "w") as f:
        f.write("\n".join(lines) + "\n")
    return ["+exec", name + ".cfg"]


def air_band_losses(dry, wet, rate, units):
    """Air absorption's loss in each of AIR_BANDS, wet against dry (frames, or
    frames x channels, whose power adds), against ISO 9613-1's at units
    (#15): ISO's loss weighted by the render's own spectrum in the band.
    (largest difference in dB, a report row)."""
    def power(x):
        p = np.abs(np.fft.rfft(x, axis=0)) ** 2
        return p.sum(axis=1) if p.ndim > 1 else p
    p0, p1 = power(dry), power(wet)
    f = np.fft.rfftfreq(len(dry), 1 / rate)
    iso = 10 ** (-iso9613_db_per_m(f) * units / UNITS_PER_METRE / 10)
    worst, row = 0.0, []
    for lo, hi in AIR_BANDS:
        sel = (f >= lo) & (f < hi)
        got = 10 * np.log10(p1[sel].sum() / p0[sel].sum())
        want = 10 * np.log10((p0[sel] * iso[sel]).sum() / p0[sel].sum())
        worst = max(worst, abs(got - want))
        row.append("%.1f-%.1f kHz %+.2f dB (ISO %+.2f)" % (lo / 1000, hi / 1000, got, want))
    return worst, "%d units (%.0f m): %s" % (units, units / UNITS_PER_METRE, ", ".join(row))


def read_wav(path):
    """16-bit PCM WAV -> (float array [frames, channels], rate)."""
    with open(path, "rb") as f:
        return parse_wav(f.read(), path)


def parse_wav(data, path):
    """The bytes of a 16-bit PCM WAV -> (float array [frames, channels], rate)."""
    if data[:4] != b"RIFF" or data[8:12] != b"WAVE":
        raise ValueError(f"{path}: not a WAV file")
    pos, fmt, pcm = 12, None, None
    while pos + 8 <= len(data):
        cid, size = data[pos:pos + 4], struct.unpack("<I", data[pos + 4:pos + 8])[0]
        body = data[pos + 8:pos + 8 + size]
        if cid == b"fmt ":
            fmt = struct.unpack("<HHIIHH", body[:16])
        elif cid == b"data":
            pcm = body
        pos += 8 + size + (size & 1)
    tag, channels, rate, _, _, bits = fmt
    if tag != 1 or bits != 16:
        raise ValueError(f"{path}: expected 16-bit PCM")
    return np.frombuffer(pcm, "<i2").astype(np.float64).reshape(-1, channels) / 32768.0, rate


def extract_avi_audio(path):
    """Audio track of a Quake3e AVI capture -> (float array [frames, channels], rate)."""
    with open(path, "rb") as f:
        data = f.read()
    fmt, chunks = None, []
    stream_types, current = [], None

    def walk(start, end):
        nonlocal fmt, current
        pos = start
        while pos + 8 <= end:
            cid = data[pos:pos + 4]
            size = struct.unpack("<I", data[pos + 4:pos + 8])[0]
            body_start = pos + 8
            if cid in (b"RIFF", b"LIST"):
                walk(body_start + 4, min(body_start + size, end))
            elif cid == b"strh":
                current = data[body_start:body_start + 4]
                stream_types.append(current)
            elif cid == b"strf" and current == b"auds":
                fmt = struct.unpack("<HHIIHH", data[body_start:body_start + 16])
            elif cid[2:] == b"wb":
                chunks.append(data[body_start:body_start + size])
            pos = body_start + size + (size & 1)

    walk(0, len(data))
    if fmt is None:
        raise ValueError(f"{path}: no audio stream")
    tag, channels, rate, _, _, bits = fmt
    if tag != 1 or bits != 16:
        raise ValueError(f"{path}: expected 16-bit PCM audio")
    pcm = b"".join(chunks)
    return np.frombuffer(pcm, "<i2").astype(np.float64).reshape(-1, channels) / 32768.0, rate


def envelope(a, rate, win=0.02):
    n = int(rate * win)
    m = len(a) // n
    return np.sqrt((a[:m * n].reshape(m, n, a.shape[1]) ** 2).mean(axis=1))


class NoGolden(dict):
    """The golden table under --no-golden: empty, and never written."""


def load_golden(build):
    """(whole file, this build's table); the table is created if missing."""
    data = {}
    if os.path.exists(GOLDEN):
        with open(GOLDEN) as f:
            data = json.load(f)
    return data, data.setdefault(build, {})


def check_golden(results, golden, key, digest, update):
    if update:
        golden[key] = digest
        results.add(f"golden {key}", "UPDATED", digest)
    elif isinstance(golden, NoGolden):
        results.add(f"golden {key}", "SKIP", "not checked (--no-golden)")
    elif key not in golden:
        results.add(f"golden {key}", "SKIP", "no golden yet (run with --update-golden)")
    elif golden[key] == digest:
        results.add(f"golden {key}", "PASS")
    else:
        results.add(f"golden {key}", "FAIL", f"got {digest}, expected {golden[key]}")


# ---------------------------------------------------------------------------
# tests

def test_default_tables(args, work, results):
    """s_hrtfData's default (#340): the build installs the shipped tables into
    baseq3/hrtf/ beside its binary, and with nothing set the spatial backend
    finds them there, though the base path is another folder (retail_base),
    and plays hoa5 with them."""
    installed = os.path.join(os.path.dirname(os.path.abspath(args.engine)), "baseq3", SHIPPED_HRTF_PATH)
    if not os.path.exists(installed):
        results.add("default tables: installed", "FAIL",
                    f"no {installed}: the build installs data/hrtf there (make release, CMake, msbuild)")
        return
    if md5(installed) != md5(SHIPPED_HRTF):
        results.add("default tables: installed", "FAIL", f"{installed} differs from {SHIPPED_HRTF}: rebuild")
        return
    results.add("default tables: installed", "PASS", installed)
    print("default tables test")
    home = os.path.join(work, "default-tables")
    shutil.rmtree(home, ignore_errors=True)
    os.makedirs(home)
    out = run_engine(args, home, ["+set", "s_backend", "spatial", "+wait", "5", "+quit"],
                     default_tables=True)
    want = "order-5 Ambisonics renderer, " + os.path.basename(SHIPPED_HRTF_PATH)
    if want in out:
        results.add("default tables: hoa5 plays them", "PASS", "with s_hrtfData unset")
    else:
        results.add("default tables: hoa5 plays them", "FAIL", f"no '{want}' in the engine log:\n" + out[-2000:])


def test_positional(args, work, results, golden, variant):
    hrtf = variant in HRTF_VARIANTS
    print(f"positional test ({variant})")
    home = os.path.join(work, f"positional-{variant}")
    shutil.rmtree(home, ignore_errors=True)
    os.makedirs(home)
    out = run_engine(args, home, VARIANTS[variant] + [
        "+s_spatialTest", POSITIONAL_SOUND, "positional.wav",
        "+quit",
    ])
    if hrtf and "HRTF)" not in out:
        results.add(f"[{variant}] HRTF active", "FAIL", "Steam Audio did not load; engine log:\n" + out[-2000:])
        return
    if variant in OWN_RENDERERS and OWN_RENDERERS[variant][1] not in out:
        results.add(f"[{variant}] renderer", "FAIL", f"the {OWN_RENDERERS[variant][1]} did not start; engine log:\n" + out[-2000:])
        return
    if variant == "spatial-sofa" and "built-in HRTF" in out:
        results.add(f"[{variant}] HRTF file loaded", "FAIL", "fell back to the built-in HRTF; engine log:\n" + out[-2000:])
        return
    rms = {}
    for line in out.splitlines():
        if line.startswith("spatialtest: ") and "rmsL=" in line:
            _, name, l, r = line.split()
            rms[name] = (float(l.split("=")[1]), float(r.split("=")[1]))
    wav = os.path.join(home, "baseq3", "positional.wav")
    if not rms or not os.path.exists(wav):
        results.add(f"[{variant}] positional render", "FAIL", "no output; engine log:\n" + out[-2000:])
        return
    results.add(f"[{variant}] positional render", "PASS", f"{len(rms)} placements")

    def ok(name, cond, detail):
        results.add(f"[{variant}] {name}", "PASS" if cond else "FAIL", detail)

    audio, rate = read_wav(wav)

    # HRTF separates the ears with level, spectrum and delay, so broadband
    # level differences are much smaller than with hard panning.
    ratio = 1.2 if hrtf else 2.0
    tol = 0.05 if hrtf else 1e-6
    ok("left/right: 'right' is louder in the right ear", rms["right"][1] > ratio * rms["right"][0],
       "L=%.4f R=%.4f" % rms["right"])
    ok("left/right: 'left' mirrors 'right'",
       abs(rms["left"][0] - rms["right"][1]) <= tol * rms["right"][1]
       and abs(rms["left"][1] - rms["right"][0]) <= tol * rms["right"][1] + 1e-9, "")
    if variant in FULL_SPHERE_VARIANTS and args.hrtf_data:
        # a measured set isn't symmetric at the front (SADIE II D1 is 0.45 dB
        # heavier on the right, #185): centred is as the set's own front, the
        # test sound through the tables cooked from it
        renderer = OWN_RENDERERS[variant][0] if variant in OWN_RENDERERS else "voice"
        got = 20 * np.log10(rms["front"][1] / rms["front"][0])
        want = table_cues(args, renderer, ["front"], rate)["front"][1]
        ok("front is centred, as the HRTF set's own front", abs(got - want) <= PLACEMENT_ILD_DB,
           "ILD %+.2f dB, the set's %+.2f dB (limit %.2f dB)" % (got, want, PLACEMENT_ILD_DB))
    else:
        ok("front is centred", abs(rms["front"][0] - rms["front"][1]) <= tol * rms["front"][0], "L=%.4f R=%.4f" % rms["front"])

    # Height: with only per-ear gains, sounds above/below/level are identical.
    # Compare the rendered audio itself, not just levels (HRTF changes spectra).
    seg = len(audio) // len(rms)
    names = list(rms.keys())
    seg_of = {n: audio[i * seg:(i + 1) * seg] for i, n in enumerate(names)}
    def differs(a, b):
        return float(np.sqrt(((seg_of[a] - seg_of[b]) ** 2).mean()))
    d_above = differs("above", "front")
    d_below = differs("below", "front")
    d_updown = differs("above", "below")
    detail = "rms diff above-front %.5f, below-front %.5f, above-below %.5f" % (d_above, d_below, d_updown)
    height_ok = min(d_above, d_below, d_updown) > 1e-4
    if hrtf:
        ok("height is audible (above/below/level differ)", height_ok, detail)
        ok("front/back differ", differs("front", "back") > 1e-4, "rms diff %.5f" % differs("front", "back"))
        # the built-in HRTF has no data below about -45 degrees
        d_low = differs("below", "front_down")
        if variant in FULL_SPHERE_VARIANTS:
            ok("directly below differs from 45 degrees below", d_low > 1e-4, "rms diff %.5f" % d_low)
        else:
            results.add(f"[{variant}] directly below differs from 45 degrees below",
                        "PASS" if d_low > 1e-4 else "XFAIL",
                        "rms diff %.6f" % d_low + ("" if d_low > 1e-4 else " (expected: built-in HRTF stops near -45 degrees)"))
    else:
        results.add(f"[{variant}] height is audible (above/below/level differ)",
                    "PASS" if height_ok else "XFAIL", detail + ("" if height_ok else " (expected: stereo panning)"))

    if variant in OWN_RENDERERS:
        check_placements(args, results, variant, audio, rate, names)

    check_golden(results, golden, f"positional/{variant}", md5(wav), args.update_golden)


RETAIL_PAKS = tuple(f"pak{i}.pk3" for i in range(9))


def retail_base(basepath, work):
    """A game data folder with only the retail pk3s of basepath's baseq3
    (pak0 to pak8), so that files added there for play, such as higher-quality
    sounds (tools/audio/bandwidth_extend.py) or a mod's pk3, don't change the
    renders the goldens hold. basepath itself when it has nothing else."""
    src = os.path.join(basepath, "baseq3")
    extra = sorted(f for f in os.listdir(src) if f.lower().endswith(".pk3") and f.lower() not in RETAIL_PAKS)
    if not extra:
        return basepath
    dst = os.path.join(work, "retail", "baseq3")
    os.makedirs(dst, exist_ok=True)
    for name in RETAIL_PAKS:
        pak, link = os.path.realpath(os.path.join(src, name)), os.path.join(dst, name)
        if not os.path.exists(pak) or os.path.lexists(link):
            continue
        try:
            os.symlink(pak, link)
        except OSError:     # Windows without the right to make symbolic links
            os.link(pak, link)
    print(f"note: {src} also has {', '.join(extra)}; the tests use pak0-pak8 only")
    return os.path.dirname(dst)


def game_file(basepath, name):
    """A file from the base game's pk3s, the later pak first, as the game reads it."""
    for pk3 in sorted(os.listdir(os.path.join(basepath, BASEGAME)), reverse=True):
        if pk3.endswith(".pk3"):
            with zipfile.ZipFile(os.path.join(basepath, BASEGAME, pk3)) as z:
                if name in z.namelist():
                    return z.read(name)
    raise FileNotFoundError(name)


def resample_fft(x, rate_in, rate_out):
    """Band-limited resampling of a 1-D signal through its spectrum, zero-padded so nothing wraps."""
    g = math.gcd(rate_in, rate_out)
    step = rate_in // g
    n_in = -(-2 * len(x) // step) * step
    n_out = n_in * rate_out // rate_in
    return np.fft.irfft(np.fft.rfft(x, n_in), n_out) * n_out / n_in


def placement_response(renderer, t, trate, d):
    """The impulse response pair (2 x taps) that the engine's own renderer plays
    for the unit vector d from the tables t, up to a common delay: for voice,
    the triangle's blended HRIRs with their blended delays; for hoa5, a plane
    wave encoded at order 5 (tools/audio/sh.py) and decoded by DEC5."""
    import hrtf_dsp
    if renderer == "voice":
        import hrtf_grid
        grid = hrtf_grid.Grid(t["TRIS"], t["TNBR"], t["TINV"].astype(np.float64), t["CELL"])
        tri, w, _ = grid.locate(d[None])
        v = t["TRIS"][tri[0]]
        h = np.einsum("v,vet->et", w[0], t["HRIR"][v].astype(np.float64))
        delay = w[0] @ t["DLAY"][v].astype(np.float64)
        return hrtf_dsp.delayed(np.fft.rfft(h, hrtf_dsp.NFFT)[None], delay[None] + PLACEMENT_MARGIN, trate, 512)[0]
    import sh
    return np.einsum("c,cet->et", sh.real_sh(5, d[None])[0], t["DEC5"].astype(np.float64))


def table_cues(args, renderer, names, rate):
    """The ITD (frames) and ILD (dB) that the tables (s_hrtfData) give the
    test sound at each placement in names, through placement_response()."""
    import hrtf_dsp
    import hrtf_tables
    trate, t = hrtf_tables.read(args.hrtf_data)
    src, src_rate = parse_wav(game_file(args.basepath, POSITIONAL_SOUND), POSITIONAL_SOUND)
    x = resample_fft(src[:, 0], src_rate, rate)
    cues = {}
    for name in names:
        d = np.array(PLACEMENT_DIRS[name], float)
        h = placement_response(renderer, t, trate, d / np.linalg.norm(d))
        n = len(x) + h.shape[1]
        ref = np.fft.irfft(np.fft.rfft(x, n) * np.fft.rfft(h, n, axis=-1), n, axis=-1)
        cues[name] = (hrtf_dsp.lowfreq_itd(h[None], trate)[0], 10 * np.log10((ref[1] ** 2).sum() / (ref[0] ** 2).sum()))
    return cues


def check_placements(args, results, variant, audio, rate, names):
    """The renderer's ITD and ILD at each s_spatialTest placement against the
    tables it read (s_hrtfData): the test sound through placement_response()."""
    import hrtf_dsp
    cues = table_cues(args, OWN_RENDERERS[variant][0], names, rate)
    seg = len(audio) // len(names)
    for i, name in enumerate(names):
        want_itd, want_ild = cues[name]
        out = audio[i * seg:(i + 1) * seg]
        got_itd = hrtf_dsp.lowfreq_itd(out.T[None, :, :PLACEMENT_WINDOW], rate)[0]
        got_ild = 10 * np.log10((out[:, 1] ** 2).sum() / (out[:, 0] ** 2).sum())
        itd_err = (got_itd - want_itd) / rate * 1e6
        results.add(f"[{variant}] {name}: ITD and ILD as in the tables",
                    "PASS" if abs(itd_err) <= PLACEMENT_ITD_US and abs(got_ild - want_ild) <= PLACEMENT_ILD_DB else "FAIL",
                    "ITD %+.0f us (tables %+.0f us), ILD %+.2f dB (tables %+.2f dB)"
                    % (got_itd / rate * 1e6, want_itd / rate * 1e6, got_ild, want_ild))


def map_lump(basepath, mapname, lump):
    """The bytes of one lump of a map inside the base game's pk3s, the last
    pk3 holding it as the engine reads it; None without the map."""
    for pk3 in sorted(os.listdir(os.path.join(basepath, BASEGAME)), reverse=True):
        if not pk3.endswith(".pk3"):
            continue
        with zipfile.ZipFile(os.path.join(basepath, BASEGAME, pk3)) as z:
            name = f"maps/{mapname}.bsp"
            if name not in z.namelist():
                continue
            d = z.read(name)
            ofs, ln = struct.unpack("<ii", d[8 + 8 * lump:16 + 8 * lump])
            return d[ofs:ofs + ln]
    return None


def map_entities(basepath, mapname):
    """The entities (key/value dicts) of a map inside the base game's pk3s."""
    ents = map_lump(basepath, mapname, 0)
    if ents is None:
        return []
    return [dict(re.findall(r'"([^"]+)" "([^"]*)"', block)) for block in re.findall(r"\{([^}]*)\}", ents.decode("latin1"))]


def map_model_bounds(basepath, mapname):
    """(mins, maxs) of each model of a map, the world's first: "*1" is [1]."""
    models = map_lump(basepath, mapname, 7) or b""
    return [(struct.unpack_from("<3f", models, i), struct.unpack_from("<3f", models, i + 12)) for i in range(0, len(models), 40)]


def spawn_points(basepath, mapname):
    """info_player_deathmatch origins from a map inside the base game's pk3s."""
    return [tuple(float(v) for v in kv["origin"].split()) for kv in map_entities(basepath, mapname)
            if kv.get("classname") == "info_player_deathmatch" and "origin" in kv]


def band_energy(x, rate, lo, hi):
    f = np.abs(np.fft.rfft(x)) ** 2
    fr = np.fft.rfftfreq(len(x), 1 / rate)
    return f[(fr >= lo) & (fr < hi)].sum()


def test_occlusion(args, work, results, golden, variant):
    print(f"occlusion test ({variant})")
    spawns = spawn_points(args.basepath, OCCLUSION_MAP)
    if len(spawns) < 3:
        results.add(f"[{variant}] occlusion setup", "FAIL", f"no spawn points found in {OCCLUSION_MAP}")
        return
    sx, sy, sz = spawns[0]
    listener = (sx, sy, sz + EYE_HEIGHT)
    far = spawns[2]
    cases = {
        # name: (source, expected occlusion range, expected overall level change in dB)
        "open": ((sx, sy, sz), (0.0, 0.0), None),
        "floor": ((sx, sy, sz - 256), (0.8, 1.0), (-24.0, -6.0)),      # one thin floor
        "across": ((far[0], far[1], far[2] + EYE_HEIGHT), (0.8, 1.0), (-30.0, -10.0)),     # several walls (capped by s_occlusionMaxLoss)
    }
    home = os.path.join(work, f"occlusion-{variant}")
    shutil.rmtree(home, ignore_errors=True)
    os.makedirs(home)
    cmds = []
    for name, (src, _, _) in cases.items():
        cmds += [f"+s_occlusionTest {POSITIONAL_SOUND} occl-{name}.wav "
                 + " ".join("%g" % v for v in listener + src)]
    out = run_engine(args, home, VARIANTS[variant] + ["+set", "s_occlusion", "1", "+map", OCCLUSION_MAP] + cmds + ["+quit"])
    found = {name: (float(occl), [float(lo), float(mid), float(hi)]) for occl, lo, mid, hi, name in
             re.findall(r"occlusiontest: occlusion=([0-9.]+) loss=([-0-9.]+)/([-0-9.]+)/([-0-9.]+) "
                        r"trace=[0-9.]+us .*?wrote occl-(\w+)\.wav", out)}
    if len(found) != len(cases):
        results.add(f"[{variant}] occlusion render", "FAIL", "missing output; engine log:\n" + out[-2000:])
        return

    def ok(name, cond, detail):
        results.add(f"[{variant}] {name}", "PASS" if cond else "FAIL", detail)

    digest = hashlib.md5()
    levels = {}
    for name, (_, (lo, hi), expect) in cases.items():
        occl, loss = found[name]
        ok(f"occlusion amount '{name}'", lo <= occl <= hi, "%.2f (expected %.1f-%.1f), band losses %s dB"
           % (occl, lo, hi, "/".join("%.1f" % v for v in loss)))
        wav = os.path.join(home, "baseq3", f"occl-{name}.wav")
        digest.update(open(wav, "rb").read())
        audio, rate = read_wav(wav)
        seg = len(audio) // 2
        dry, wet = audio[:seg].mean(axis=1), audio[seg:].mean(axis=1)
        if hi == 0.0:
            ok(f"'{name}' is untouched by occlusion", np.array_equal(dry, wet), "")
        else:
            level = 20 * np.log10(np.sqrt((wet ** 2).mean()) / np.sqrt((dry ** 2).mean()))
            low = 10 * np.log10(band_energy(wet, rate, 0, 300) / band_energy(dry, rate, 0, 300))
            high = 10 * np.log10(band_energy(wet, rate, 3000, 11000) / band_energy(dry, rate, 3000, 11000))
            levels[name] = (level, low)
            ok(f"'{name}' is quieter", expect[0] <= level <= expect[1],
               "%+.1f dB (expected %+.0f to %+.0f)" % (level, expect[0], expect[1]))
            ok(f"'{name}' is muffled (highs drop more than lows)", high < low - 10.0,
               "below 300 Hz %+.1f dB, 3-11 kHz %+.1f dB" % (low, high))
    if "floor" in levels and "across" in levels:
        ok("more wall blocks more, lows included", levels["across"][1] < levels["floor"][1] - 4.0,
           "below 300 Hz: one floor %+.1f dB, several walls %+.1f dB" % (levels["floor"][1], levels["across"][1]))
    check_golden(results, golden, f"occlusion/{variant}", digest.hexdigest(), args.update_golden)


def test_door(args, work, results, variant):
    print(f"door occlusion test ({variant})")
    home = os.path.join(work, f"door-{variant}")
    shutil.rmtree(home, ignore_errors=True)
    os.makedirs(home)
    out = run_engine(args, home, VARIANTS[variant] + [
        "+set", "s_occlusion", "1", "+set", "com_maxfps", "125",
        "+devmap", DOOR_MAP, "+wait 25", "+noclip", "+setviewpos %g %g %g 90" % DOOR_PLAYER, "+wait 500",
        f"+s_occlusionTest {POSITIONAL_SOUND} door.wav " + " ".join("%g" % v for v in DOOR_LISTENER + DOOR_SOURCE),
        "+quit"])
    result = occlusion_test_result(out, "door.wav")
    if not result:
        results.add(f"[{variant}] door render", "FAIL", "missing output; engine log:\n" + out[-2000:])
        return
    occl, loss, movers, world = result

    def ok(name, cond, detail):
        results.add(f"[{variant}] {name}", "PASS" if cond else "FAIL", detail)

    ok("door: brush entities found", movers >= 2, f"{movers} movers")
    ok("door: the world alone leaves the path clear", max(world) == 0.0, "world losses %s dB" % "/".join("%.1f" % v for v in world))
    ok("door: the closed door blocks the sound", occl >= 0.8 and loss[0] >= 3.0 and loss[2] >= loss[0] + 10.0,
       "occlusion %.2f, band losses %s dB" % (occl, "/".join("%.1f" % v for v in loss)))


def occlusion_test_result(out, wav):
    """s_occlusionTest's result for wav: (occlusion, band losses in dB, movers
    traced, the world's band losses alone), or None."""
    m = re.search(r"occlusiontest: occlusion=([0-9.]+) loss=([-0-9.]+)/([-0-9.]+)/([-0-9.]+) trace=[0-9.]+us "
                  r"movers=(\d+) worldloss=([-0-9.]+)/([-0-9.]+)/([-0-9.]+) wrote " + re.escape(wav), out)
    if not m:
        return None
    return float(m[1]), [float(v) for v in m.group(2, 3, 4)], int(m[5]), [float(v) for v in m.group(6, 7, 8)]


# s_occlusionTest's brush entities in the snapshot, and those that block sound (#297)
OCCLUSION_SNAPSHOT = r"occlusiontest: brush entities in the snapshot: (\d+), that block sound: (\d+)"


def test_trigger(args, work, results, variant):
    """s_occlusionTest across q3dm7's teleporter (#297): a trigger comes in the
    snapshot as a brush entity, and its brush is solid in the BSP, but it
    blocks no sound. The listener and the source stand either side of it
    along y, at its mid-height, where the world alone leaves the path clear."""
    print(f"trigger occlusion test ({variant})")
    teleporters = [int(kv["model"][1:]) for kv in map_entities(args.basepath, TRIGGER_MAP)
                   if kv.get("classname") == "trigger_teleport" and kv.get("model", "").startswith("*")]
    if not teleporters:
        results.add(f"[{variant}] trigger occlusion", "SKIP", f"needs {TRIGGER_MAP} (retail data)")
        return
    mins, maxs = map_model_bounds(args.basepath, TRIGGER_MAP)[teleporters[0]]
    mid = [(a + b) / 2 for a, b in zip(mins, maxs)]
    listener = (mid[0], mins[1] - TRIGGER_OUT, mid[2])
    source = (mid[0], maxs[1] + TRIGGER_OUT, mid[2])
    home = os.path.join(work, f"trigger-{variant}")
    shutil.rmtree(home, ignore_errors=True)
    os.makedirs(home)
    out = run_engine(args, home, VARIANTS[variant] + ["+set", "s_occlusion", "1", "+devmap", TRIGGER_MAP] + exec_script(home, "trigger", [
        "wait 25", "noclip", "setviewpos %g %g %g 90" % (listener[0], listener[1], listener[2] - EYE_HEIGHT), "wait 100",
        f"s_occlusionTest {POSITIONAL_SOUND} trigger.wav " + " ".join("%g" % v for v in listener + source), "quit"]))
    snap, result = re.search(OCCLUSION_SNAPSHOT, out), occlusion_test_result(out, "trigger.wav")
    if not snap or not result:
        results.add(f"[{variant}] trigger occlusion", "FAIL", "missing s_occlusionTest output; engine log:\n" + out[-2000:])
        return
    seen, blocking = int(snap[1]), int(snap[2])
    occl, loss, _, world = result

    def ok(name, cond, detail):
        results.add(f"[{variant}] {name}", "PASS" if cond else "FAIL", detail)

    ok("trigger: in the snapshot, and not taken for a mover", seen > blocking,
       f"{seen} brush entities in the snapshot, {blocking} that block sound")
    ok("trigger: the world alone leaves the path clear", max(world) == 0.0, "world losses %s dB" % "/".join("%.1f" % v for v in world))
    ok("trigger: the teleporter blocks no sound", occl == 0.0 and max(loss) == 0.0,
       "occlusion %.2f, band losses %s dB" % (occl, "/".join("%.1f" % v for v in loss)))


def reflection_metrics(path):
    audio, rate = read_wav(path)
    seg = len(audio) // 3
    dry, refl = audio[:seg], audio[2 * seg:]
    e_dry, e_refl = (dry ** 2).sum(), (refl ** 2).sum()
    level = 10 * np.log10(e_refl / e_dry) if e_refl > 0 and e_dry > 0 else -999.0
    # Schroeder backward integration, T20 extrapolated to 60 dB
    m = (refl ** 2).sum(axis=1)
    sch = np.cumsum(m[::-1])[::-1]
    sch_db = 10 * np.log10(sch / max(sch[0], 1e-30) + 1e-30)
    def cross(db):
        i = int(np.argmax(sch_db < db))
        return i / rate if i > 0 else float("nan")
    t60 = (cross(-25) - cross(-5)) * 3
    # ear correlation of the late tail above 1 kHz
    tail = refl[int(0.15 * rate):int(0.8 * rate)]
    spec = np.fft.rfft(tail, axis=0)
    spec[np.fft.rfftfreq(len(tail), 1 / rate) < 1000] = 0
    hf = np.fft.irfft(spec, n=len(tail), axis=0)
    corr = float(np.corrcoef(hf[:, 0], hf[:, 1])[0, 1]) if (hf ** 2).sum() > 0 else 1.0
    return level, t60, corr, tail, rate


def decay_times(path):
    """The reflections-only segment's early decay time (the energy decay
    curve's least-squares slope from 0 to -10 dB) and T30 (from -5 to -35 dB),
    each extrapolated to 60 dB; nan where the curve doesn't reach the range."""
    audio, rate = read_wav(path)
    seg = len(audio) // 3
    m = (audio[2 * seg:].astype(np.float64) ** 2).sum(axis=1)
    sch = np.cumsum(m[::-1])[::-1]
    if sch[0] <= 0:
        return float("nan"), float("nan")
    db = 10 * np.log10(sch / sch[0] + 1e-30)

    def fit(hi, lo):
        i0, i1 = int(np.argmax(db <= hi)), int(np.argmax(db < lo))
        if i1 <= i0 + 1:
            return float("nan")
        slope = np.polyfit(np.arange(i0, i1) / rate, db[i0:i1], 1)[0]
        return -60 / slope if slope < 0 else float("nan")
    return fit(0, -10), fit(-5, -35)


def same_decay(a, b):
    """(within REFL_REPEAT_*, detail) for two reflection renders' level, EDT and
    T30: the T30s' ratio either way round, so the order of the renders doesn't
    matter (a nan fails)."""
    la, lb = reflection_metrics(a)[0], reflection_metrics(b)[0]
    (ea, ta), (eb, tb) = decay_times(a), decay_times(b)
    ok = (abs(lb - la) <= REFL_REPEAT_DB and abs(eb - ea) <= REFL_REPEAT_EDT * ea
          and ta > 0 and tb > 0 and max(ta / tb, tb / ta) <= 1 + REFL_REPEAT_T30)
    return ok, "%+.1f dB, EDT %.2f s, T30 %.2f s; against %+.1f dB, EDT %.2f s, T30 %.2f s (within %.1f dB, %.0f%%, T30s' ratio %.2f)" % (
        lb, eb, tb, la, ea, ta, REFL_REPEAT_DB, REFL_REPEAT_EDT * 100, 1 + REFL_REPEAT_T30)


def band_coherence(x, rate, bands, seg=4096):
    """Interaural coherence of x (frames x 2) in each band (rows of low, high Hz):
    the real part of the cross power over the geometric mean of the ears'
    powers, from half-overlapping Hann-windowed segments."""
    win = np.hanning(seg)[:, None]
    spec = np.array([np.fft.rfft(x[i:i + seg] * win, axis=0) for i in range(0, len(x) - seg + 1, seg // 2)])
    cross = (spec[:, :, 0] * np.conj(spec[:, :, 1])).real.sum(0)
    pl, pr = [(np.abs(spec[:, :, c]) ** 2).sum(0) for c in (0, 1)]
    freqs = np.fft.rfftfreq(seg, 1 / rate)
    out = []
    for lo, hi in bands:
        k = (freqs >= lo) & (freqs < hi)
        out.append(cross[k].sum() / np.sqrt(pl[k].sum() * pr[k].sum()) if k.any() else np.nan)
    return np.array(out)


def test_reflections(args, work, results, variant, build):
    print(f"reflection test ({variant})")
    spawns = spawn_points(args.basepath, OCCLUSION_MAP)
    if len(spawns) <= max(REFL_SPAWNS):
        results.add(f"[{variant}] reflection setup", "FAIL", f"not enough spawn points in {OCCLUSION_MAP}")
        return
    home = os.path.join(work, f"reflection-{variant}")
    shutil.rmtree(home, ignore_errors=True)
    os.makedirs(home)
    cmds = []
    for run in (1, 2):
        for i in REFL_SPAWNS:
            x, y, z = spawns[i]
            pos = (x, y, z + EYE_HEIGHT, x + 128, y, z + EYE_HEIGHT)
            cmds.append(f"+s_reflectionTest {POSITIONAL_SOUND} refl-{i}-{run}.wav " + " ".join("%g" % v for v in pos))
    out = run_engine(args, home, VARIANTS[variant] + ["+map", OCCLUSION_MAP] + cmds + ["+quit"])
    if out.count("reflectiontest: wrote") != len(cmds):
        results.add(f"[{variant}] reflection render", "FAIL", "missing output; engine log:\n" + out[-2000:])
        return

    def ok(name, cond, detail):
        results.add(f"[{variant}] {name}", "PASS" if cond else "FAIL", detail)

    if variant == REFL3_SA_VARIANT:
        said = "order 3 for the first" in out
        magls = "reflections: MagLS decoder" in out
        ok("the early part at order 3, by Steam Audio's own decoder", said and not magls,
           "the reflections' order-3 line %s; the MagLS decoder %s" % ("printed" if said else "MISSING", "IN USE" if magls else "not in use"))
    cohr = None
    if args.hrtf_data:
        import hrtf_tables
        cohr = hrtf_tables.read(args.hrtf_data)[1]["COHR"].astype(np.float64)
        cohr = cohr[(cohr[:, 0] >= REFL_COHERENCE_RANGE[0]) & (cohr[:, 1] <= REFL_COHERENCE_RANGE[1])]
    for i in REFL_SPAWNS:
        m1 = reflection_metrics(os.path.join(home, "baseq3", f"refl-{i}-1.wav"))
        level, t60, corr, tail, rate = m1
        where = f"spawn {i}"
        ok(f"{where}: reverb level", REFL_LEVEL_DB[0] <= level <= REFL_LEVEL_DB[1],
           "%+.1f dB vs direct (expected %+.0f to %+.0f)" % (level, *REFL_LEVEL_DB))
        ok(f"{where}: decay time", REFL_T60[0] <= t60 <= REFL_T60[1],
           "T60 %.2f s (expected %.1f-%.1f)" % (t60, *REFL_T60))
        if cohr is not None:
            # the tail against the diffuse-field coherence of the tables' HRTF
            got = band_coherence(tail, rate, cohr[:, :2])
            dev = got - cohr[:, 2]
            worst = int(np.nanargmax(np.abs(dev)))
            detail = "largest difference %+.2f at %.0f Hz, RMS %.2f over %d ERB bands from %.0f Hz to %.0f kHz" % (
                dev[worst], np.sqrt(cohr[worst, 0] * cohr[worst, 1]), np.sqrt(np.nanmean(dev ** 2)), len(dev),
                REFL_COHERENCE_RANGE[0], REFL_COHERENCE_RANGE[1] / 1000)
            if variant in REFL_MAGLS_VARIANTS:
                ok(f"{where}: tail coherence follows the HRTF's diffuse field", np.sqrt(np.nanmean(dev ** 2)) <= REFL_COHERENCE_RMS,
                   detail + " (RMS at most %.2f)" % REFL_COHERENCE_RMS)
            else:
                results.add(f"[{variant}] {where}: tail coherence against the tables' diffuse field", "INFO", detail)
        if variant not in REFL_MAGLS_VARIANTS + (REFL3_SA_VARIANT,):    # REFL3_SA_VARIANT's is checked against order 1's
            detail = "ear correlation above 1 kHz %.2f (max %.2f)" % (corr, REFL_MAX_HF_CORR)
            xfail_build, xfail_tracer = REFL_DIFFUSE_XFAIL
            if corr > REFL_MAX_HF_CORR and build == xfail_build and xfail_tracer in out:
                results.add(f"[{variant}] {where}: tail is diffuse", "XFAIL",
                            detail + f" (expected on {xfail_build} with the {xfail_tracer}: Steam Audio's arm64 decode, #135)")
            else:
                ok(f"{where}: tail is diffuse", corr <= REFL_MAX_HF_CORR, detail)
        same, detail = same_decay(*(os.path.join(home, "baseq3", f"refl-{i}-{run}.wav") for run in (1, 2)))
        ok(f"{where}: repeatable", same, "second run " + detail)


ROOM_MAX_RAYS = 2048                  # the rays a room traces at most, whatever s_reflectionRays (SP_FIELD_MAX_RAYS, #348)
ROOM_RAYS = (ROOM_MAX_RAYS // 2, ROOM_MAX_RAYS, ROOM_MAX_RAYS * 2)


def test_room_rays(args, work, results):
    """s_reflectionTest at the reflection test's places with REFL_FIELD_VARIANT
    at each of ROOM_RAYS (#348). It pins s_reflectionEarly none, so there is no
    early fill and s_reflectionRays reaches only the rooms. Above the cap the
    rooms and the renders must be the cap's, bit for bit; below it the renders
    must differ, so the cap holds rays down and doesn't raise them."""
    name = f"[{REFL_FIELD_VARIANT}] rooms trace {ROOM_MAX_RAYS} rays at most"
    spawns = spawn_points(args.basepath, OCCLUSION_MAP)
    if len(spawns) <= max(REFL_SPAWNS):
        results.add(name, "FAIL", f"not enough spawn points in {OCCLUSION_MAP}")
        return
    print(f"reflection test: the rooms' rays ({REFL_FIELD_VARIANT})")
    got = {}
    for rays in ROOM_RAYS:
        home = os.path.join(work, f"room-rays-{rays}")
        shutil.rmtree(home, ignore_errors=True)
        os.makedirs(home)
        cmds = []
        for i in REFL_SPAWNS:
            x, y, z = spawns[i]
            pos = (x, y, z + EYE_HEIGHT, x + 128, y, z + EYE_HEIGHT)
            cmds.append(f"+s_reflectionTest {POSITIONAL_SOUND} rays-{i}.wav " + " ".join("%g" % v for v in pos))
        # s_reflectionRays is latched, so each count is an engine run of its own
        out = run_engine(args, home, VARIANTS[REFL_FIELD_VARIANT] + ["+set", "s_reflectionRays", str(rays),
                                                                     "+map", OCCLUSION_MAP] + cmds + ["+quit"])
        rooms = re.findall(r"reflectiontest: room at the source: (decay .*)", out)
        wavs = [os.path.join(home, "baseq3", f"rays-{i}.wav") for i in REFL_SPAWNS]
        if len(rooms) != len(REFL_SPAWNS) or not all(os.path.exists(w) for w in wavs):
            results.add(name, "FAIL", f"missing output at s_reflectionRays {rays}; engine log:\n" + out[-2000:])
            return
        got[rays] = (rooms, [md5(w) for w in wavs])
    (below, below_wavs), (cap, cap_wavs), (above, above_wavs) = (got[r] for r in ROOM_RAYS)
    places = "; ".join(f"spawn {i}: {room}" for i, room in zip(REFL_SPAWNS, cap))
    results.add(f"{name}: {ROOM_RAYS[2]} rays make the rooms of {ROOM_RAYS[1]}",
                "PASS" if above == cap and above_wavs == cap_wavs else "FAIL",
                "the same rooms: %s, the same renders: %s; at %d rays %s"
                % ("yes" if above == cap else "NO", "yes" if above_wavs == cap_wavs else "NO", ROOM_RAYS[1], places))
    differ = [b != c for b, c in zip(below_wavs, cap_wavs)]
    results.add(f"{name}: {ROOM_RAYS[0]} rays make other rooms", "PASS" if all(differ) else "FAIL",
                "renders differ from %d rays' at %d of %d places; at %d rays %s"
                % (ROOM_RAYS[1], sum(differ), len(differ), ROOM_RAYS[0],
                   "; ".join(f"spawn {i}: {room}" for i, room in zip(REFL_SPAWNS, below))))


def test_reflection_borrow(args, work, results):
    """s_reflectionBorrowTest (#105) at the first reflection test place: a
    new response from the simulation reaches only the first effect that
    runs with it, so a slot must get every one of its own while the slot
    beside it starts new sounds, whose positions aren't simulated yet."""
    print("reflection borrow test")
    x, y, z = spawn_points(args.basepath, OCCLUSION_MAP)[REFL_SPAWNS[0]]
    home = os.path.join(work, "reflection-borrow")
    shutil.rmtree(home, ignore_errors=True)
    os.makedirs(home)
    place = " ".join("%g" % v for v in (x, y, z + EYE_HEIGHT, x + 128, y, z + EYE_HEIGHT))
    # it runs the effects directly, in the mixer's blocks: no reflection lane (#14)
    out = run_engine(args, home, VARIANTS[REFL_VARIANT] + ["+set", "s_reflectionBlock", "0", "+map", OCCLUSION_MAP,
                     f"+s_reflectionBorrowTest {place} {REFL_BORROW_ROUNDS}", "+quit"])
    m = re.search(r"borrowtest: slot A received (\d+) of (\d+) responses", out)
    if not m:
        results.add(f"[{REFL_VARIANT}] borrowing", "FAIL", "missing s_reflectionBorrowTest output; engine log:\n" + out[-2000:])
        return
    got, rounds = int(m.group(1)), int(m.group(2))
    results.add(f"[{REFL_VARIANT}] borrowing: a slot gets every response of its own while new sounds start beside it",
                "PASS" if got == rounds else "FAIL", f"{got} of {rounds}")
    kept = re.search(r"B, a short sound at a new place, kept through (\d+) silent blocks until its simulation: (yes|no)", out)
    results.add(f"[{REFL_VARIANT}] borrowing: a slot waiting for its first simulation is kept through silence",
                "PASS" if kept and kept.group(2) == "yes" else "FAIL",
                f"{kept.group(1)} silent blocks: {kept.group(2)}" if kept else "missing output")


# the early fill at order 3 (#344), at test_imagesource_fill_direction's places;
# the limits from linux-x86_64 (FILL3_LIMITS' key), the other builds' to come
# the median over the places of each band's energy over the fill's part against
# s_reflectionFillDirection 0's, within (linux: -0.33 / -0.74 / -0.66 dB)
FILL3_LEVEL_DB = 1.5
# per build: at each lateral place the ILD toward the field's side over 0's,
# at least, and with the listener turned round, toward the other side at least
# (dB; linux: +1.01 to +2.97, and -0.71 to -2.94)
FILL3_LIMITS = {
    "linux-x86_64": (0.5, 0.25),
}


def test_imagesource_fill_order3(args, work, results):
    """The early fill at order 3 (#344): s_reflectionFillDirection 2 traces
    the fill's field at order 3 and draws each tap's direction from it, on
    hoa5's bus. At test_imagesource_fill_direction's places, against 0 (the
    isotropic fill) and 1 (#291), with the listener facing +x and turned
    round (s_reflectionTest's yaw 180): the fill must play on the bus, keep
    0's level per band (the median over the places), and at places whose
    field comes from one side lean toward it, then the other way when the
    listener turns round. With s_reflectionOrder 3, s_reflectionTest's
    tracer runs at order 3 too, which must give the same fields on any
    number of threads."""
    if REFL_ENGINE_VARIANT not in VARIANTS:
        results.add("early fill order 3", "SKIP", "needs --hrtf-data")
        return
    spawns = spawn_points(args.basepath, OCCLUSION_MAP)
    if len(spawns) <= max(REFL_SPAWNS):
        results.add("early fill order 3", "SKIP", f"needs {OCCLUSION_MAP} (retail data); run tests/audio/run_audio_tests.py locally")
        return
    build = host_build()[0]
    ild_min, turn_min = FILL3_LIMITS.get(build, (0.0, 0.0))
    print("early fill order 3")
    places = [(i, dy) for i in REFL_SPAWNS for dy in IS_FILLDIR_OFFSETS]
    base = VARIANTS[REFL_ENGINE_VARIANT] + ["+set", "s_reflectionEarly", "imagesource", "+set", "s_reflectionFill", "1",
                                            "+set", "s_reflectionOrder", "3"]
    renders, lateral, rate, logs = {}, {}, 48000, {}
    for mode in (0, 1, 2):
        home = os.path.join(work, f"fill3-{mode}")
        shutil.rmtree(home, ignore_errors=True)
        os.makedirs(home)
        write_click(home)
        cmds = []
        for i, dy in places:
            x, y, z = spawns[i]
            pos = (x, y + dy, z + EYE_HEIGHT, x + IS_AB_AHEAD[0], y + dy, z + EYE_HEIGHT)
            for yaw in ((0, 180) if mode != 1 else (0,)):
                cmds.append(f"s_reflectionTest {IS_CLICK} fill3-{i}-{dy}-{yaw}.wav " + " ".join("%g" % v for v in pos) + f" {yaw}")
        out = run_engine(args, home, base + ["+set", "s_reflectionFillDirection", str(mode), "+map", OCCLUSION_MAP]
                         + exec_script(home, "fill3", cmds) + ["+quit"])
        logs[mode] = out
        # each render's lines come before its "wrote <file>"
        lines = []
        for line in out.splitlines():
            d = re.match(r"reflectiontest: early fill direction band 1: ([-\d.]+) ([-\d.]+) ([-\d.]+)", line)
            w = re.match(r"reflectiontest: wrote fill3-(\d+)-(-?\d+)-0\.wav", line)
            if d:
                lines = [float(d[2])]
            elif w:
                if mode == 2 and lines:
                    lateral[(int(w[1]), int(w[2]))] = lines[0]
                lines = []
        for i, dy in places:
            for yaw in (0, 180):
                path = os.path.join(home, "baseq3", f"fill3-{i}-{dy}-{yaw}.wav")
                if not os.path.exists(path):
                    continue
                audio, rate = read_wav(path)
                seg = len(audio) // 3
                refl = audio[seg:2 * seg].astype(np.float64) - audio[:seg].astype(np.float64)
                a, b = int(IS_FILLDIR_WINDOW[0] * rate), int(IS_FILLDIR_WINDOW[1] * rate)
                renders[(mode, i, dy, yaw)] = refl[a:b]

    out = logs[2]
    on_bus = len(re.findall(r"reflectiontest: early fill at order 3 on hoa5's bus", out))
    terms = len(re.findall(r"reflectiontest: early fill order 3 band 0:", out))
    results.add("early fill order 3: on hoa5's bus, its field at order 3", "PASS" if on_bus and on_bus == terms else "FAIL",
                "%d renders with a field on the bus, %d fields at order 3" % (on_bus, terms))
    heads = [m.groupdict() for m in FIELD_RE.finditer(out)]
    orders = re.findall(r"^reflectiontest: tracer: \d+ rays, \d+ bounces, [\d.]+ s, order (\d+)", out, re.M)
    results.add("early fill order 3: the tracer's order-3 fields the same on any number of threads",
                "PASS" if heads and all(h["same"] == "yes" for h in heads) and set(orders) == {"3"} else "FAIL",
                "%d places at order %s" % (len(heads), "/".join(sorted(set(orders)))))

    def energy(r):
        return [float(band_energy(r[:, 0], rate, lo, hi) + band_energy(r[:, 1], rate, lo, hi))
                for lo, hi in ((0.0, 800.0), (800.0, 8000.0), (8000.0, rate / 2.0))]
    level, rows, side = [], [], []
    for i, dy in places:
        keys = [(m, i, dy, 0) for m in (0, 1, 2)] + [(m, i, dy, 180) for m in (0, 2)]
        if any(k not in renders for k in keys) or min((renders[k] ** 2).sum(axis=0).min() for k in keys) <= 0:
            continue
        e0, e2 = energy(renders[(0, i, dy, 0)]), energy(renders[(2, i, dy, 0)])
        level.append([10 * np.log10(b / a) for a, b in zip(e0, e2)])
        ild = {k: 10 * np.log10((renders[k][:, 0] ** 2).sum() / (renders[k][:, 1] ** 2).sum()) for k in keys}
        y = lateral.get((i, dy), 0.0)
        lean = lambda m, yaw: (ild[(m, i, dy, yaw)] - ild[(0, i, dy, yaw)]) * (1 if y > 0 else -1)
        rows.append("spawn %d %+d: field y %+.2f, ILD toward it over 0's: 1 %+.2f, 2 %+.2f, 2 turned round %+.2f dB; IACC 0/1/2 %.2f/%.2f/%.2f" % (
            i, dy, y, lean(1, 0), lean(2, 0), lean(2, 180), *(iacc(renders[(m, i, dy, 0)][:, 0], renders[(m, i, dy, 0)][:, 1], rate) for m in (0, 1, 2))))
        if abs(y) >= IS_FILLDIR_MIN_LATERAL:
            side.append((i, dy, y, lean(2, 0), lean(2, 180)))
    print("  " + "\n  ".join(rows))
    if not level:
        results.add("early fill order 3", "FAIL", "no renders; engine log:\n" + out[-2000:])
        return
    if len(level) < len(places):
        results.add("early fill order 3: every place rendered", "FAIL", "%d of %d places with all five renders" % (len(level), len(places)))
    med = np.median(np.array(level), axis=0)
    results.add("early fill order 3: its level per band, as the isotropic fill's",
                "PASS" if all(abs(v) <= FILL3_LEVEL_DB for v in med) else "FAIL",
                "the median over %d places %s dB against s_reflectionFillDirection 0 (within %.1f); each place's mid band %s" % (
                    len(level), " / ".join("%+.2f" % v for v in med), FILL3_LEVEL_DB, ", ".join("%+.1f" % l[1] for l in level)))
    if not side:
        results.add("early fill order 3: places with a lateral field", "FAIL", f"none at least {IS_FILLDIR_MIN_LATERAL} to a side")
        return
    detail = "; ".join("spawn %d %+d (y %+.2f): %+.2f dB toward it, turned round %+.2f" % s for s in side)
    results.add("early fill order 3: the ILD moves toward the field's side",
                "PASS" if min(s[3] for s in side) >= ild_min else "FAIL",
                "%d places with |y| >= %.2f, the least %+.2f dB (at least %+.1f, %s): %s" % (
                    len(side), IS_FILLDIR_MIN_LATERAL, min(s[3] for s in side), ild_min, build, detail))
    results.add("early fill order 3: turned round, the ILD moves the other way",
                "PASS" if max(s[4] for s in side) <= -turn_min else "FAIL",
                "the most %+.2f dB toward the field's side with the listener facing -x (at most %+.2f, %s)" % (
                    max(s[4] for s in side), -turn_min, build))
    rows_info = "; ".join(rows)
    results.add("early fill order 3: per place", "INFO", rows_info)


def test_steam_decoder_order3(work, results, build):
    """Steam Audio's own decoder at s_reflectionOrder 3 (#124), against itself
    at order 1, from test_reflections' renders of both variants: the same
    spawns, on the same machine, each the mean of its two runs. The first
    REFL3_EARLY s, which order 3 decodes at order 3, keeps its level; and the
    tail is no less diffuse. The tail's window (reflection_metrics) starts
    0.15 s in, past REFL3_EARLY, but the footstep's own length carries some of
    the order-3 early part into it, so a fault in that decode shows there too.
    Relative, so a platform's own difference in Steam Audio's tail (#135,
    macOS arm64) cancels; the diffuseness limits are still per build
    (REFL3_SA_CORR, #281), as the rise's spread differs."""
    corr_max, corr_mean_max = REFL3_SA_CORR.get(
        build, tuple(max(lim) for lim in zip(*REFL3_SA_CORR.values())))
    def measure(variant, i):
        early, corr = [], []
        for run in (1, 2):
            path = os.path.join(work, f"reflection-{variant}", "baseq3", f"refl-{i}-{run}.wav")
            env, rate = refl_envelope(path)
            early.append(10 * np.log10(env[:int(REFL3_EARLY * rate)].sum() + 1e-30))
            corr.append(reflection_metrics(path)[2])
        return float(np.mean(early)), float(np.mean(corr))

    def ok(name, cond, detail):
        results.add(f"[{REFL3_SA_VARIANT}] {name}", "PASS" if cond else "FAIL", detail)

    # test_reflections returns early on a setup or render failure, which it reports
    missing = [os.path.join(f"reflection-{v}", "baseq3", f"refl-{i}-{run}.wav") for v in (REFL_VARIANT, REFL3_SA_VARIANT)
               for i in REFL_SPAWNS for run in (1, 2)
               if not os.path.exists(os.path.join(work, f"reflection-{v}", "baseq3", f"refl-{i}-{run}.wav"))]
    if missing:
        results.add(f"[{REFL3_SA_VARIANT}] against order 1", "SKIP", "renders missing (see the reflection test's rows): " + ", ".join(missing))
        return

    rises = []
    for i in REFL_SPAWNS:
        (e1, c1), (e3, c3) = measure(REFL_VARIANT, i), measure(REFL3_SA_VARIANT, i)
        ok(f"spawn {i}: the early part keeps order 1's level", abs(e3 - e1) <= REFL3_SA_EARLY_DB,
           "first %g s of the reflections %+.2f dB against order 1 (within %.1f)" % (REFL3_EARLY, e3 - e1, REFL3_SA_EARLY_DB))
        # one-sided: less correlated is more diffuse, which is no fault
        ok(f"spawn {i}: the tail is as diffuse as at order 1", c3 - c1 <= corr_max,
           "ear correlation above 1 kHz %.3f, order 1 %.3f (at most %.2f above it)" % (c3, c1, corr_max))
        rises.append(c3 - c1)
    rise = float(np.mean(rises))
    ok("the tail is as diffuse as at order 1, over the spawns", rise <= corr_mean_max,
       "ear correlation above 1 kHz %+.3f against order 1's, the mean of %d spawns (at most %.2f, %s)" % (rise, len(rises), corr_mean_max, build))


def early_ild(path):
    """The reflections-only segment's ILD over its first REFL3_EARLY s, in dB,
    positive when the right ear is louder; None when an ear is silent."""
    audio, rate = read_wav(path)
    seg = len(audio) // 3
    e = (audio[2 * seg:2 * seg + int(REFL3_EARLY * rate)].astype(np.float64) ** 2).sum(axis=0)
    return float(10 * np.log10(e[1] / e[0])) if e.min() > 0 else None


def test_steam_decoder_sides(args, work, results):
    """Steam Audio's own decoder at s_reflectionOrder 3 (#124), left and right:
    s_reflectionTest with a source beside the listener at REFL3_SA_SIDES'
    places, at order 1 ("spatial-refl") and order 3 ("spatial-refl3"). The
    first REFL3_EARLY s of the reflections, which order 3 decodes at order 3,
    must lean toward the source's side at least as far as order 1's, less
    REFL3_SA_LEAN_DB; and at order 3 the source on the right must be heard
    further right than the one on the left. The level and diffuseness checks
    (test_steam_decoder_order3) sum the ears or are symmetric in them, so they
    can't see the ears swapped."""
    print("reflection test, a source on either side (Steam Audio's decoder at order 3)")
    spawns = spawn_points(args.basepath, OCCLUSION_MAP)
    ild = {}
    for variant in (REFL_VARIANT, REFL3_SA_VARIANT):
        home = os.path.join(work, f"reflection-sides-{variant}")
        shutil.rmtree(home, ignore_errors=True)
        os.makedirs(home)
        cmds = []
        for i, side in REFL3_SA_SIDES:
            x, y, z = spawns[i]
            pos = (x, y, z + EYE_HEIGHT, x, y - side * REFL3_SA_SIDE_UNITS, z + EYE_HEIGHT)
            cmds.append(f"+s_reflectionTest {POSITIONAL_SOUND} side-{i}.wav " + " ".join("%g" % v for v in pos))
        out = run_engine(args, home, VARIANTS[variant] + ["+map", OCCLUSION_MAP] + cmds + ["+quit"])
        if out.count("reflectiontest: wrote") != len(cmds):
            results.add(f"[{REFL3_SA_VARIANT}] either side: {variant}'s render", "FAIL", "missing output; engine log:\n" + out[-2000:])
            return
        for i, _ in REFL3_SA_SIDES:
            ild[variant, i] = early_ild(os.path.join(home, "baseq3", f"side-{i}.wav"))

    def ok(name, cond, detail):
        results.add(f"[{REFL3_SA_VARIANT}] {name}", "PASS" if cond else "FAIL", detail)

    def db(v, none="silent"):
        return none if v is None else "%+.2f dB" % v

    for i, side in REFL3_SA_SIDES:
        where = "right" if side > 0 else "left"
        i1, i3 = ild[REFL_VARIANT, i], ild[REFL3_SA_VARIANT, i]
        ok(f"spawn {i}, a source on the {where}: the early part leans to the {where} as far as at order 1",
           i1 is not None and i3 is not None and side * i3 >= side * i1 - REFL3_SA_LEAN_DB,
           "ILD of the first %g s of the reflections %s, order 1 %s (positive: the right ear louder; at most %.1f dB less to the %s)"
           % (REFL3_EARLY, db(i3), db(i1), REFL3_SA_LEAN_DB, where))
    right = next(i for i, side in REFL3_SA_SIDES if side > 0)
    left = next(i for i, side in REFL3_SA_SIDES if side < 0)

    def apart(variant):
        r, l = ild[variant, right], ild[variant, left]
        return None if r is None or l is None else r - l
    a3 = apart(REFL3_SA_VARIANT)
    ok("a source on the right is heard further right than one on the left", a3 is not None and a3 >= REFL3_SA_APART_DB,
       "early ILD %s on the right (spawn %d), %s on the left (spawn %d): %s apart, order 1 %s (at least %.1f dB)"
       % (db(ild[REFL3_SA_VARIANT, right]), right, db(ild[REFL3_SA_VARIANT, left]), left,
          db(a3, "n/a"), db(apart(REFL_VARIANT), "n/a"), REFL3_SA_APART_DB))


def refl_envelope(path, seconds=0.4):
    """The reflections-only segment's energy envelope (1 ms smoothed) over its first seconds."""
    audio, rate = read_wav(path)
    seg = len(audio) // 3
    m = (audio[2 * seg:2 * seg + int(seconds * rate)].astype(np.float64) ** 2).sum(axis=1)
    k = max(int(rate / 1000), 1)
    return np.convolve(m, np.ones(k) / k, "same"), rate


def test_reflection_lane(args, work, results):
    """The reflection lane (#14): s_reflectionTest with no lane and with each
    lane block, at the reflection test's places. The reflections must come
    the lane's delay later (the lag of the energy envelope's log against no
    lane's), at the same level and decay; the onsets are reported."""
    variant = REFL_VARIANT
    spawns = spawn_points(args.basepath, OCCLUSION_MAP)
    renders = {}
    for block in (0,) + LANE_BLOCKS:
        print(f"reflection lane test (s_reflectionBlock {block})")
        home = os.path.join(work, f"reflection-lane-{block}")
        shutil.rmtree(home, ignore_errors=True)
        os.makedirs(home)
        cmds = []
        for i in REFL_SPAWNS:
            x, y, z = spawns[i]
            pos = (x, y, z + EYE_HEIGHT, x + 128, y, z + EYE_HEIGHT)
            cmds.append(f"+s_reflectionTest {POSITIONAL_SOUND} lane-{i}.wav " + " ".join("%g" % v for v in pos))
        out = run_engine(args, home, VARIANTS[variant] + ["+set", "s_reflectionBlock", str(block), "+map", OCCLUSION_MAP]
                         + cmds + ["+quit"])
        wrote = re.findall(r"^reflectiontest: wrote \S+ \((.*)\)$", out, re.M)
        lane = [re.search(r"in a lane of (\d+)-frame blocks (\d+) frames late", w) for w in wrote]
        if len(wrote) != len(cmds) or any(bool(m) != (block > 0) for m in lane) or (block and any(int(m.group(1)) != block for m in lane)):
            results.add(f"[lane] s_reflectionBlock {block}: render", "FAIL", "missing output or lane; engine log:\n" + out[-2000:])
            return
        renders[block] = (home, int(lane[0].group(2)) if block else 0)
    for i in REFL_SPAWNS:
        where = f"[lane] spawn {i}"
        path = lambda block: os.path.join(renders[block][0], "baseq3", f"lane-{i}.wav")
        env0, rate = refl_envelope(path(0))
        onsets = ["no lane %.1f ms" % onset_ms(env0, rate)]
        for block in LANE_BLOCKS:
            delay_ms = renders[block][1] / rate * 1000
            env, _ = refl_envelope(path(block))
            # the lag of the log envelope against no lane's
            a, b = np.log10(env + 1e-12), np.log10(env0 + 1e-12)
            a, b = a - a.mean(), b - b.mean()
            k = int(LANE_LAG_RANGE * rate)
            lags = np.arange(-k, k + 1)
            n = len(a)
            cc = np.array([np.dot(a[max(0, l):n + min(0, l)], b[max(0, -l):n - max(0, l)]) for l in lags])
            lag_ms = lags[int(np.argmax(cc))] / rate * 1000
            onsets.append("lane %d: %.1f ms" % (block, onset_ms(env, rate)))
            results.add(f"{where}: s_reflectionBlock {block}, the reflections come the lane's delay later",
                        "PASS" if abs(lag_ms - delay_ms) <= LANE_LAG_MS else "FAIL",
                        "envelope %+.1f ms against no lane's, the lane's delay %.1f ms (within %.1f)" % (lag_ms, delay_ms, LANE_LAG_MS))
            same, detail = same_decay(path(0), path(block))
            results.add(f"{where}: s_reflectionBlock {block}, the same level and decay", "PASS" if same else "FAIL",
                        detail.replace("; against", "; no lane"))
        results.add(f"{where}: the reflections' onset (within %.0f dB of their peak)" % IS_AB_ONSET_DB, "INFO", ", ".join(onsets))


LOCAL_SOUND_CASES = 5      # s_localSoundTest's starts: local, announcer, CHAN_LOCAL_SOUND, own CHAN_BODY, own CHAN_AUTO


def local_sound_rows(out):
    """s_localSoundTest's rows: (case, local, head-locked, slots fed, level, slots)."""
    return re.findall(r"localsoundtest: (.+?): local (\d), head-locked (\d), reflection slots fed (\d+) \(level (\S+), slots (\S+)\)", out)


def test_local_sounds(args, work, results):
    """s_localSoundTest (#155): local sounds (the UI's, the announcer's,
    CHAN_LOCAL_SOUND's) feed no reflection slot, nor does any sound with no
    level loaded, while the listener's own sounds in the world still do, on
    CHAN_BODY and on CHAN_AUTO (where a global speaker's could play local,
    #159; the footstep isn't one).
    With the engine's late tail where the tables allow (no Steam Audio),
    else Steam Audio's reflections."""
    print("local sound test")
    variant = REFL_ENGINE_VARIANT if REFL_ENGINE_VARIANT in VARIANTS else REFL_VARIANT
    home = os.path.join(work, "local-sounds")
    shutil.rmtree(home, ignore_errors=True)
    os.makedirs(home)
    out = run_engine(args, home, VARIANTS[variant] + [f"+s_localSoundTest {POSITIONAL_SOUND}",
                     "+devmap", OCCLUSION_MAP, "+wait 250", f"+s_localSoundTest {POSITIONAL_SOUND}", "+quit"])
    rows = local_sound_rows(out)
    if len(rows) != 2 * LOCAL_SOUND_CASES:
        results.add(f"[{variant}] local sounds", "FAIL", "missing s_localSoundTest output; engine log:\n" + out[-2000:])
        return
    for when, part in (("no level", rows[:LOCAL_SOUND_CASES]), ("in " + OCCLUSION_MAP, rows[LOCAL_SOUND_CASES:])):
        for name, local, locked, fed, level, slots in part:
            own = name.startswith("own ") and when != "no level"
            want_local, want_fed = ("0", int(fed) >= 1) if own else ("1", fed == "0")
            ok = local == want_local and locked == "1" and want_fed
            results.add(f"[{variant}] local sounds, {when}: {name} "
                        + ("keeps its reflections" if own else "feeds no reflection slot"),
                        "PASS" if ok else "FAIL", f"local {local}, head-locked {locked}, {fed} slots fed, slots {slots}")


FIELD_MAPS = ("q3dm1", "q3dm6", "q3dm7", "q3dm17", "q3tourney2")  # the tracer against Steam Audio (#17)
FIELD_SPAWNS = (0, 2, 4)             # the listener at these spawn points, eye high
FIELD_AHEAD = 160                    # units: the source this far ahead of it, the way the spawn point faces
FIELD_LEVEL_DB = 2.0                 # each band's energy, tracer against Steam Audio, at most this apart (over 1 s, and over the first 50 ms): 0.8 at most seen
FIELD_EARLY_BINS = 5                 # 10 ms bins: the first 50 ms
FIELD_FIT_LEFT = 1.0                 # %: Steam Audio's response left over by the fit of its field, at most (0.01 seen)
FIELD_ROUND_TRIP_DB = 0.2            # dB RMS: the fit's round trip on a known field, at most (0.01 seen)
# EDT, tracer over Steam Audio: the geometric mean over every place and band
# within this factor. Steam Audio's rays are randomised and 2,048 of them in
# 10 ms bins leave one place's EDT scattered by up to a factor of 3.5, so each
# place's is reported
FIELD_EDT_RATIO = 1.3                # 1.00-1.02 seen; a mean over Steam Audio's random rays
FIELD_RE = re.compile(
    r"^reflectiontest: tracer: (?P<rays>\d+) rays, (?P<bounces>\d+) bounces, ([\d.]+) s, order (\d+), (?P<tris>\d+) triangles: "
    r"(?P<ms1>[\d.]+) ms for 1 source, (?P<ms4>[\d.]+) ms for (?P<n4>\d+), (?P<ms32>[\d.]+) ms for (?P<n32>\d+), "
    r"on (?P<threads>\d+) threads from (?P<from>a worker|the main thread) "
    r"\(on (?P<threads2>\d+): (?P<ms1_2>[\d.]+) / (?P<ms4_2>[\d.]+) / (?P<ms32_2>[\d.]+) ms; "
    r"on (?P<threads1>\d+): (?P<ms1_1>[\d.]+) / (?P<ms4_1>[\d.]+) / (?P<ms32_1>[\d.]+) ms; the same fields on each: (?P<same>yes|no), hash (?P<hash>[0-9a-f]{8}) for 1 source\) "
    r"\((?P<casts>\d+) rays and shadow rays for 1, (?P<hits>\d+) hits\); scene (?P<scene>\d+) kB built in ([\d.]+) ms, "
    r"field (?P<field>[\d.]+) kB a source$", re.M)
FIELD_DECAY_RE = r"^reflectiontest: {who} decay \(s\): EDT (\S+) (\S+) (\S+), T20 (\S+) (\S+) (\S+), T30 (\S+) (\S+) (\S+)$"
FIELD_ENERGY_RE = r"^reflectiontest: {who} energy band (\d) \(dB per 10 ms, total (\S+) dB\):(.*)$"
FIELD_FIT_RE = re.compile(r"^reflectiontest: steamaudio: fitted to its reconstructor's bands, ([\d.]+)% of the response's energy left; "
                          r"round trip ([\d.]+) dB RMS, ([\d.]+) dB at most$", re.M)
FIELD_SA_TIME_RE = re.compile(
    r"^reflectiontest: steamaudio: simulation alone: (?P<ms1>[\d.]+) / (?P<ms4>[\d.]+) / (?P<ms32>[\d.]+) ms for 1 / 4 / 32 sources "
    r"on (?P<threads>\d+) threads, (?P<ms1_n>[\d.]+) / (?P<ms4_n>[\d.]+) / (?P<ms32_n>[\d.]+) ms on (?P<threads_n>\d+)$", re.M)
FIELD_SA_RE = re.compile(r"^reflectiontest: steamaudio: (\d+) rays, (\d+) bounces, ([\d.]+) s, order (\d+): "
                         r"([\d.]+) ms for (\d+) sources on (\d+) threads", re.M)


def field_places(basepath, mapname):
    """(spawn number, listener, source) for FIELD_SPAWNS: the source
    FIELD_AHEAD units the way the spawn point faces, both eye high."""
    spawns = [kv for kv in map_entities(basepath, mapname)
              if kv.get("classname") == "info_player_deathmatch" and "origin" in kv]
    places = []
    for i in FIELD_SPAWNS:
        x, y, z = (float(v) for v in spawns[i]["origin"].split())
        a = math.radians(float(spawns[i].get("angle", "0")))
        places.append((i, (x, y, z + EYE_HEIGHT), (x + FIELD_AHEAD * math.cos(a), y + FIELD_AHEAD * math.sin(a), z + EYE_HEIGHT)))
    return places


def field_blocks(out, who):
    """Each s_reflectionTest's fields for who (tracer or steamaudio), in order:
    dicts of edt, t20, t30 and total (dB) per band, and bins (dB per band)."""
    decays = re.findall(FIELD_DECAY_RE.format(who=who), out, re.M)
    energies = re.findall(FIELD_ENERGY_RE.format(who=who), out, re.M)
    blocks = []
    for n, d in enumerate(decays):
        e = energies[3 * n:3 * n + 3]
        if len(e) != 3:
            break
        v = [float(x) for x in d]
        blocks.append({"edt": v[0:3], "t20": v[3:6], "t30": v[6:9],
                       "total": [float(b[1]) for b in e], "bins": [[float(x) for x in b[2].split()] for b in e]})
    return blocks


def test_reflection_field(args, work, results, golden):
    """s_reflectionTest's energy fields (#17, step 1) on FIELD_MAPS: the
    tracer's, and with Steam Audio its response's at the same places."""
    variant = REFL_VARIANT if REFL_VARIANT in VARIANTS else REFL_ENGINE_VARIANT
    if variant not in VARIANTS:
        results.add("reflection field", "SKIP", "needs --steamaudio or --hrtf-data")
        return
    with_sa = variant == REFL_VARIANT
    print(f"reflection field test ({variant})")
    rows, digest = [], hashlib.md5()

    def ok(name, cond, detail):
        results.add(f"[field] {name}", "PASS" if cond else "FAIL", detail)

    for mapname in FIELD_MAPS:
        home = os.path.join(work, f"field-{mapname}")
        shutil.rmtree(home, ignore_errors=True)
        os.makedirs(home)
        places = field_places(args.basepath, mapname)
        places.append(places[0])     # the first again: the tracer must repeat itself
        lines = [f"s_reflectionTest {POSITIONAL_SOUND} field-{n}.wav " + " ".join("%g" % v for v in listener + source)
                 for n, (_, listener, source) in enumerate(places)]
        out = run_engine(args, home, VARIANTS[variant] + ["+map", mapname] + exec_script(home, "field", lines) + ["+quit"])
        heads = [m.groupdict() for m in FIELD_RE.finditer(out)]
        tracer = field_blocks(out, "tracer")
        sa = field_blocks(out, "steamaudio") if with_sa else []
        sa_heads = FIELD_SA_RE.findall(out) if with_sa else []
        sa_times = [m.groupdict() for m in FIELD_SA_TIME_RE.finditer(out)] if with_sa else []
        fits = FIELD_FIT_RE.findall(out) if with_sa else []
        if len(heads) != len(lines) or len(tracer) != len(lines) or (
                with_sa and (len(sa) != len(lines) or len(sa_heads) != len(lines) or len(sa_times) != len(lines)
                             or len(fits) != len(lines))):
            results.add(f"[field] {mapname}", "FAIL", "missing output; engine log:\n" + out[-2000:])
            continue
        ok(f"{mapname}: tracer from a worker thread", all(h["from"] == "a worker" for h in heads),
           ", ".join(sorted(set(h["from"] for h in heads))))
        ok(f"{mapname}: tracer repeats itself", tracer[0] == tracer[-1] and
           (heads[0]["casts"], heads[0]["hits"]) == (heads[-1]["casts"], heads[-1]["hits"]),
           "spawn %d traced twice" % places[0][0])
        ok(f"{mapname}: tracer gives the same fields on any number of threads", all(h["same"] == "yes" for h in heads),
           "on %s, %s and %s threads, for 1, %s and %s sources, at every place" % (
               heads[0]["threads"], heads[0]["threads2"], heads[0]["threads1"], heads[0]["n4"], heads[0]["n32"]))
        for line in re.findall(r"^reflectiontest: tracer (?:decay|energy).*$", out, re.M):
            digest.update(line.encode())
        for n, (spawn, _, _) in enumerate(places[:-1]):
            h, t = heads[n], tracer[n]
            where = f"{mapname}: spawn {spawn}"
            ok(f"{where}: tracer decays in every band", all(x > 0 for x in t["edt"]) and all(x > -100 for x in t["total"]),
               "EDT %s s, energy %s dB" % (" ".join("%.2f" % x for x in t["edt"]), " ".join("%.1f" % x for x in t["total"])))
            row = {"map": mapname, "pair": str(spawn), "tracer": t, "cost": h}
            if with_sa:
                s = sa[n]
                row["sa"], row["sa_cost"] = s, sa_times[n]
                fit = [float(x) for x in fits[n]]
                ok(f"{where}: Steam Audio's field recovered from its response", fit[0] <= FIELD_FIT_LEFT and fit[1] <= FIELD_ROUND_TRIP_DB,
                   "the fit leaves %.2f%% of the response (at most %g%%); round trip %.2f dB RMS (at most %g), %.2f dB at most" % (
                       fit[0], FIELD_FIT_LEFT, fit[1], FIELD_ROUND_TRIP_DB, fit[2]))
                dl = [t["total"][k] - s["total"][k] for k in range(3)]
                ok(f"{where}: energy per band against Steam Audio", all(abs(x) <= FIELD_LEVEL_DB for x in dl),
                   "tracer minus Steam Audio %s dB (at most %g apart)" % (" ".join("%+.1f" % x for x in dl), FIELD_LEVEL_DB))
                early = lambda d, k: 10 * math.log10(sum(10 ** (x / 10) for x in d["bins"][k][:FIELD_EARLY_BINS]) + 1e-30)
                de = [early(t, k) - early(s, k) for k in range(3)]
                ok(f"{where}: first 50 ms per band against Steam Audio", all(abs(x) <= FIELD_LEVEL_DB for x in de),
                   "tracer minus Steam Audio %s dB (at most %g apart)" % (" ".join("%+.1f" % x for x in de), FIELD_LEVEL_DB))
                results.add(f"[field] {where}: decay against Steam Audio", "INFO",
                            "EDT %s s against %s s; T20 %s s against %s s; T30 %s s against %s s" % tuple(
                                " ".join("%.2f" % x for x in d[k]) for k in ("edt", "t20", "t30") for d in (t, s)))
            rows.append(row)
        h = heads[0]
        results.add(f"[field] {mapname}: tracer cost", "INFO",
                    "%s rays, %s bounces, %s triangles: %s ms for 1 source, %s ms for %s, %s ms for %s on %s threads "
                    "(%s / %s / %s ms on %s, %s / %s / %s ms on %s); scene %s kB, field %s kB a source%s" % (
                        h["rays"], h["bounces"], h["tris"], h["ms1"], h["ms4"], h["n4"], h["ms32"], h["n32"], h["threads"],
                        h["ms1_2"], h["ms4_2"], h["ms32_2"], h["threads2"], h["ms1_1"], h["ms4_1"], h["ms32_1"], h["threads1"],
                        h["scene"], h["field"],
                        "; Steam Audio's simulation %s / %s / %s ms on %s threads, %s / %s / %s ms on %s" % tuple(
                            sa_times[0][k] for k in ("ms1", "ms4", "ms32", "threads", "ms1_n", "ms4_n", "ms32_n", "threads_n"))
                        if with_sa else ""))
    if with_sa and rows:
        for k, limit in (("edt", FIELD_EDT_RATIO), ("t30", None)):
            logs = [math.log(r["tracer"][k][b] / r["sa"][k][b]) for r in rows for b in range(3)
                    if r["tracer"][k][b] > 0 and r["sa"][k][b] > 0]
            if not logs:
                continue
            mean = math.exp(sum(logs) / len(logs))
            detail = "tracer over Steam Audio %.2f, geometric mean over %d places and bands" % (mean, len(logs))
            if limit:
                ok(f"{k.upper()} against Steam Audio, all places", 1 / limit <= mean <= limit, detail + " (within a factor %g)" % limit)
            else:
                results.add(f"[field] {k.upper()} against Steam Audio, all places", "INFO", detail)
    check_golden(results, golden, "reflection-field", digest.hexdigest(), args.update_golden)
    print_field_table(rows, with_sa)


def print_field_table(rows, with_sa):
    """The comparison as Markdown tables, for the PR and the step 4 decision."""
    if not rows:
        return
    f3 = lambda v, fmt="%.2f": " / ".join(fmt % x for x in v)
    print("\nreflection field: per band (< 800 Hz / 800 Hz-8 kHz / > 8 kHz)\n")
    if with_sa:
        print("| Map | Spawn | EDT tracer (s) | EDT Steam Audio (s) | T30 tracer (s) | T30 Steam Audio (s) "
              "| Energy tracer (dB) | Energy Steam Audio (dB) |")
        print("|---|---|---|---|---|---|---|---|")
        for r in rows:
            t, s = r["tracer"], r["sa"]
            print(f"| {r['map']} | {r['pair']} | {f3(t['edt'])} | {f3(s['edt'])} | {f3(t['t30'])} | {f3(s['t30'])} | "
                  f"{f3(t['total'], '%.1f')} | {f3(s['total'], '%.1f')} |")
    else:
        print("| Map | Spawn | EDT (s) | T20 (s) | T30 (s) | Energy (dB) |")
        print("|---|---|---|---|---|---|")
        for r in rows:
            t = r["tracer"]
            print(f"| {r['map']} | {r['pair']} | {f3(t['edt'])} | {f3(t['t20'])} | {f3(t['t30'])} | {f3(t['total'], '%.1f')} |")
    print()
    h0 = rows[0]["cost"]
    on = lambda key: "Tracer on %s, 1 / 4 / 32 sources (ms)" % ("%s threads" % h0[key] if h0[key] != "1" else "1 thread")
    heads = "| Map | Triangles | %s | %s | %s |" % (on("threads"), on("threads2"), on("threads1"))
    if with_sa:
        s0 = rows[0]["sa_cost"]
        print(heads + " Steam Audio on %s threads, 1 / 4 / 32 sources (ms) | Steam Audio on %s threads, 1 / 4 / 32 sources (ms) "
              "| Scene (kB) | Field (kB a source) |" % (s0["threads_n"], s0["threads"]))
        print("|---|---|---|---|---|---|---|---|---|")
    else:
        print(heads + " Scene (kB) | Field (kB a source) |")
        print("|---|---|---|---|---|---|---|")
    for mapname in dict.fromkeys(r["map"] for r in rows):
        mine = [r for r in rows if r["map"] == mapname]
        mean = lambda key: sum(float(r["cost"][key]) for r in mine) / len(mine)
        h = mine[0]["cost"]
        tracer = " | ".join("%.1f / %.1f / %.1f" % (mean("ms1" + t), mean("ms4" + t), mean("ms32" + t)) for t in ("", "_2", "_1"))
        if with_sa:
            sa_mean = lambda key: sum(float(r["sa_cost"][key]) for r in mine) / len(mine)
            sa_ms = " | ".join("%.1f / %.1f / %.1f" % (sa_mean("ms1" + t), sa_mean("ms4" + t), sa_mean("ms32" + t)) for t in ("_n", ""))
            print(f"| {mapname} | {h['tris']} | {tracer} | {sa_ms} | {h['scene']} | {h['field']} |")
        else:
            print(f"| {mapname} | {h['tris']} | {tracer} | {h['scene']} | {h['field']} |")
    print("\n(costs: the mean over the map's places)\n")


def test_reflection_order(args, work, results):
    """s_reflectionOrderTest (#12) at order 3 at the reflection test's places:
    the order-3 split against single effects, each on a response of its own
    simulated at the same place, the early simulation against the main one,
    and the energy in orders 2 and 3."""
    print("reflection order test")
    spawns = spawn_points(args.basepath, OCCLUSION_MAP)
    home = os.path.join(work, "reflection-order")
    shutil.rmtree(home, ignore_errors=True)
    os.makedirs(home)
    cmds = []
    for i in REFL_SPAWNS:
        x, y, z = spawns[i]
        cmds.append("+s_reflectionOrderTest " + " ".join("%g" % v for v in (x, y, z + EYE_HEIGHT, x + 128, y, z + EYE_HEIGHT)))
    out = run_engine(args, home, VARIANTS[REFL_VARIANT] + ["+set", "s_reflectionOrder", "3", "+map", OCCLUSION_MAP] + cmds + ["+quit"])
    diffs = re.findall(r"reflectionordertest: early ([\d.]+) s; largest differences relative to the order-3 peak ([\d.e+-]+): "
                       r"split at the early time, orders 0-1, against order 1 (\S+), orders 2-3 against order 3 for the early time (\S+); "
                       r"no early part against order 1 (\S+); early part the whole response against order 3 (\S+)", out)
    sims = re.findall(r"reflectionordertest: the early simulation's orders 0-1 against the main one's over the early time: "
                      r"largest difference (\S+) of their peak", out)
    shares = re.findall(r"reflectionordertest: after ([\d.]+) s: ([\d.]+)% of the orders 2-3 energy, which is ([\d.]+)%", out)
    if len(diffs) != len(REFL_SPAWNS) or len(sims) != len(REFL_SPAWNS) or len(shares) != 3 * len(REFL_SPAWNS):
        results.add("reflection order test", "FAIL", "missing output; engine log:\n" + out[-2000:])
        return
    names = ("early time, orders 0-1 = order 1", "early time, orders 2-3 = order 3 for that time",
             "no early part = order 1", "early part the whole response = order 3")
    for n, (spawn, d) in enumerate(zip(REFL_SPAWNS, diffs)):
        vals = [float(v) for v in d[2:]]
        for name, v in zip(names, vals):
            results.add(f"spawn {spawn}: order-3 split, {name}", "PASS" if float(d[1]) > 0 and v <= REFL_ORDER_TOLERANCE else "FAIL",
                        "largest difference %.3g of the peak (at most %g)" % (v, REFL_ORDER_TOLERANCE))
        results.add(f"spawn {spawn}: early simulation against the main one, orders 0-1 over the early time", "INFO",
                    "largest difference %.3g of their peak (separate rays; SA_Reflect plays orders 0-1 from the main one only)" % float(sims[n]))
        results.add(f"spawn {spawn}: energy in orders 2-3 after the early time", "INFO", "; ".join(
            "after %s s %s%% of it (%s%% of the energy there)" % s for s in shares[3 * n:3 * n + 3]))


def early_late(path, early, late_from):
    """The reflections-only segment of an s_reflectionTest file: its energy
    before early and after late_from seconds, its broadband envelope over the
    early part, and the segment itself."""
    audio, rate = read_wav(path)
    seg = len(audio) // 3
    refl = audio[2 * seg:].astype(np.float64)
    m = (refl ** 2).sum(axis=1)
    e = int(early * rate)
    return m[:e].sum(), m[int(late_from * rate):].sum(), m[:e], refl, rate


def test_imagesource_ab(args, work, results):
    """s_reflectionTest with s_reflectionEarly steamaudio and imagesource (#16)."""
    spawns = spawn_points(args.basepath, OCCLUSION_MAP)
    if not spawns and BASEGAME != "baseq3":
        results.add("image sources A/B", "SKIP", f"needs {OCCLUSION_MAP}, which the game data doesn't have (retail data)")
        return
    for case, (base, extra) in IS_AB_CASES.items():
        if base not in VARIANTS:
            results.add(f"image sources A/B: {case}", "SKIP", f"needs the {base} variant (--steamaudio, --hrtf-data)")
            continue
        print(f"image source A/B ({case})")
        home = os.path.join(work, "imagesource-ab-" + re.sub(r"[^a-z0-9]+", "-", case.lower()).strip("-"))
        shutil.rmtree(home, ignore_errors=True)
        os.makedirs(home)
        tail = base == "spatial-refl-engine"
        write_click(home)
        # renders: Steam Audio's early part, then the image sources' (with
        # Steam Audio, keeping its response, then cutting it at the early time).
        # The second run repeats the first over the engine's tail; with Steam
        # Audio it is at another distance, for its time origin
        modes = [("steamaudio", "steamaudio", "keep")] + ([("imagesource", "imagesource", "keep")] if tail else
                 [("keep", "imagesource", "keep"), ("cut", "imagesource", "cut")])
        cmds, names = [], []
        for tag, early, handover in modes:
            cmds += [f"set s_reflectionEarly {early}", f"set s_imageSourceHandOver {handover}"]
            for i in REFL_SPAWNS:
                x, y, z = spawns[i]
                for run, ahead in ((1, IS_AB_AHEAD[0]), (2, IS_AB_AHEAD[0] if tail else IS_AB_AHEAD[1])):
                    if tag == "keep" and run == 2:
                        continue
                    pos = (x, y, z + EYE_HEIGHT, x + ahead, y, z + EYE_HEIGHT)
                    names.append(f"ab-{tag}-{i}-{run}.wav")
                    cmds.append(f"s_reflectionTest {POSITIONAL_SOUND} {names[-1]} " + " ".join("%g" % v for v in pos))
                    if tail and tag == "imagesource" and run == 1:
                        # a click: the attack's reflections (#212)
                        names.append(f"ab-click-{i}.wav")
                        cmds.append(f"s_reflectionTest {IS_CLICK} {names[-1]} " + " ".join("%g" % v for v in pos))
        out = run_engine(args, home, VARIANTS[base] + extra + ["+set", "s_reflectionOrder", "3", "+map", OCCLUSION_MAP]
                         + exec_script(home, "ab", cmds) + ["+quit"])
        wrote = re.findall(r"^reflectiontest: wrote (\S+) \((.*)\)$", out, re.M)
        images = [w for w in wrote if "the image sources' early part" in w[1]]
        if [w[0] for w in wrote] != names or len(images) != len([n for n in names if not n.startswith("ab-steamaudio")]):
            results.add(f"image sources A/B: {case}", "FAIL", f"{len(wrote)} files, {len(images)} with image sources; engine log:\n" + out[-2000:])
            continue
        db = lambda a, b: 10 * np.log10(a / b) if a > 0 and b > 0 else float("nan")
        taps = [float(t) for t in re.findall(r"^reflectiontest: image sources: ([\d.]+) taps a block", out, re.M)]
        results.add(f"image sources A/B: {case}: taps rendered", "PASS" if len(taps) == len(images) and min(taps) > 0 else "FAIL",
                    "taps a block in each render with them: " + ", ".join("%.2f" % t for t in taps))
        # Steam Audio's response plays the reflection lane's delay late (#14),
        # and its early part with it: its late part starts that much later
        lane = re.search(r"in a lane of \d+-frame blocks (\d+) frames late", wrote[0][1])
        rate = read_wav(os.path.join(home, "baseq3", wrote[0][0]))[1]
        late_from = IS_AB_LATE_FROM + (int(lane.group(1)) / rate if lane else 0.0)
        late = {"keep": [], "cut": []}      # each spawn's late part, dB against Steam Audio's alone
        for i in REFL_SPAWNS:
            where = f"image sources A/B: {case}: spawn {i}"
            f = lambda tag, run: early_late(os.path.join(home, "baseq3", f"ab-{tag}-{i}-{run}.wav"), IS_AB_EARLY, late_from)
            sa = f("steamaudio", 1)
            if tail:
                im = f("imagesource", 1)
                n = int(IS_AB_EARLY * im[4])
                added = ((im[3][:n] - sa[3][:n]) ** 2).sum()
                results.add(f"{where}: the image sources add an early part", "PASS" if db(added, sa[0]) >= IS_AB_ADDED_DB else "FAIL",
                            "early part (first %.0f ms) %+.1f dB with them; what they add is %+.1f dB against the tail's early part (at least %+.0f)" % (
                                IS_AB_EARLY * 1000, db(im[0], sa[0]), db(added, sa[0]), IS_AB_ADDED_DB))
                again = f("imagesource", 2)[3]
                diff = np.abs(im[3] - again).max() / max(np.abs(im[3]).max(), 1e-12)
                results.add(f"{where}: repeatable", "PASS" if diff <= IS_AB_REPEAT else "FAIL",
                            "largest difference between two runs %.2g of the peak (at most %g)" % (diff, IS_AB_REPEAT))
                # the click: the direct sound plus its reflections, less the
                # direct sound alone, in its first 10 ms (the tail starts at 20)
                audio, rate = read_wav(os.path.join(home, "baseq3", f"ab-click-{i}.wav"))
                seg = len(audio) // 3
                dry = audio[:seg].astype(np.float64)
                refl = audio[seg:2 * seg].astype(np.float64) - dry
                first = (refl[:int(IS_CLICK_FIRST * rate)] ** 2).sum()
                results.add(f"{where}: a new sound's attack keeps its reflections", "PASS" if db(first, (dry ** 2).sum()) >= IS_CLICK_MIN_DB else "FAIL",
                            "a click's reflections in its first %.0f ms %+.1f dB over its direct sound (at least %+.0f)" % (
                                IS_CLICK_FIRST * 1000, db(first, (dry ** 2).sum()), IS_CLICK_MIN_DB))
                continue
            keep, cut = f("keep", 1), f("cut", 1)
            results.add(f"{where}: keep, the early part's level stays", "PASS" if abs(db(keep[0], sa[0])) <= IS_AB_KEEP_DB else "FAIL",
                        "first %.0f ms %+.2f dB with the image sources on Steam Audio's whole response (within %.1f)" % (
                            IS_AB_EARLY * 1000, db(keep[0], sa[0]), IS_AB_KEEP_DB))
            for tag, m in (("keep", keep), ("cut", cut)):
                late[tag].append(db(m[1], sa[1]))
                results.add(f"{where}: {tag}, the late part stays Steam Audio's", "PASS" if abs(late[tag][-1]) <= IS_AB_LATE_DB else "FAIL",
                            "after %.0f ms %+.2f dB with the image sources (within %.1f)" % (late_from * 1000, late[tag][-1], IS_AB_LATE_DB))
            # Steam Audio's time origin: its early part's onset against the
            # image sources' alone, whose taps are (L - Ld) / c after the direct sound
            onsets = []
            for run, ahead in ((1, IS_AB_AHEAD[0]), (2, IS_AB_AHEAD[1])):
                o = [onset_ms(f(t, run)[2], f(t, run)[4]) for t in ("steamaudio", "cut")]
                onsets.append("%g units (direct %.1f ms): Steam Audio's %.1f ms, the image sources' %.1f ms" % (
                    ahead, ahead / IS_AB_UNITS_PER_S * 1000, o[0], o[1]))
            results.add(f"{where}: cut, the image sources play the early part",
                        "PASS" if db(cut[0], sa[0]) >= IS_AB_ADDED_DB else "FAIL",
                        "first %.0f ms %+.1f dB with first-order image sources alone, against Steam Audio's (at least %+.0f; silent taps leave almost nothing)" % (
                            IS_AB_EARLY * 1000, db(cut[0], sa[0]), IS_AB_ADDED_DB))
            results.add(f"{where}: cut, onsets", "INFO", "at -%.0f dB, " % IS_AB_ONSET_DB + "; ".join(onsets))
        # a level change: the spawns' mean, steadier than a row (#233)
        for tag, v in late.items():
            if v:
                mean = sum(v) / len(v)
                results.add(f"image sources A/B: {case}: {tag}, the late part's level over the spawns", "PASS" if abs(mean) <= IS_AB_LATE_MEAN_DB else "FAIL",
                            "mean %+.2f dB over %d spawns (within %.1f)" % (mean, len(v), IS_AB_LATE_MEAN_DB))


# the fill against no fill at q3dm1's spawns 0 and 3, at CALIBRATED_TONES, measured on
# linux-x86_64 and darwin-aarch64 (#340): the same to 0.1 dB on both builds
IS_FILL_FIRST10_DB = 1.0             # the fill raises the first 10 ms by at least this (measured +5.6 and +2.5)
IS_FILL_RAISE_DB = 3.0               # the fill raises the first 20 ms by at least this (measured +5.9 and +7.5)
# the first 100 ms with the fill over without it: the tail waits for the early
# part's end with the fill (SP_FillTailDelay), and without it carries more
# from 20 to 100 ms than the fill does, so the fill lowers it (measured -4.0 and -2.8)
IS_FILL_100_DB = (-6.0, 0.0)
IS_FILL_LATE_DB = 1.0                # the tail from 100 to 500 ms with the fill against without it, within (measured +0.1 to +0.2)


def test_imagesource_fill(args, work, results):
    """The early fill (#212): a click's first 100 ms in 10 ms bins, the engine's
    tail and image sources with the fill against without it (#340; until then
    against Steam Audio's). It runs at CALIBRATED_TONES: the defaults move the
    fill's level and the reverb against their own without the fill, by ear."""
    if REFL_ENGINE_VARIANT not in VARIANTS:
        results.add("early fill", "SKIP", "needs --hrtf-data")
        return
    spawns = spawn_points(args.basepath, OCCLUSION_MAP)
    if len(spawns) <= max(REFL_SPAWNS):
        results.add("early fill", "SKIP", f"needs {OCCLUSION_MAP} (retail data); run tests/audio/run_audio_tests.py locally")
        return
    print("early fill")
    runs = {"fill": VARIANTS[REFL_ENGINE_VARIANT] + CALIBRATED_TONES + ["+set", "s_reflectionEarly", "imagesource", "+set", "s_reflectionFill", "1"],
            "nofill": VARIANTS[REFL_ENGINE_VARIANT] + CALIBRATED_TONES + ["+set", "s_reflectionEarly", "imagesource", "+set", "s_reflectionFill", "0"]}
    energy = {}
    for tag, extra in runs.items():
        home = os.path.join(work, "fill-" + tag)
        shutil.rmtree(home, ignore_errors=True)
        os.makedirs(home)
        write_click(home)
        cmds = []
        for i in REFL_SPAWNS:
            x, y, z = spawns[i]
            pos = (x, y, z + EYE_HEIGHT, x + IS_AB_AHEAD[0], y, z + EYE_HEIGHT)
            cmds.append(f"s_reflectionTest {IS_CLICK} fill-{i}.wav " + " ".join("%g" % v for v in pos))
        out = run_engine(args, home, extra + ["+map", OCCLUSION_MAP] + exec_script(home, "fill", cmds) + ["+quit"])
        # one "wrote ..., the early fill" a render: each place had its field
        filled = len(re.findall(r"wrote .*the early fill", out))
        for i in REFL_SPAWNS:
            path = os.path.join(home, "baseq3", f"fill-{i}.wav")
            if not os.path.exists(path) or (tag == "fill" and filled != len(REFL_SPAWNS)):
                results.add(f"early fill: {tag}", "FAIL", "no render with the fill; engine log:\n" + out[-2000:])
                return
            audio, rate = read_wav(path)
            seg = len(audio) // 3
            dry = audio[:seg].astype(np.float64)
            m = ((audio[seg:2 * seg].astype(np.float64) - dry) ** 2).sum(axis=1)
            w = int(0.01 * rate)
            energy[(tag, i)] = [m[k * w:(k + 1) * w].sum() for k in range(50)]
    db = lambda a, b: 10 * np.log10(a / b) if a > 0 and b > 0 else float("nan")
    for i in REFL_SPAWNS:
        where = f"early fill: spawn {i}"
        on, off = (np.array(energy[(t, i)]) for t in ("fill", "nofill"))
        # a bin with nothing in it without the fill (10 to 20 ms at both places) prints nan
        bins = " ".join("%+.1f" % db(on[k], off[k]) for k in range(10))
        r10 = db(on[0], off[0])
        results.add(f"{where}: it raises the first 10 ms", "PASS" if r10 >= IS_FILL_FIRST10_DB else "FAIL",
                    "%+.1f dB (at least %+.0f)" % (r10, IS_FILL_FIRST10_DB))
        r = db(on[:2].sum(), off[:2].sum())
        results.add(f"{where}: it raises the first 20 ms", "PASS" if r >= IS_FILL_RAISE_DB else "FAIL",
                    "%+.1f dB (at least %+.0f)" % (r, IS_FILL_RAISE_DB))
        d = db(on[:10].sum(), off[:10].sum())
        results.add(f"{where}: the first 100 ms with the tail waiting for it", "PASS" if IS_FILL_100_DB[0] <= d <= IS_FILL_100_DB[1] else "FAIL",
                    "%+.1f dB with the fill (%+.0f to %+.0f); per 10 ms: %s" % (d, *IS_FILL_100_DB, bins))
        late = db(on[10:].sum(), off[10:].sum())
        results.add(f"{where}: the tail after the early part stays", "PASS" if abs(late) <= IS_FILL_LATE_DB else "FAIL",
                    "100 to 500 ms %+.2f dB with the fill (within %.1f)" % (late, IS_FILL_LATE_DB))


IS_FILLDIR_OFFSETS = (-160, -96, -48, 48, 96, 160)   # units to the listener's left (+y) of each spawn: some places near a wall
IS_FILLDIR_WINDOW = (0.01, 0.1)      # s after the direct sound: the fill's part, past the first image-source paths
# the limits, from one darwin-aarch64 run (#291): 8 places with a field, 4 of them lateral
IS_FILLDIR_MIN_LATERAL = 0.10        # the field's mean direction this far to a side (mid band) counts as lateral (measured 0.10 to 0.22)
IS_FILLDIR_ILD_DB = 0.5              # at each lateral place the ILD moves toward that side by at least this (measured +0.87 to +3.16 dB)
IS_FILLDIR_IACC = 0.03               # and the IACC rises by at least this on average over them (measured +0.10; +0.01 to +0.20 each)
IS_FILLDIR_SIGN_LATERAL = 0.05       # at every place this far to a side the ILD moves the field's way at all (measured 6 of 6)


def iacc(l, r, rate, lag_ms=1.0):
    """The interaural cross-correlation's largest magnitude within +-lag_ms, normalised."""
    n = int(lag_ms * rate / 1000)
    norm = np.sqrt((l * l).sum() * (r * r).sum())
    if norm <= 0:
        return float("nan")
    full = np.correlate(l, r, mode="full")
    mid = len(r) - 1
    return float(np.abs(full[mid - n:mid + n + 1]).max() / norm)


def test_imagesource_fill_direction(args, work, results):
    """The early fill's direction (#253 step 2): with s_reflectionFillDirection
    1 the fill's taps lean toward the field's mean direction. At places where
    the field comes from one side (a near wall), the fill's interaural level
    difference over its part must move toward that side and its interaural
    cross-correlation must rise, against s_reflectionFillDirection 0 at the
    same place. The test's listener faces +x, so the field's y is its left."""
    if REFL_ENGINE_VARIANT not in VARIANTS:
        results.add("early fill direction", "SKIP", "needs --hrtf-data")
        return
    spawns = spawn_points(args.basepath, OCCLUSION_MAP)
    if len(spawns) <= max(REFL_SPAWNS):
        results.add("early fill direction", "SKIP", f"needs {OCCLUSION_MAP} (retail data); run tests/audio/run_audio_tests.py locally")
        return
    print("early fill direction")
    places = [(i, dy) for i in REFL_SPAWNS for dy in IS_FILLDIR_OFFSETS]
    base = VARIANTS[REFL_ENGINE_VARIANT] + ["+set", "s_reflectionEarly", "imagesource", "+set", "s_reflectionFill", "1"]
    renders, lateral, rate = {}, {}, 48000
    for on in (0, 1):
        home = os.path.join(work, f"filldir-{on}")
        shutil.rmtree(home, ignore_errors=True)
        os.makedirs(home)
        write_click(home)
        cmds = []
        for i, dy in places:
            x, y, z = spawns[i]
            pos = (x, y + dy, z + EYE_HEIGHT, x + IS_AB_AHEAD[0], y + dy, z + EYE_HEIGHT)
            cmds.append(f"s_reflectionTest {IS_CLICK} filldir-{i}-{dy}.wav " + " ".join("%g" % v for v in pos))
        out = run_engine(args, home, base + ["+set", "s_reflectionFillDirection", str(on), "+map", OCCLUSION_MAP]
                         + exec_script(home, "filldir", cmds) + ["+quit"])
        # each render's own lines come before its "wrote <file>": the field's
        # direction per band, band 0 first, with the option. Kept by that file,
        # so a render that stops before its "wrote" lends its lines to no other
        # place (#310)
        dirs, lines = {}, []
        for line in out.splitlines():
            d = re.match(r"reflectiontest: early fill direction band (\d): ([-\d.]+) ([-\d.]+) ([-\d.]+)", line)
            w = re.match(r"reflectiontest: wrote (\S+)", line)
            if d:
                lines = ([] if d[1] == "0" else lines) + [d.groups()]
            elif w:
                dirs[w[1]], lines = lines, []
        for i, dy in places:
            name = f"filldir-{i}-{dy}.wav"
            path = os.path.join(home, "baseq3", name)
            if not os.path.exists(path):
                continue
            audio, rate = read_wav(path)
            seg = len(audio) // 3
            refl = audio[seg:2 * seg].astype(np.float64) - audio[:seg].astype(np.float64)
            a, b = int(IS_FILLDIR_WINDOW[0] * rate), int(IS_FILLDIR_WINDOW[1] * rate)
            renders[(on, i, dy)] = refl[a:b]
            if on:
                mid = [d for d in dirs.get(name, []) if d[0] == "1"]
                if mid:
                    lateral[(i, dy)] = float(mid[0][2])
    if not lateral:
        results.add("early fill direction", "FAIL", "no field direction printed with s_reflectionFillDirection 1")
        return
    energy = lambda r, c: (r[:, c] ** 2).sum()
    rows, side, leaning = [], [], []
    for (i, dy), y in sorted(lateral.items()):
        if (0, i, dy) not in renders or (1, i, dy) not in renders:
            continue
        off, on = renders[(0, i, dy)], renders[(1, i, dy)]
        if min(energy(off, 0), energy(off, 1), energy(on, 0), energy(on, 1)) <= 0:
            continue
        ild_off = 10 * np.log10(energy(off, 0) / energy(off, 1))
        ild_on = 10 * np.log10(energy(on, 0) / energy(on, 1))
        c_off, c_on = iacc(off[:, 0], off[:, 1], rate), iacc(on[:, 0], on[:, 1], rate)
        rows.append("spawn %d %+d: field y %+.2f, ILD %+.2f -> %+.2f dB, IACC %.2f -> %.2f" % (i, dy, y, ild_off, ild_on, c_off, c_on))
        place = (i, dy, y, (ild_on - ild_off) * (1 if y > 0 else -1), c_on - c_off)
        if abs(y) >= IS_FILLDIR_SIGN_LATERAL:
            leaning.append(place)
        if abs(y) >= IS_FILLDIR_MIN_LATERAL:
            side.append(place)
    print("  " + "\n  ".join(rows))
    if not side:
        results.add("early fill direction: places with a lateral field", "FAIL",
                    f"none of {len(rows)} places has a field at least {IS_FILLDIR_MIN_LATERAL} to a side:\n  " + "\n  ".join(rows))
        return
    detail = "; ".join("spawn %d %+d (y %+.2f): ILD %+.2f dB toward it, IACC %+.2f" % s for s in side)
    least_ild = min(s[3] for s in side)
    mean_iacc = sum(s[4] for s in side) / len(side)
    results.add("early fill direction: the fill's ILD moves toward the field's side",
                "PASS" if least_ild >= IS_FILLDIR_ILD_DB else "FAIL",
                "%d places with |y| >= %.2f, the least %+.2f dB (at least %+.1f): %s" % (len(side), IS_FILLDIR_MIN_LATERAL, least_ild, IS_FILLDIR_ILD_DB, detail))
    results.add("early fill direction: the fill's IACC rises",
                "PASS" if mean_iacc >= IS_FILLDIR_IACC else "FAIL",
                "%+.2f on average at the same places (at least %+.2f); each %s" % (mean_iacc, IS_FILLDIR_IACC, ", ".join("%+.2f" % s[4] for s in side)))
    wrong = [s for s in leaning if s[3] <= 0]
    results.add("early fill direction: the ILD moves the field's way wherever it leans",
                "PASS" if not wrong else "FAIL",
                "%d of %d places with |y| >= %.2f%s" % (len(leaning) - len(wrong), len(leaning), IS_FILLDIR_SIGN_LATERAL,
                                                        "" if not wrong else ": not at " + ", ".join("spawn %d %+d (y %+.2f, %+.2f dB)" % s[:4] for s in wrong)))


def write_click(home):
    """IS_CLICK under home's baseq3: 48 kHz, one sample at full scale, then silence."""
    path = os.path.join(home, "baseq3", IS_CLICK)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    rate, n = 48000, 4800
    data = np.zeros(n, "<i2")
    data[0] = 32767
    with open(path, "wb") as f:
        f.write(b"RIFF" + struct.pack("<I", 36 + 2 * n) + b"WAVEfmt " + struct.pack("<IHHIIHH", 16, 1, 1, rate, rate * 2, 2, 16)
                + b"data" + struct.pack("<I", 2 * n) + data.tobytes())


def onset_ms(env, rate):
    """When a 1 ms smoothed energy envelope first comes within IS_AB_ONSET_DB of its peak."""
    k = max(int(rate / 1000), 1)
    sm = np.convolve(env, np.ones(k) / k, "same")
    if sm.max() <= 0:
        return float("nan")
    return int(np.argmax(sm >= sm.max() * 10 ** (-IS_AB_ONSET_DB / 10))) / rate * 1000


IS_AIR_PATHS = (500, 1000)      # units: a tap's path for s_imageSourceTest air, off the floor under the listener (#218)
IS_AIR_SKIP = 0.1               # s: the start, while the tap's gains glide up from 0


def test_imagesource_air(args, work, results):
    """s_imageSourceTest air (#218): air absorption (#15) on the image
    sources' taps. One tap of order 1 off a floor under the listener and the
    source, rendered by SP_ImageRenderTap with s_airAbsorption off and on:
    the loss per band must follow ISO 9613-1 at the tap's path length, as
    the direct sound's does at its distance (AIR_TOLERANCE_DB)."""
    if "spatial-hoa5" not in VARIANTS:
        results.add("image sources: air on the taps", "SKIP", "needs --hrtf-data (spatial-hoa5's image sources)")
        return
    home = os.path.join(work, "imagesource-air")
    shutil.rmtree(home, ignore_errors=True)
    os.makedirs(home)
    cmds = [f"+s_imageSourceTest air {p / 2:g} istap-air-{p}.wav" for p in IS_AIR_PATHS]
    out = run_engine(args, home, VARIANTS["spatial-hoa5"] + cmds + ["+quit"])
    worst, rows = 0.0, []
    for p in IS_AIR_PATHS:
        path = os.path.join(home, "baseq3", f"istap-air-{p}.wav")
        if not os.path.exists(path):
            results.add("image sources: air on the taps", "FAIL", f"no render of {p} units; engine log:\n" + out[-2000:])
            return
        x, rate = read_wav(path)
        x = x[int(IS_AIR_SKIP * rate):]
        w, row = air_band_losses(x[:, 0], x[:, 1], rate, p)
        worst = max(worst, w)
        rows.append(row)
    results.add("image sources: air on a tap follows ISO 9613-1 at its path length",
                "PASS" if worst <= AIR_TOLERANCE_DB else "FAIL",
                "largest difference %.2f dB (at most %.1f); %s" % (worst, AIR_TOLERANCE_DB, "; ".join(rows)))


def test_imagesource_box(args, work, results):
    """s_imageSourceTest box (#16): paths of orders 1 and 2 in shoebox rooms
    built in code against Allen and Berkley's images."""
    print("image source test: shoebox rooms")
    home = os.path.join(work, "imagesource-box")
    shutil.rmtree(home, ignore_errors=True)
    os.makedirs(home)
    cmds = ["+s_imageSourceTest box " + " ".join("%g" % v for v in size + src + lis) for size, src, lis in IS_BOXES]
    out = run_engine(args, home, VARIANTS["spatial"] + cmds + ["+quit"])
    got = re.findall(r"imagesourcetest box: (\d+) faces; order 1: (\d+) paths, (\d+) images of Allen and Berkley; "
                     r"order 2: (\d+) paths, (\d+) images; (\d+) unmatched; largest delay difference (\S+) samples "
                     r"\((\S+) of the path's\), largest gain difference (\S+) \(relative\)", out)
    if len(got) != len(IS_BOXES):
        results.add("image sources: shoebox", "FAIL", "missing output; engine log:\n" + out[-2000:])
        return
    for (size, _, _), g in zip(IS_BOXES, got):
        faces, p1, i1, p2, i2, unmatched = (int(v) for v in g[:6])
        delay, delay_rel, gain = (float(v) for v in g[6:])
        where = "image sources: shoebox %gx%gx%g" % size
        results.add(f"{where}: faces", "PASS" if faces == 6 else "FAIL", f"{faces} (expected the 6 walls)")
        results.add(f"{where}: paths are Allen and Berkley's images",
                    "PASS" if p1 == i1 == 6 and p2 == i2 == 18 and unmatched == 0 else "FAIL",
                    f"order 1: {p1} paths, {i1} images; order 2: {p2} paths, {i2} images; {unmatched} unmatched")
        results.add(f"{where}: delays and gains", "PASS" if delay_rel <= IS_BOX_DELAY_REL and gain <= IS_BOX_GAIN_REL else "FAIL",
                    "largest delay difference %.3g samples (%.3g of the delay along the path, at most %g), "
                    "largest gain difference %.3g (at most %g)" % (delay, delay_rel, IS_BOX_DELAY_REL, gain, IS_BOX_GAIN_REL))
    # the live search at order 2 (#154): its pruned pairs and legs must keep the strongest of the paths
    valid = re.findall(r"imagesourcetest box: validation at order 2: (\d+) paths kept of (\d+), (\d+) of them the search's, "
                       r"(\d+) stronger left out; without the search (\d+) kept, (\d+) of them the same; (\d+) valid before the limit", out)
    for (size, _, _), v in zip(IS_BOXES, valid + [None] * (len(IS_BOXES) - len(valid))):
        where = "image sources: shoebox %gx%gx%g: validation at order 2" % size
        if v is None:
            results.add(where, "FAIL", "missing output")
            continue
        kept, total, theirs, missed, again, same, found = (int(x) for x in v)
        results.add(where, "PASS" if kept == min(total, 16) and theirs == kept and missed == 0 and again == same == kept and found == total
                    else "FAIL",
                    f"{kept} paths kept of {total} (the strongest 16), {theirs} of them the search's, {missed} stronger left out; "
                    f"an update without the search kept {again}, {same} of them the same; {found} valid before the limit")


def test_imagesource_mover(args, work, results):
    """s_imageSourceTest mover (#229): a panel as an inline model placed by
    poses, against the same panel built in place."""
    print("image source test: a mover")
    home = os.path.join(work, "imagesource-mover")
    shutil.rmtree(home, ignore_errors=True)
    os.makedirs(home)
    out = run_engine(args, home, VARIANTS["spatial"] + ["+s_imageSourceTest mover", "+quit"])
    poses = re.findall(r"imagesourcetest mover: pose (\d+) .*?: (\d+) paths with the panel built in place, (\d+) with it placed, (\d+) matched, "
                       r"largest image difference (\S+) units; (\d+) off the panel, (\d+) of the room's alone blocked", out)
    total = re.search(r"imagesourcetest mover: (\d+) unmatched, .*: (ok|FAILED)$", out, re.M)
    if not poses or not total:
        results.add("image sources: a mover", "FAIL", "missing output; engine log:\n" + out[-2000:])
        return
    for p in poses:
        placed, built, matched = int(p[2]), int(p[1]), int(p[3])
        results.add(f"image sources: a mover, pose {p[0]}: its paths are the panel's built in place",
                    "PASS" if placed == built == matched and int(p[5]) > 0 else "FAIL",
                    f"{built} paths with the panel built in place, {placed} with it placed, {matched} matched (largest image difference "
                    f"{p[4]} units); {p[5]} off the panel, {p[6]} of the room's paths off one wall blocked by it")
    line = total.group(0).split("imagesourcetest mover: ", 1)[1]
    results.add("image sources: a mover: blocks, moves, and goes", "PASS" if total.group(2) == "ok" else "FAIL", line)


def test_imagesource_faces(args, work, results):
    """s_imageSourceTest faces (#273): the faces the image sources reflect
    off, merged across a T-junction and kept on their planes on a curved
    wall; a patch's triangles in none."""
    print("image source test: faces")
    home = os.path.join(work, "imagesource-faces")
    shutil.rmtree(home, ignore_errors=True)
    os.makedirs(home)
    out = run_engine(args, home, VARIANTS["spatial"] + ["+s_imageSourceTest faces", "+quit"])
    m = re.search(r"imagesourcetest faces: floor across a T-junction: (\d+) faces, (\d+) outline edges (\S+) units long \((\S+) on the seam\), "
                  r"(\d+) paths off the seam at edge 0 and (\d+) at edge 8; curved wall of (\d+) facets (\S+) degrees apart: (\d+) faces of at most (\d+) triangles, "
                  r"a triangle at most (\S+) degrees off its face's normal and (\S+) units off its plane; patch: (\d+) of its (\d+) triangles in faces: (ok|FAILED)$",
                  out, re.M)
    if not m:
        results.add("image sources: faces", "FAIL", "missing output; engine log:\n" + out[-2000:])
        return
    g = m.groups()
    results.add("image sources: faces: one face across a T-junction", "PASS" if g[0] == "1" and g[1] == "4" and float(g[3]) == 0 and g[4] == g[5] == "1" else "FAIL",
                f"a floor of two surfaces with a T-junction on their seam: {g[0]} faces (1), {g[1]} outline edges (4) {g[2]} units long (512), "
                f"{g[3]} on the seam (0); a reflection off the seam: {g[4]} paths at s_imageSourceEdge 0 and {g[5]} at 8 (1 each)")
    results.add("image sources: faces: a curved wall's faces stay on their planes", "PASS" if int(g[8]) > 1 and float(g[10]) <= 1.0 and float(g[11]) <= 0.5 else "FAIL",
                f"{g[6]} facets {g[7]} degrees apart: {g[8]} faces of at most {g[9]} triangles, a triangle at most {g[10]} degrees off its face's normal (1) "
                f"and {g[11]} units off its plane (0.5)")
    results.add("image sources: faces: a patch is in none", "PASS" if g[12] == "0" else "FAIL", f"{g[12]} of its {g[13]} triangles in faces")
    results.add("image sources: faces: all", "PASS" if g[14] == "ok" else "FAIL", g[14])


IS_GATE_MARK = "imagesource-gate: s_info"   # echoed before the s_info that test_imagesource_gate reads


def test_imagesource_gate(args, work, results):
    """s_reflections turns every reflection off, the image sources' included:
    spatial-hoa5 with s_reflectionEarly imagesource on q3dm1. With
    s_reflections 1 they play on hoa5's bus and the level's faces are read;
    with 0, s_info reports no early reflections and no level."""
    if "spatial-hoa5" not in VARIANTS:
        results.add("image sources: s_reflections", "SKIP", "needs --hrtf-data (spatial-hoa5's image sources)")
        return
    if not spawn_points(args.basepath, OCCLUSION_MAP):
        results.add("image sources: s_reflections", "SKIP", f"needs {OCCLUSION_MAP} (retail data); run tests/audio/run_audio_tests.py locally")
        return
    for refl in (1, 0):
        print(f"image sources: s_reflections {refl}")
        home = os.path.join(work, f"imagesource-reflections{refl}")
        shutil.rmtree(home, ignore_errors=True)
        os.makedirs(home)
        out = run_engine(args, home, VARIANTS["spatial-hoa5"] + [
            "+set", "s_reflections", str(refl), "+set", "s_reflectionEarly", "imagesource",
            # the image sources alone, as before the engine's tail became the default (#340)
            "+set", "s_reflectionEngine", "steamaudio",
            "+set", "com_maxfps", "125",
            "+devmap", OCCLUSION_MAP, "+wait 250", "+echo " + IS_GATE_MARK, "+s_info", "+quit"])
        info = out.rsplit(IS_GATE_MARK, 1)[1] if IS_GATE_MARK in out else ""
        early = re.search(r"^early reflections: (.*)$", info, re.M)
        level = re.search(r"^image sources: (no level|\S+: (\d+) of \d+ faces reflect)", info, re.M)
        if not early or not level:
            results.add(f"image sources: s_reflections {refl}", "FAIL", "missing s_info output; engine log:\n" + out[-2000:])
            continue
        detail = f"early reflections: {early.group(1)}; image sources: {level.group(1)}"
        if refl:
            results.add(f"image sources: {OCCLUSION_MAP}, s_reflections 1: they play on hoa5's bus, with the level's faces",
                        "PASS" if early.group(1) == "image sources, order 5 (hoa5's bus)" and level.group(2) and int(level.group(2)) > 0 else "FAIL",
                        detail)
        else:
            results.add(f"image sources: {OCCLUSION_MAP}, s_reflections 0: none play and no faces are read",
                        "PASS" if early.group(1).startswith("none (") and "s_reflections 1" in early.group(1) and level.group(1) == "no level" else "FAIL",
                        detail)


IS_DOOR_FRONT = (-1950, -2680, 60, -1990, -2640, 60)  # q3dm2: listener and source both in front of the closed door
IS_DOOR_THROUGH = DOOR_LISTENER + DOOR_SOURCE           # and the door between them


def test_imagesource_door(args, work, results):
    """s_reflectionTest at q3dm2's door (#229): its faces reflect, and it
    blocks the paths and the early fill's rays through the doorway."""
    if REFL_ENGINE_VARIANT not in VARIANTS:
        results.add("image sources: a door", "SKIP", "needs --hrtf-data")
        return
    if not map_entities(args.basepath, DOOR_MAP):
        results.add("image sources: a door", "SKIP", f"needs {DOOR_MAP} (retail data); run tests/audio/run_audio_tests.py locally")
        return
    print("image sources: a door")
    home = os.path.join(work, "imagesource-door")
    shutil.rmtree(home, ignore_errors=True)
    os.makedirs(home)
    # the view commands go in the script too, to stay within the engine's 32
    # command-line commands; then each place with the estimate's rooms, then
    # with the tracer's fields' (#273)
    cmds = ["wait 25", "noclip", "setviewpos %g %g %g 90" % DOOR_PLAYER, "wait 500"]
    for tail in ("estimate", "field"):
        cmds.append(f"set s_reflectionTail {tail}")
        cmds += [f"s_reflectionTest {POSITIONAL_SOUND} {name}-{tail}.wav " + " ".join("%g" % v for v in pos)
                 for name, pos in (("door-front", IS_DOOR_FRONT), ("door-through", IS_DOOR_THROUGH))]
    cmds.append("s_info")
    out = run_engine(args, home, VARIANTS[REFL_ENGINE_VARIANT] + [
        "+set", "s_reflectionEarly", "imagesource", "+set", "s_reflectionFill", "1",
        "+set", "com_maxfps", "125",
        "+devmap", DOOR_MAP] + exec_script(home, "door", cmds) + ["+quit"])
    paths = re.findall(r"reflectiontest: image sources: (\d+) movers placed with (\d+) faces that reflect and (\d+) triangles; "
                       r"(\d+) paths, (\d+) of them off movers", out)
    fills = re.findall(r"reflectiontest: early fill band 1 \(dB per 10 ms\):(.*)", out)
    room = r"decay (\S+) (\S+) (\S+) s, level (\S+) (\S+) (\S+); heard ([\d.]+)"
    rooms = re.findall(r"reflectiontest: room at the source: " + room, out)
    alone = re.findall(r"reflectiontest: room at the source without the movers \(#273\): " + room, out)
    traced = re.findall(r"reflectiontest: tracer with the movers: (\d+) placed, (\d+) triangles: .*; the same fields on each: (yes|no), hash ([0-9a-f]{8}); "
                        r"energy per band (\S+) (\S+) (\S+) dB, the world's alone (\S+) (\S+) (\S+) dB", out)
    live = (re.findall(r"rooms: movers: (\d+) triangles in inline models; placed anew for (\d+) jobs", out) or [None])[-1]
    if len(paths) != 4 or len(fills) != 4 or len(rooms) != 4 or len(alone) != 4 or len(traced) != 4 or not live:
        results.add("image sources: a door", "FAIL", "missing output; engine log:\n" + out[-2000:])
        return
    front, through = paths[:2]
    results.add("image sources: a door: the closed door reflects", "PASS" if int(front[0]) >= 1 and int(front[4]) >= 1 else "FAIL",
                f"in front of it: {front[0]} movers placed ({front[1]} faces, {front[2]} triangles), {front[3]} paths, {front[4]} off movers")
    energy = [sum(10 ** (float(v) / 10) for v in f.split()) for f in fills[:2]]
    db = lambda e: 10 * np.log10(e) if e > 0 else float("-inf")
    results.add("image sources: a door: it blocks the paths and the fill through the doorway",
                "PASS" if int(through[3]) == 0 and energy[1] < energy[0] * 10 ** (-IS_DOOR_FILL_DB / 10) else "FAIL",
                f"through it: {through[3]} paths; the early fill's mid band over its first 100 ms {db(energy[1]):.1f} dB, "
                f"in front of it {db(energy[0]):.1f} dB (at least {IS_DOOR_FILL_DB:.0f} dB less)")
    # the engine's tail's rooms and the tracer's fields take the door too (#273)
    for i, tail in ((1, "estimate"), (3, "field")):
        with_, without = rooms[i], alone[i]
        changed = abs(math.log(float(with_[4]) / float(without[4]))) if float(with_[4]) > 0 and float(without[4]) > 0 else float("inf")
        results.add(f"image sources: a door: the tail's rooms take it ({tail})",
                    "PASS" if float(with_[6]) <= IS_DOOR_HEARD and float(without[6]) > IS_DOOR_HEARD and changed >= IS_DOOR_ROOM_CHANGE else "FAIL",
                    f"through the closed door the source's room is heard {with_[6]} (at most {IS_DOOR_HEARD}), {without[6]} without the movers; "
                    f"its mid band decay {with_[1]} s and level {with_[4]}, without the movers {without[1]} s and {without[4]} "
                    f"(the level at least {IS_DOOR_ROOM_CHANGE * 4.343:.1f} dB apart)")
    results.add("image sources: a door: the rooms' jobs place the movers live",
                "PASS" if int(live[0]) > 0 and int(live[1]) >= 1 else "FAIL",
                f"{live[0]} triangles in inline models, placed anew for {live[1]} jobs")
    mid = [(float(t[5]), float(t[8])) for t in traced]
    results.add("image sources: a door: the tracer's fields take it", "PASS" if mid[1][0] <= mid[1][1] - IS_DOOR_FILL_DB else "FAIL",
                "mid band through the door %.1f dB with the movers, %.1f dB the world's alone (at least %.0f dB less); in front of it %.1f and %.1f dB"
                % (mid[1][0], mid[1][1], IS_DOOR_FILL_DB, mid[0][0], mid[0][1]))
    results.add("image sources: a door: the tracer's fields with the movers, the same on any number of threads",
                "PASS" if all(t[2] == "yes" for t in traced) and traced[0][3] == traced[2][3] and traced[1][3] == traced[3][3] else "FAIL",
                "; ".join(f"{t[0]} movers placed, {t[1]} triangles: the same: {t[2]}, hash {t[3]}" for t in traced[:2])
                + "; the same hashes again with the other tail: " + ("yes" if traced[0][3] == traced[2][3] and traced[1][3] == traced[3][3] else "no"))


IS_DOOR_FILL_DB = 20.0                # through the closed door, the fill at least this far under the one in front of it (measured: none at all)
IS_DOOR_HEARD = 0.1                   # through the closed door, the share of the source's room the listener hears, at most (measured 0; 0.73 without the movers)
IS_DOOR_ROOM_CHANGE = 0.1             # through it, the source's room's mid level with the door against without it, at least this apart (ln; measured 0.92 estimate, 0.55 field)


PATH_COMPARE_MAPS = ("q3dm1", "q3dm6")   # the engine's paths against Steam Audio's (#87)
PATH_COMPARE_PAIRS = 60                 # spawn pairs per map, at most


def unit(az, el):
    a, e = np.radians(az), np.radians(el)
    return np.array([np.cos(e) * np.cos(a), np.cos(e) * np.sin(a), np.sin(e)])


PATH_DOOR_DETOUR = 64.0         # units: with the door shut, no path within this of the doorway's (#277)
PATH_DOOR_HALF = (0.35, 0.65)   # a link's openness halfway through its fade
MOVERS_LINE = (r"pathing: movers \(#277\): (\d+) blocking, (\d+) links they can cover, (\d+) shut; (\d+) updates "
               r"\(([0-9.]+) us each, (\d+) traces\); (\d+) calls, ([0-9.]+) us each, (\d+) at most")
DOOR_SUMMARY = r"pathingdoortest: (\d+) poses, (\d+) blocking movers, (\d+) links they can cover; the movers' calls (\d+) us at most"


def test_pathing_door(args, work, results):
    """s_pathingDoorTest at q3dm2's closed door (#277), with the engine's
    pathing: the listener and the source on either side of it. Without the
    movers a path goes through the doorway; with the door standing shut, its
    links are shut and no path is as short; with it raised clear, the path is
    back, at about half halfway through the links' fade, then whole; standing
    again, shut again. The cost of a mover's update is reported. Then the
    door's own sound, which plays from inside it: shut, it keeps the path it
    has without the movers, as the door it comes from doesn't block it."""
    variant = PATHS_VARIANT
    if not map_entities(args.basepath, DOOR_MAP):
        results.add(f"[{variant}] pathing: a door", "SKIP", f"needs {DOOR_MAP} (retail data)")
        return
    print(f"pathing door test ({variant})")
    home = os.path.join(work, "pathing-door")
    shutil.rmtree(home, ignore_errors=True)
    os.makedirs(home)
    out = run_engine(args, home, VARIANTS[variant] + ["+set", "com_maxfps", "125",
                     "+devmap", DOOR_MAP] + exec_script(home, "pathdoor", [
                         "wait 25", "noclip", "setviewpos %g %g %g 90" % DOOR_PLAYER, "wait 500",
                         "s_pathingDoorTest " + " ".join("%g" % v for v in DOOR_LISTENER + DOOR_SOURCE),
                         "echo " + DOOR_OWN_MARKER,
                         "s_pathingDoorTest " + " ".join("%g" % v for v in DOOR_LISTENER + DOOR_OWN_SOURCE), "quit"]))
    out, _, own = out.partition(DOOR_OWN_MARKER)
    cases = {m[0]: (int(m[1]), float(m[2]) if m[2] else None, float(m[3]) if m[3] else None, int(m[4]), int(m[5]), float(m[6]))
             for m in re.findall(r"pathingdoortest: (.+?): (\d+) paths(?:, the shortest (\d+) units, its least open link ([\d.]+))?; "
                                 r"(\d+) links closed; (\d+) fading, ([\d.]+) open on average", out)}
    costs = re.findall(r"pathingdoortest: (.+?): (\d+) movers updated, ([\d.]+) us each on average, (\d+) link traces; the call (\d+) us", out)
    summary = re.search(DOOR_SUMMARY, out)
    names = ("without the movers", "as they stand", "raised, halfway through the fade", "raised", "back as they stand")
    if any(n not in cases for n in names) or not summary:
        results.add(f"[{variant}] pathing: a door", "FAIL", "missing s_pathingDoorTest output; engine log:\n" + out[-2000:])
        return

    def show(name):
        n, shortest, open_, closed, fading, fade_open = cases[name]
        return (f"{n} paths" + (f", the shortest {shortest:.0f} units at {open_:.2f} open" if n else "") + f"; {closed} links shut"
                + (f"; {fading} fading, {fade_open:.2f} open on average" if fading else ""))

    free = cases["without the movers"]
    results.add(f"[{variant}] pathing: a door: without the movers, a path goes through the doorway",
                "PASS" if free[0] > 0 else "FAIL", show("without the movers"))
    if not free[0]:
        return
    through = free[1]
    for name in ("as they stand", "back as they stand"):
        n, shortest, open_, closed, fading, fade_open = cases[name]
        results.add(f"[{variant}] pathing: a door: {name}, it shuts the path through the doorway",
                    "PASS" if closed > 0 and ( n == 0 or shortest >= through + PATH_DOOR_DETOUR ) else "FAIL",
                    show(name) + f" (none within {PATH_DOOR_DETOUR:.0f} units of the doorway's {through:.0f})")
    # the fade is the doorway's links': a path crossing it by an end, the sound's
    # or the listener's own sight of a probe beyond, follows the door at once
    n, shortest, open_, closed, fading, fade_open = cases["raised, halfway through the fade"]
    results.add(f"[{variant}] pathing: a door: raised, its links fade open and the path through the doorway is back",
                "PASS" if n and abs(shortest - through) <= 1.0 and fading > 0 and PATH_DOOR_HALF[0] <= fade_open <= PATH_DOOR_HALF[1] else "FAIL",
                show("raised, halfway through the fade") + f" halfway through the fade (the links {PATH_DOOR_HALF[0]} to {PATH_DOOR_HALF[1]} open)")
    n, shortest, open_, closed, fading, fade_open = cases["raised"]
    results.add(f"[{variant}] pathing: a door: raised clear, the path through the doorway is back",
                "PASS" if n and abs(shortest - through) <= 1.0 and open_ >= 0.999 and closed == 0 and fading == 0 else "FAIL", show("raised"))
    results.add(f"[{variant}] pathing: a door: the movers' updates", "INFO",
                f"{summary[1]} poses, {summary[2]} blocking movers, {summary[3]} links they can cover; "
                + "; ".join(f"{what}: {upd} updated, {us} us each, {tests} traces" for what, upd, us, tests, call in costs)
                + f"; a frame's call at most {summary[4]} us")

    # the door's own sound, from inside it: the door it comes from doesn't block it
    own_cases = {m[0]: (int(m[1]), float(m[2]) if m[2] else None)
                 for m in re.findall(r"pathingdoortest: (.+?): (\d+) paths(?:, the shortest (\d+) units)?", own)}
    alone, shut = own_cases.get("without the movers"), own_cases.get("as they stand")
    ok = bool(alone and shut and alone[0] and shut[0] and abs(shut[1] - alone[1]) <= 1.0)
    results.add(f"[{variant}] pathing: a door's own sound, from inside it shut, keeps its paths",
                "PASS" if ok else "FAIL",
                "; ".join(f"{name}: {c[0]} paths" + (f", the shortest {c[1]:.0f} units" if c[0] else "")
                          for name, c in (("without the movers", alone), ("as they stand", shut)) if c)
                or "missing s_pathingDoorTest output; engine log:\n" + own[-2000:])


def test_pathing_bobbing(args, work, results):
    """q3dm19's bobbing platforms (#277), which never stop: each is traced
    again once it has moved PTH_RETEST_MOVE, and then only the links near it.
    Stands at the spawn point nearest them for BOB_SECONDS and reports
    s_info's movers line: the platforms seen, their updates and traces, and
    the frame's call on average and at most."""
    variant = PATHS_VARIANT
    bobs = [int(kv["model"][1:]) for kv in map_entities(args.basepath, BOB_MAP)
            if kv.get("classname") == "func_bobbing" and kv.get("model", "").startswith("*")]
    if not bobs:
        results.add(f"[{variant}] pathing: bobbing platforms", "SKIP", f"needs {BOB_MAP} (retail data)")
        return
    bounds = map_model_bounds(args.basepath, BOB_MAP)
    centre = [sum((bounds[m][0][k] + bounds[m][1][k]) / 2 for m in bobs) / len(bobs) for k in range(3)]
    spawn = min(spawn_points(args.basepath, BOB_MAP), key=lambda p: sum((a - b) ** 2 for a, b in zip(p, centre)))
    home = os.path.join(work, "pathing-bobbing")
    shutil.rmtree(home, ignore_errors=True)
    os.makedirs(home)
    out = run_engine(args, home, VARIANTS[variant] + ["+set", "com_maxfps", "125",
                     "+devmap", BOB_MAP] + exec_script(home, "pathbob", [
                         "wait 25", "noclip", "setviewpos %g %g %g 0" % (spawn[0], spawn[1], spawn[2] + 40),
                         f"wait {BOB_SECONDS * 125}", "s_info", "quit"]))
    m = (re.findall(MOVERS_LINE, out) or [None])[-1]
    if not m:
        results.add(f"[{variant}] pathing: bobbing platforms", "FAIL", "missing s_info's movers line; engine log:\n" + out[-2000:])
        return
    seen, links, shut, updates, update_us, traces, calls, call_us, call_max = m
    results.add(f"[{variant}] pathing: bobbing platforms, the movers' cost", "INFO",
                f"{seen} of {len(bobs)} platforms seen, {links} links they can cover; over {calls} frames {updates} updates "
                f"({update_us} us each, {traces} traces), the frame's call {call_us} us on average, {call_max} us at most")


def test_pathing_pads(args, work, results):
    """s_pathingDoorTest standing on one of q3dm6's jump pads (#277): they come
    in the snapshot as brush entities, and their brushes are solid in the BSP
    (textures/common/trigger), but they are triggers, and shut no link. They
    aren't posed at all (#297): s_occlusionTest in the same place shows them
    in the snapshot and left out."""
    variant = PATHS_VARIANT
    pads = [int(kv["model"][1:]) for kv in map_entities(args.basepath, PAD_MAP)
            if kv.get("classname") == "trigger_push" and kv.get("model", "").startswith("*")]
    if not pads:
        results.add(f"[{variant}] pathing: jump pads", "SKIP", f"needs {PAD_MAP} (retail data)")
        return
    mins, maxs = map_model_bounds(args.basepath, PAD_MAP)[pads[0]]
    above = ((mins[0] + maxs[0]) / 2, (mins[1] + maxs[1]) / 2, maxs[2] + 48)
    spawn = min(spawn_points(args.basepath, PAD_MAP), key=lambda p: sum((a - b) ** 2 for a, b in zip(p, above)))
    home = os.path.join(work, "pathing-pads")
    shutil.rmtree(home, ignore_errors=True)
    os.makedirs(home)
    out = run_engine(args, home, VARIANTS[variant] + ["+set", "com_maxfps", "125",
                     "+devmap", PAD_MAP] + exec_script(home, "pathpads", [
                         "wait 25", "noclip", "setviewpos %g %g %g 0" % above, "wait 100",
                         f"s_occlusionTest {POSITIONAL_SOUND} pads.wav " + " ".join("%g" % v for v in above + spawn),
                         "s_pathingDoorTest " + " ".join("%g" % v for v in above + spawn), "quit"]))
    summary, snap = re.search(DOOR_SUMMARY, out), re.search(OCCLUSION_SNAPSHOT, out)
    if not summary or not snap:
        results.add(f"[{variant}] pathing: jump pads", "FAIL", "missing s_pathingDoorTest or s_occlusionTest output; engine log:\n" + out[-2000:])
        return
    poses, blocking, links = int(summary[1]), int(summary[2]), int(summary[3])
    seen, posable = int(snap[1]), int(snap[2])
    results.add(f"[{variant}] pathing: jump pads in sight shut no link",
                "PASS" if seen > posable and blocking == 0 and links == 0 else "FAIL",
                f"{seen} brush entities in the snapshot, {posable} that block sound; "
                f"{poses} posed, {blocking} blocking movers, {links} links they can cover")


def test_path_compare(args, work, results):
    """s_pathingCompare between spawn points whose straight line is blocked:
    whether the engine's pathing and Steam Audio's find a way round, how far
    Steam Audio's mean arrival is from the engine's nearest path and from its
    shortest, and per band (below 800 Hz, to 8 kHz, above) the engine's level
    against Steam Audio's gain times its EQ, in dB: its paths' powers summed
    (each plays from its own direction) and its shortest path alone.
    Reported, not checked."""
    variant = REFL_VARIANT
    report = []
    for mapname in PATH_COMPARE_MAPS:
        print(f"path comparison ({mapname})")
        pts = [(x, y, z + EYE_HEIGHT) for x, y, z in spawn_points(args.basepath, mapname)]
        pairs = [(a, b) for i, a in enumerate(pts) for b in pts[i + 1:]][:PATH_COMPARE_PAIRS]
        if not pairs:
            results.add(f"[paths] {mapname}", "FAIL", "no spawn points")
            continue
        home = os.path.join(work, f"paths-{mapname}")
        shutil.rmtree(home, ignore_errors=True)
        os.makedirs(home)
        # the first line again at the start: Steam Audio bakes its paths on its first simulation
        cmds = ["s_pathingCompare " + " ".join("%g" % v for v in a + b) for a, b in [pairs[0]] + pairs]
        out = run_engine(args, home, VARIANTS[variant] + ["+set", "s_pathing", "1", "+map", mapname]
                         + exec_script(home, "paths", cmds) + ["+quit"], timeout=args.timeout)
        lines = re.findall(r"pathcompare: straight (\d+) blocked (\d); engine (\d+):([^;]*); steamaudio: ([^\n]*)", out)[1:]
        graph = re.search(r"pathing graph: \S+, (.*)", out)
        if len(lines) != len(pairs):
            results.add(f"[paths] {mapname}", "FAIL", "missing s_pathingCompare output; engine log:\n" + out[-2000:])
            continue
        both = engine_only = sa_only = neither = 0
        nearest, shortest, bands, bands_shortest = [], [], [], []
        for straight, blocked, count, paths, sa in lines:
            if blocked != "1":
                continue
            vals = [float(v) for v in paths.split()]
            arrivals = [unit(vals[k + 1], vals[k + 2]) for k in range(0, len(vals), 8)]
            gains = np.array([vals[k + 5:k + 8] for k in range(0, len(vals), 8)]) if vals else None
            sa_vals = sa.split()
            sa_dir = unit(float(sa_vals[0]), float(sa_vals[1])) if len(sa_vals) == 6 else None
            if arrivals and sa_dir is not None:
                both += 1
                angles = [np.degrees(np.arccos(np.clip(a @ sa_dir, -1, 1))) for a in arrivals]
                nearest.append(min(angles))
                shortest.append(angles[0])
                sa_bands = np.array([float(v) for v in sa_vals[3:6]])
                if (sa_bands > 0).all() and (gains > 0).all():
                    bands.append(10 * np.log10((gains ** 2).sum(axis=0) / sa_bands ** 2))
                    bands_shortest.append(20 * np.log10(gains[0] / sa_bands))
            elif arrivals:
                engine_only += 1
            elif sa_dir is not None:
                sa_only += 1
            else:
                neither += 1
        blocked_n = both + engine_only + sa_only + neither
        row = dict(map=mapname, graph=graph.group(1) if graph else None, blocked=blocked_n, both=both,
                   engine_only=engine_only, steamaudio_only=sa_only, neither=neither,
                   nearest_median_deg=float(np.median(nearest)) if nearest else None,
                   nearest_p90_deg=float(np.percentile(nearest, 90)) if nearest else None,
                   shortest_median_deg=float(np.median(shortest)) if shortest else None,
                   band_db_median=[float(v) for v in np.median(bands, axis=0)] if bands else None,
                   band_db_spread=[float(v) for v in (np.percentile(bands, 90, axis=0) - np.percentile(bands, 10, axis=0))] if bands else None,
                   band_db_shortest_median=[float(v) for v in np.median(bands_shortest, axis=0)] if bands_shortest else None)
        report.append(row)
        results.add(f"[paths] {mapname}: graph", "INFO", row["graph"] or "no graph line")
        results.add(f"[paths] {mapname}: who finds a way round", "INFO",
                    "%d blocked pairs: both %d, engine only %d, Steam Audio only %d, neither %d"
                    % (blocked_n, both, engine_only, sa_only, neither))
        if nearest:
            results.add(f"[paths] {mapname}: arrival against Steam Audio's", "INFO",
                        "nearest engine path: median %.1f, 90th percentile %.1f degrees; shortest path: median %.1f degrees"
                        % (row["nearest_median_deg"], row["nearest_p90_deg"], row["shortest_median_deg"]))
        if bands:
            results.add(f"[paths] {mapname}: level against Steam Audio's, per band", "INFO",
                        "engine (paths' powers summed) minus Steam Audio, median (10th to 90th percentile spread): "
                        + ", ".join("%s %+.1f dB (%.1f)" % (name, m, w) for name, m, w in
                                    zip(("below 800 Hz", "800 Hz-8 kHz", "above 8 kHz"), row["band_db_median"], row["band_db_spread"]))
                        + "; shortest path alone %+.1f, %+.1f, %+.1f dB" % tuple(row["band_db_shortest_median"]))
    with open(os.path.join(work, "paths.json"), "w") as f:
        json.dump(report, f, indent=1)


def test_pathing(args, work, results, variant):
    print(f"pathing test ({variant})")
    spawns = spawn_points(args.basepath, OCCLUSION_MAP)
    if len(spawns) < 3:
        results.add(f"[{variant}] pathing setup", "FAIL", f"no spawn points found in {OCCLUSION_MAP}")
        return
    sx, sy, sz = spawns[0]
    listener = (sx, sy, sz + EYE_HEIGHT)
    far = spawns[2]
    cases = {
        "blocked": (far[0], far[1], far[2] + EYE_HEIGHT),     # several walls away, reachable round them
        "open": (sx + 384, sy, sz + EYE_HEIGHT),              # in plain view
    }
    home = os.path.join(work, f"pathing-{variant}")
    shutil.rmtree(home, ignore_errors=True)
    os.makedirs(home)
    found = {}
    # #237: the saved bakes hold the map's checksum. "stale" is a bake from
    # another build of the map (its checksum changed), "old" one from before
    # the field (version 1): both must be baked again, not loaded. A variant
    # with both Steam Audio's and the engine's pathing saves a bake of each.
    bake_glob = os.path.join(home, "baseq3", "spatial", os.path.splitext(os.path.basename(OCCLUSION_MAP))[0] + ".*")
    saved_sum, rebaked_sum = {}, {}
    for run in ("baked", "cached", "stale", "old"):
        if run in ("stale", "old"):
            bakes = sorted(p for p in glob.glob(bake_glob) if p.endswith((".graph", ".paths")))
            if not bakes:
                results.add(f"[{variant}] pathing: the saved bake ({run})", "FAIL", f"no bake matches {bake_glob}")
                return
            for bake in bakes:
                with open(bake, "r+b") as f:
                    data = bytearray(f.read())
                    at = 20 if bake.endswith(".graph") else 24     # pthHeader_t's / saPathHeader_t's levelChecksum
                    if run == "stale":
                        saved_sum[os.path.basename(bake)] = struct.unpack_from("<i", data, at)[0]
                        struct.pack_into("<i", data, at, saved_sum[os.path.basename(bake)] ^ 0x5a5a5a5a)
                    else:
                        rebaked_sum[os.path.basename(bake)] = struct.unpack_from("<i", data, at)[0]
                        struct.pack_into("<i", data, 4, 1)
                    f.seek(0)
                    f.write(data)
        cmds = [f"+s_pathingTest {POSITIONAL_SOUND} path-{run}-{name}.wav " + " ".join("%g" % v for v in listener + src)
                for name, src in cases.items()]
        out = run_engine(args, home, VARIANTS[variant] + ["+set", "s_occlusion", "1", "+set", "s_pathing", "1",
                                                          "+map", OCCLUSION_MAP] + cmds + ["+quit"])
        for occl, send, name, desc in re.findall(r"pathingtest: occlusion=([0-9.]+) loss=\S+ send=([0-9.]+) "
                                                 r"wrote path-" + run + r"-(\w+)\.wav \((.*)\)", out):
            found[(run, name)] = (float(occl), float(send), desc)
        if run == "baked":
            out_baked = out
        if len([k for k in found if k[0] == run]) != len(cases):
            results.add(f"[{variant}] pathing render ({run})", "FAIL", "missing output; engine log:\n" + out[-2000:])
            return

    resaved = {}
    for bake in sorted(p for p in glob.glob(bake_glob) if p.endswith((".graph", ".paths"))):
        with open(bake, "rb") as f:
            resaved[os.path.basename(bake)] = struct.unpack_from("<i", f.read(8), 4)[0]

    def ok(name, cond, detail):
        results.add(f"[{variant}] {name}", "PASS" if cond else "FAIL", detail)

    def levels(run, name):
        audio, _ = read_wav(os.path.join(home, "baseq3", f"path-{run}-{name}.wav"))
        seg = len(audio) // 3
        db = lambda x: 20 * np.log10(np.sqrt((x ** 2).mean()) + 1e-12)
        return db(audio[:seg]), db(audio[seg:2 * seg]), db(audio[2 * seg:]), audio

    ok("pathing: baked, then loaded from the saved bake",
       "baked in" in found[("baked", "blocked")][2] and "loaded in" in found[("cached", "blocked")][2],
       found[("baked", "blocked")][2].split("; ")[-1] + " / " + found[("cached", "blocked")][2].split("; ")[-1])
    ok("pathing: a bake for another build of the map is baked again, with the map's checksum (#237)",
       "baked in" in found[("stale", "blocked")][2] and saved_sum and rebaked_sum == saved_sum
       and 0 not in saved_sum.values(),
       found[("stale", "blocked")][2].split("; ")[-1] + "; " + ", ".join(
           "%s checksum %08x, after the rebake %08x" % (k, v & 0xffffffff, rebaked_sum.get(k, 0) & 0xffffffff)
           for k, v in sorted(saved_sum.items())))
    ok("pathing: a bake from before the map's checksum (version 1) is baked again",
       "baked in" in found[("old", "blocked")][2] and resaved and set(resaved.values()) == {2},
       found[("old", "blocked")][2].split("; ")[-1] + "; saved again as version "
       + ", ".join("%s %d" % kv for kv in sorted(resaved.items())))
    direct, both, path, a_baked = levels("baked", "blocked")
    ok("pathing: a blocked sound also comes round the walls", path > direct - 20.0 and both > direct + 0.5,
       "direct %.1f dB, with paths %.1f dB, paths alone %.1f dB" % (direct, both, path))
    o_direct, o_both, o_path, _ = levels("baked", "open")
    ok("pathing: a sound in plain view gets nothing extra", found[("baked", "open")][1] == 0.0 and o_path < -120.0,
       "send %.3f, paths alone %.1f dB" % (found[("baked", "open")][1], o_path))
    _, _, _, a_cached = levels("cached", "blocked")
    diff = float(np.abs(a_baked - a_cached).max())
    ok("pathing: the saved bake sounds the same as a fresh one", diff < 1e-3, "max sample difference %.5f" % diff)

    # #20: where the paths arrive from, and the paths as a point source.
    # s_pathingRender is a +set, applied before any command, so it gets its own run.
    m = re.search(r"pathingtest: arrival=\S+ azimuth=(\S+) elevation=\S+ spread=(\S+) pathgain=\S+ eq=\S+ clear=(\S+)\n"
                  r"pathingtest: occlusion=\S+ loss=\S+ send=\S+ wrote path-baked-blocked\.wav", out_baked)
    if not m:
        ok("pathing: arrival direction reported", False, "no arrival line for the blocked case")
        return
    azimuth, spread, clear = (float(v) for v in m.groups())
    ok("pathing: the paths arrive through open space", clear >= 64.0 and 0.0 < spread <= 1.0,
       "azimuth %.1f, spread %.3f, clear sight along the arrival %.0f units" % (azimuth, spread, clear))
    if variant in ENGINE_PATH_VARIANTS:
        return      # s_pathingRender chooses how Steam Audio plays its paths; the engine's go through the HRTF renderer
    cmd = f"+s_pathingTest {POSITIONAL_SOUND} path-source-blocked.wav " + " ".join("%g" % v for v in listener + cases["blocked"])
    out = run_engine(args, home, VARIANTS[variant] + ["+set", "s_occlusion", "1", "+set", "s_pathing", "1",
                                                      "+set", "s_pathingRender", "source", "+map", OCCLUSION_MAP, cmd, "+quit"])
    if "wrote path-source-blocked.wav" not in out:
        ok("pathing: render as a point source", False, "missing output; engine log:\n" + out[-2000:])
        return
    s_direct, _, s_path, _ = levels("source", "blocked")
    ok("pathing: as a point source, the paths keep their level", abs(s_path - path) <= 3.0 and abs(s_direct - direct) < 0.01,
       "paths alone %.1f dB (ambisonic %.1f dB)" % (s_path, path))


def test_pathing_demo(args, work, results, variant):
    """#237: a demo loads its map as a client of another server would
    (clientload), and its bake must hold the map's checksum all the same:
    the engine's graph baked while the demo plays is then loaded, not baked
    again, by a local game on the same map."""
    print(f"pathing bake from a demo ({variant})")
    home = os.path.join(work, f"pathing-demo-{variant}")
    shutil.rmtree(home, ignore_errors=True)
    os.makedirs(home)
    name = f"[{variant}] pathing: a demo's bake holds the map's checksum, and a local game loads it"
    out = run_engine(args, home, VARIANTS[variant] + ["+set", "s_pathing", "1", "+set", "timedemo", "1"]
                     + exec_script(home, "demoend", ['set nextdemo "quit"']) + ["+demo", DEMO])
    bakes = glob.glob(os.path.join(home, "baseq3", "spatial", "*.graph"))
    if len(bakes) != 1:
        results.add(name, "FAIL", f"expected one graph from the demo, found {bakes}; engine log:\n" + out[-2000:])
        return
    with open(bakes[0], "rb") as f:
        saved = struct.unpack_from("<i", f.read(24), 20)[0]
    mapname = os.path.splitext(os.path.basename(bakes[0]))[0]
    out = run_engine(args, home, VARIANTS[variant] + [
        "+set", "s_pathing", "1", "+map", mapname,
        "+s_pathingTest", POSITIONAL_SOUND, "path-demo.wav", "0", "0", "0", "64", "0", "0", "+quit"])
    m = re.search(r"wrote path-demo\.wav \((.*)\)", out)
    desc = m.group(1).split("; ")[-1] if m else "no pathing test line"
    results.add(name, "PASS" if m and "loaded in" in desc and saved != 0 else "FAIL",
                "%s: the demo's bake has checksum %08x; the local game: %s" % (mapname, saved & 0xffffffff, desc))


CAPTURE_FPS = 50                        # cl_aviFrameRate of the demo captures
CAPTURE_CLOCK_MARKER = "capture-clock: the live pass ends"


def test_pathing_capture_clock(args, work, results, variant):
    """#318: the movers' fade steps by the game's clock, and must take its
    first step under a capture from the capture's own: none. A capture of a
    demo started straight away has no live frame before it, so the demo
    test can't tell; here the demo plays first (timedemo, as live play
    would) and then again under capture in the same engine, so the fade's
    clock was set by live play when the capture starts. Its steps under
    the capture must then add up to the capture's frames after the first,
    whatever the time between. The retail demo's map (q3dm6) has no door,
    so its sound doesn't change with the fade: s_info reports the fade's
    clock instead."""
    print(f"pathing: the movers' clock in a capture after play ({variant})")
    home = os.path.join(work, f"pathing-capture-clock-{variant}")
    shutil.rmtree(home, ignore_errors=True)
    os.makedirs(home)
    name = f"[{variant}] pathing: a capture after play steps the movers' fade by its own clock from its first frame"
    out = run_engine(args, home, VARIANTS[variant] + [
        "+set", "cl_aviFrameRate", str(CAPTURE_FPS), "+set", "cl_aviMotionJpeg", "1",
    ] + exec_script(home, "twice", [
        'set finish "s_info; quit"',
        'set second "s_info; echo %s; set timedemo 0; set nextdemo vstr finish; demo %s; video"' % (CAPTURE_CLOCK_MARKER, DEMO),
        'set nextdemo "vstr second"',
        "set timedemo 1",
    ]) + ["+demo", DEMO])
    # the live pass must have stepped the fade (its bake is sliced): else
    # the clock was never set, and the check below would hold regardless
    live, _, out = out.rpartition(CAPTURE_CLOCK_MARKER)
    calls = re.findall(r"pathing: movers \(#277\):.*?; (\d+) calls", live)
    if not calls or int(calls[-1]) == 0:
        results.add(name, "FAIL", "the live pass never stepped the movers' fade (its graph not ready?): "
                    + (f"{calls[-1]} calls" if calls else "no movers line in its s_info"))
        return
    m = re.search(r"pathing: the movers' fade in the last capture: (\d+) steps, ([\d.]+) s", out)
    if not m:
        results.add(name, "FAIL", "no movers' fade line in s_info; engine log:\n" + out[-2000:])
        return
    steps, seconds = int(m[1]), float(m[2])
    expect = (steps - 1) / CAPTURE_FPS
    results.add(name, "PASS" if steps > 1 and abs(seconds - expect) < 0.5 / CAPTURE_FPS else "FAIL",
                f"{steps} steps, {seconds:.3f} s in all (the frames after the first: {expect:.3f} s)")


def frames(x, size, hop):
    """Overlapping windows of a 1-D signal -> [count, size]."""
    count = 1 + (len(x) - size) // hop
    idx = np.arange(size)[None, :] + hop * np.arange(count)[:, None]
    return x[idx]


def itd_track(audio, rate):
    """ITD per window in microseconds, positive when the right ear leads.

    GCC-PHAT below ITD_MAX_FREQ over Hann windows, with parabolic
    interpolation of the correlation peak within +-ITD_MAX_LAG.
    """
    size, hop = int(ITD_WINDOW * rate), int(TRACK_HOP * rate)
    nfft = 1 << (2 * size - 1).bit_length()
    win = np.hanning(size)
    xl = np.fft.rfft(frames(audio[:, 0], size, hop) * win, nfft)
    xr = np.fft.rfft(frames(audio[:, 1], size, hop) * win, nfft)
    cross = xl * np.conj(xr)
    cross /= np.abs(cross) + 1e-20
    cross[:, np.fft.rfftfreq(nfft, 1 / rate) > ITD_MAX_FREQ] = 0
    cc = np.fft.irfft(cross, nfft)
    lag = int(np.ceil(ITD_MAX_LAG * rate))
    cc = np.concatenate([cc[:, -lag:], cc[:, :lag + 1]], axis=1)      # lags -lag..+lag
    k = np.clip(np.argmax(cc, axis=1), 1, 2 * lag - 1)
    rows = np.arange(len(k))
    y0, y1, y2 = cc[rows, k - 1], cc[rows, k], cc[rows, k + 1]
    den = y0 - 2 * y1 + y2
    delta = np.where(np.abs(den) > 1e-12, 0.5 * (y0 - y2) / np.where(den == 0, 1, den), 0.0)
    # half a sample either way for a true peak; a peak at the edge of the
    # lag range (k clipped above) otherwise gives arbitrary offsets
    delta = np.clip(delta, -0.5, 0.5)
    # a positive lag means the left ear's signal comes later
    return (k - lag + delta) / rate * 1e6


def ild_track(audio, rate):
    """ILD per window in dB, the mean over ERB bands; positive when the right ear is louder."""
    size, hop = int(ITD_WINDOW * rate), int(TRACK_HOP * rate)
    nfft = 1 << (2 * size - 1).bit_length()
    win = np.hanning(size)
    pl = np.abs(np.fft.rfft(frames(audio[:, 0], size, hop) * win, nfft)) ** 2
    pr = np.abs(np.fft.rfft(frames(audio[:, 1], size, hop) * win, nfft)) ** 2
    freq = np.fft.rfftfreq(nfft, 1 / rate)
    edges = erb_bands(*ILD_BAND_RANGE)
    ilds = []
    for lo, hi in zip(edges[:-1], edges[1:]):
        sel = (freq >= lo) & (freq < hi)
        if sel.any():
            ilds.append(10 * np.log10((pr[:, sel].sum(axis=1) + 1e-20) / (pl[:, sel].sum(axis=1) + 1e-20)))
    return np.mean(ilds, axis=0)


def level_track(audio, rate):
    """Level per window in dB, the power of both ears together."""
    size, hop = int(ITD_WINDOW * rate), int(TRACK_HOP * rate)
    win = np.hanning(size)
    power = sum(((frames(audio[:, ch], size, hop) * win) ** 2).sum(axis=1) for ch in range(2))
    return 10 * np.log10(power + 1e-20)


def smooth_track(y, hop):
    """Whittaker smoother (the discrete smoothing spline): minimises
    |y - z|^2 + lam |D2 z|^2, with lam set for a half-power cutoff at
    TRACK_SMOOTH_HZ. Banded Cholesky, so long tracks stay cheap."""
    n = len(y)
    if n < 5:
        return y.copy()
    w = 2 * np.pi * TRACK_SMOOTH_HZ * hop
    lam = 1.0 / (2 - 2 * np.cos(w)) ** 2
    d0 = np.full(n, 6.0)
    d0[[0, -1]], d0[[1, -2]] = 1.0, 5.0
    d1 = np.full(n - 1, -4.0)
    d1[[0, -1]] = -2.0
    a, b, c = 1 + lam * d0, lam * d1, lam * np.ones(n - 2)
    l0, l1, l2 = np.zeros(n), np.zeros(n - 1), np.zeros(n - 2)
    for i in range(n):
        s = a[i] - (l1[i - 1] ** 2 if i >= 1 else 0.0) - (l2[i - 2] ** 2 if i >= 2 else 0.0)
        l0[i] = np.sqrt(s)
        if i < n - 1:
            l1[i] = (b[i] - (l2[i - 1] * l1[i - 1] if i >= 1 else 0.0)) / l0[i]
        if i < n - 2:
            l2[i] = c[i] / l0[i]
    z = np.zeros(n)
    for i in range(n):
        z[i] = (y[i] - (l1[i - 1] * z[i - 1] if i >= 1 else 0.0) - (l2[i - 2] * z[i - 2] if i >= 2 else 0.0)) / l0[i]
    x = np.zeros(n)
    for i in range(n - 1, -1, -1):
        x[i] = (z[i] - (l1[i] * x[i + 1] if i < n - 1 else 0.0) - (l2[i] * x[i + 2] if i < n - 2 else 0.0)) / l0[i]
    return x


def boundary_flux_db(audio, rate, block=MIX_BLOCK):
    """Spectral flux across mix block boundaries relative to across block
    middles, in dB, both ears. 0 dB: the boundaries add no spectral change."""
    n = block // 2
    win = np.hanning(n)

    def flux(points):
        total = []
        for ch in range(2):
            x = audio[:, ch]
            a = np.abs(np.fft.rfft(np.stack([x[p - n:p] for p in points]) * win, axis=1))
            b = np.abs(np.fft.rfft(np.stack([x[p:p + n] for p in points]) * win, axis=1))
            total.append(((b - a) ** 2).sum(axis=1) / ((a ** 2 + b ** 2).sum(axis=1) + 1e-20))
        return np.mean(total)

    edges = np.arange(block, len(audio) - block, block)
    return 10 * np.log10(flux(edges) / flux(edges + block // 2))


def track_stats(track, hop):
    """Largest step between windows, and the RMS and per-window deviation
    from the smoothed track; the first and last 25 ms are left out."""
    trim = int(round(0.025 / hop))
    t = track[trim:-trim] if len(track) > 2 * trim + 5 else track
    dev = t - smooth_track(t, hop)
    return float(np.abs(np.diff(t)).max()), float(np.sqrt((dev ** 2).mean())), dev


def track_step(track, hop, span):
    """The largest change between the mean of a track over span seconds before
    a point and over span seconds after it: a step shows at its full size,
    while the window-to-window noise of the estimate averages down."""
    k = max(1, int(round(span / hop)))
    c = np.concatenate([[0.0], np.cumsum(track)])
    i = np.arange(k, len(track) - k + 1)
    return float(np.abs((c[i + k] - 2 * c[i] + c[i - k]) / k).max())


def track_lag(track, reference, hop):
    """Seconds by which track lags reference (positive: later), from the peak
    of their cross-correlation within MOTION_LAG_RANGE, parabolically
    interpolated."""
    n = min(len(track), len(reference))
    a, b = track[:n] - track[:n].mean(), reference[:n] - reference[:n].mean()
    k = int(round(MOTION_LAG_RANGE / hop))
    lags = np.arange(-k, k + 1)
    cc = np.array([np.dot(a[max(0, l):n + min(0, l)], b[max(0, -l):n - max(0, l)]) for l in lags])
    i = int(np.clip(np.argmax(cc), 1, len(cc) - 2))
    den = cc[i - 1] - 2 * cc[i] + cc[i + 1]
    d = 0.5 * (cc[i - 1] - cc[i + 1]) / den if abs(den) > 1e-12 else 0.0
    return (lags[i] + float(np.clip(d, -0.5, 0.5))) * hop


def test_motion(args, work, results, variant):
    print(f"motion test ({variant})")
    home = os.path.join(work, f"motion-{variant}")
    shutil.rmtree(home, ignore_errors=True)
    os.makedirs(home)
    # (interpolation, glide, mode, rate, updates per second, schedule); bilinear keeps
    # little ITD, so the glides are compared with nearest only. The engine's own
    # renderers have no interpolation choice: their name in its place.
    own = variant in OWN_RENDERERS
    interps = (OWN_RENDERERS[variant][0],) if own else MOTION_INTERPOLATIONS
    renders = [(interp, glide, mode, rate, hz, sched) for interp in interps
               for glide in (MOTION_GLIDES if own or interp == "nearest" else (1,))
               for mode, rate in MOTION_RUNS for hz in MOTION_UPDATE_HZ for sched in MOTION_SCHEDULES]
    name = lambda r: "sweep-%s-g%d-%s-%g-%g-%s" % r
    first = renders[0]
    sweeps = [(name(r), r) for r in renders] + [(name(first) + "-repeat", first)]
    cmds = [line for stem, r in sweeps for line in (
        f"set s_hrtfInterpolation {'nearest' if own else r[0]}", f"set s_spatialGlide {r[1]}",
        f"s_spatialSweepTest {stem}.wav {r[2]} {r[3]} {r[4]} {DEVICE_FRAMES} {r[5]}")]
    out = run_engine(args, home, VARIANTS[variant] + ["+set", "s_occlusion", "0"]
                     + exec_script(home, "motion", cmds) + ["+quit"])
    used = {stem: (interp, int(glide)) for stem, glide, interp in
            re.findall(r"sweeptest: wrote (\S+)\.wav \(.*, glide (\d), .*, (\w+) (?:interpolation|renderer)\)", out)}
    if any(used.get(stem) != (r[0], r[1]) for stem, r in sweeps):
        results.add(f"[{variant}] motion render", "FAIL",
                    "missing output, or the wrong interpolation or glide; engine log:\n" + out[-2000:])
        return
    wav = lambda stem: os.path.join(home, "baseq3", stem + ".wav")
    same = md5(wav(name(first))) == md5(wav(name(first) + "-repeat"))
    results.add(f"[{variant}] motion: the same arguments render the same file", "PASS" if same else "FAIL", "")

    report, tracks = [], {}
    for r in renders:
        audio, rate = read_wav(wav(name(r)))
        itd = itd_track(audio, rate)
        tracks[r] = itd
        # how far the ITD swings: about 700-800 us for a source at the side of a head
        itd_peak = float(np.percentile(np.abs(itd), 95))
        itd_step, itd_rms, itd_dev = track_stats(itd, TRACK_HOP)
        ild_step, ild_rms, _ = track_stats(ild_track(audio, rate), TRACK_HOP)
        share = float((np.abs(itd_dev) > ITD_DEVIATION_US).mean())
        flux = boundary_flux_db(audio, rate)
        # the glide's delay: the ITD track's lag against glide 0's for the same sweep
        base = (r[0], 0) + r[2:]
        lag = track_lag(itd, tracks[base], TRACK_HOP) * 1e3 if r[1] != 0 and base in tracks else None
        unit = "deg/s" if r[2] == "yaw" else "u/s"
        results.add(f"[{variant}] motion {r[0]}, glide {r[1]}: {r[2]} {r[3]} {unit}, {r[4]} updates/s, {r[5]}", "INFO",
                    "ITD 95th percentile %.0f us, max step %.0f us, RMS deviation %.1f us, %.0f%% of windows > %.0f us; "
                    "ILD max step %.2f dB, RMS deviation %.2f dB; block-boundary flux %+.2f dB%s"
                    % (itd_peak, itd_step, itd_rms, 100 * share, ITD_DEVIATION_US, ild_step, ild_rms, flux,
                       "" if lag is None else "; lag behind glide 0 %+.1f ms" % lag))
        report.append(dict(interpolation=r[0], glide=r[1], mode=r[2], rate=r[3], update_hz=r[4], schedule=r[5],
                           lag_behind_glide0_ms=lag, itd_p95_us=itd_peak, itd_max_step_us=itd_step,
                           itd_rms_dev_us=itd_rms, itd_share_over=share, ild_max_step_db=ild_step,
                           ild_rms_dev_db=ild_rms, boundary_flux_db=flux))
    with open(os.path.join(work, f"motion-{variant}.json"), "w") as f:
        json.dump(report, f, indent=1)


# the distance cues (#15): air absorption and one-shot Doppler
UNITS_PER_METRE = 32.0                     # SND_UNITS_PER_METRE (snd_acoustics.h)
SPEED_OF_SOUND = 340.0                     # SND_SPEED_OF_SOUND, m/s
AIR_DISTANCES = (500, 1000)                # units; the game's distance law reaches silence at 1,330
AIR_BANDS = ((707, 1414), (1414, 2828), (2828, 5657), (5657, 10000))   # Hz: octaves at 1, 2 and 4 kHz, then to 10 kHz
AIR_TOLERANCE_DB = 0.5                     # each band's loss against ISO 9613-1's on the same render; the filters are within 0.42 dB of it to 11 kHz at 32 m (tools/audio/air.py)
DOPPLER_RUNS = ((320, 125, "frame"), (320, 125, "device"), (320, 60, "frame"), (1000, 125, "frame"))  # pass: u/s, updates/s, schedule
DOPPLER_WINDOW = 512                       # frames per window of the delay track
DOPPLER_HOP = 256
DOPPLER_SEARCH = 32                        # frames searched round the predicted delay
DOPPLER_MAX_FREQ = 8000.0                  # GCC-PHAT band of the delay track
DOPPLER_SLOPE = 0.05                       # seconds over which the pitch is taken from the delay track
DOPPLER_TRIM = 0.1                         # seconds left out at each end
DOPPLER_GLIDE = 0.025                      # SP_DOPPLER_GLIDE (snd_sp_local.h): the engine glides the speed over it
DOPPLER_MAX_LAG = 0.05                     # seconds searched for the pitch's lag, past the glide
DOPPLER_CENTS = 1.0                        # RMS pitch error against the pass's, glided and behind by the lag, cents
DOPPLER_LAG_MS = 40.0                      # the most that lag may be: the speed comes from the last two updates and reaches blocks mixed ahead
NEAR_DISTANCES = (8, 16)                   # units (0.25 and 0.5 m): s_nearField's shelves against the sphere's (#13)
NEAR_FAR = 64                              # units (2 m): past the set's distance, where nothing may change
NEAR_BANDS = tuple(f * 2 ** -0.5 for f in (250, 500, 1000, 2000, 4000, 8000))   # lower edges of octaves
NEAR_TOLERANCE_DB = 0.5                    # each ear's change per octave against the shelf's, weighted by the render
NEAR_PASS = (320, 125, "frame", 10)        # s_spatialSweepTest's pass, 10 units (0.31 m) from the listener: u/s, updates/s, schedule, offset
NEAR_CROSSING = 0.03                       # s each side of a crossing of the set's distance, where the ILD's steps are taken
NEAR_STEP_DB = 0.25                        # the largest ILD step there, on against off
NEAR_WIDE_RADIUS = 192                     # units (s_ambientRadius's map speakers): the same pass with a source this size...
NEAR_WIDE_DB = 0.5                         # ...keeps the ILD from 100 to 500 Hz at closest approach within this of off's
NEAR_BOOST = 3.0                           # s_nearFieldMaxBoost under SADIE II's 6.3 dB, so it bites
NF_TEST_MODES = ("toggle", "on", "off", "mix", "near", "far")   # s_nearFieldTest's renders (#163)
NF_TEST_SWITCH = 0.5                       # s between toggle's switches of s_nearField
NF_TEST_CROSSINGS = (0.345, 1.655)         # s: mix's near voice crosses 1.2 m (38.4 units, from 8 to 96 units in 1 s)
NF_TEST_SKIP = 0.05                        # s: the sines' onset, and after a switch before a half second is compared
NF_TEST_HF = 2000.0                        # Hz: a step shows above this; the sines (250, 700 Hz) and their glides don't
NF_TEST_HF_DB = -60.0                      # energy above it in any 10 ms window, re the render's power, at most
NF_TEST_RESIDUAL_DB = -60.0                # a render against the one it must equal, re that one's power, at most
DOPPLER_VARIANT = "spatial"                # stereo panning: an HRTF's delays between the ears change with direction, which the delay track would take for Doppler


def delay_track(dop, ref, rate):
    """How far dop is delayed against ref, in frames, at the centres of
    windows DOPPLER_HOP apart: dop(t) = ref(t - delay). Tracked from 0 at
    the start: each window of ref is read along the delay predicted from the
    last ones (so the window's own change of pitch doesn't smear it), and
    GCC-PHAT below DOPPLER_MAX_FREQ gives what is left, parabolically
    interpolated."""
    w, hop, search = DOPPLER_WINDOW, DOPPLER_HOP, DOPPLER_SEARCH
    nfft = 4 * w
    win = np.hanning(w)
    high = np.fft.rfftfreq(nfft, 1 / rate) > DOPPLER_MAX_FREQ
    offs = np.arange(w) - w / 2
    grid = np.arange(len(ref))
    centres, delays = [], []
    d, slope = 0.0, 0.0
    for start in range(0, len(dop) - w, hop):
        pos = start + np.arange(w) - (d + slope * offs)
        if pos[0] < 0 or pos[-1] > len(ref) - 1:
            break
        b = np.interp(pos, grid, ref)
        x = np.fft.rfft(dop[start:start + w] * win, nfft) * np.conj(np.fft.rfft(b * win, nfft))
        x /= np.abs(x) + 1e-20
        x[high] = 0
        cc = np.fft.irfft(x, nfft)
        cc = np.concatenate([cc[-search:], cc[:search + 1]])
        k = int(np.clip(np.argmax(cc), 1, 2 * search - 1))
        den = cc[k - 1] - 2 * cc[k] + cc[k + 1]
        r = k - search + (float(np.clip(0.5 * (cc[k - 1] - cc[k + 1]) / den, -0.5, 0.5)) if abs(den) > 1e-12 else 0.0)
        centres.append(start + w / 2)
        delays.append(d + r)
        if len(delays) >= 3:
            slope = (delays[-1] - delays[-3]) / (2 * hop)
        d = delays[-1] + slope * hop
    return np.array(centres), np.array(delays)


def band_ild_db(audio, rate, t, lo=100.0, hi=500.0, half=0.02):
    """right over left, dB, from lo to hi Hz, over t +- half seconds"""
    a = audio[int((t - half) * rate):int((t + half) * rate)] * np.hanning(int(2 * half * rate))[:, None]
    p = np.abs(np.fft.rfft(a, axis=0)) ** 2
    f = np.fft.rfftfreq(len(a), 1 / rate)
    sel = (f >= lo) & (f < hi)
    return 10 * np.log10(p[sel, 1].sum() / p[sel, 0].sum())


def check_near_field(args, ok, wav):
    """s_nearField (#13): s_spatialTest's placements at NEAR_DISTANCES with it
    on against off. Each ear's change per octave must be the rigid sphere's
    shelf for that distance and the ear's angle (tools/audio/nearfield.py),
    weighted by the render's spectrum; and past the set's distance nothing
    may change."""
    far = float(hrtf_tables.read(args.hrtf_data)[1]["NFRD"][-1])
    names = list(PLACEMENT_DIRS)
    worst, rows = 0.0, []
    for d in NEAR_DISTANCES:
        off, rate = read_wav(wav(f"near0-{d}"))
        on, _ = read_wav(wav(f"near1-{d}"))
        seg = len(off) // len(names)
        f = np.fft.rfftfreq(seg, 1 / rate)
        r = d / UNITS_PER_METRE
        for k, name in enumerate(names):
            v = np.array(PLACEMENT_DIRS[name], float)
            v /= np.linalg.norm(v)
            per_ear = []
            for ear, side in ((0, v[1]), (1, -v[1])):
                theta = math.degrees(math.acos(max(-1.0, min(1.0, side))))
                shelf = 10 ** (nearfield.shelf_db(*nearfield.fit(r, far, theta), np.maximum(f, 1.0)) / 10)
                p0 = np.abs(np.fft.rfft(off[k * seg:(k + 1) * seg, ear])) ** 2
                p1 = np.abs(np.fft.rfft(on[k * seg:(k + 1) * seg, ear])) ** 2
                bands = []
                for lo in NEAR_BANDS:
                    sel = (f >= lo) & (f < 2 * lo)
                    got = 10 * np.log10(p1[sel].sum() / p0[sel].sum())
                    want = 10 * np.log10((p0[sel] * shelf[sel]).sum() / p0[sel].sum())
                    worst = max(worst, abs(got - want))
                    bands.append((got, want))
                per_ear.append(bands)
            if name == "left":
                rows.append("%.2f m, left: left ear %s; right ear %s" % (r, *(", ".join("%+.1f (%+.1f)" % per_ear[e][b] for b in (0, 2, 4))
                                                                           for e in (0, 1))))
    ok("near field: each ear changes by the rigid sphere's shelf for its distance and angle", worst <= NEAR_TOLERANCE_DB,
       "largest difference %.2f dB over %d placements, octaves 250 Hz to 8 kHz (at most %.1f); measured (sphere) at 250 Hz, 1 kHz, 4 kHz: %s"
       % (worst, len(names), NEAR_TOLERANCE_DB, "; ".join(rows)))
    ok("near field: past the set's distance (%g m) nothing changes" % far, md5(wav(f"near0-{NEAR_FAR}")) == md5(wav(f"near1-{NEAR_FAR}")),
       "%d units (%.1f m)" % (NEAR_FAR, NEAR_FAR / UNITS_PER_METRE))
    # s_nearFieldMaxBoost below the set's largest gain: the gains are held at it
    off, rate = read_wav(wav(f"near0-{NEAR_DISTANCES[0]}"))
    capped, _ = read_wav(wav(f"nearboost-{NEAR_DISTANCES[0]}"))
    seg = len(off) // len(names)
    f = np.fft.rfftfreq(seg, 1 / rate)
    r = NEAR_DISTANCES[0] / UNITS_PER_METRE
    worst = 0.0
    for k, name in enumerate(names):
        v = np.array(PLACEMENT_DIRS[name], float)
        v /= np.linalg.norm(v)
        for ear, side in ((0, v[1]), (1, -v[1])):
            lo, hi, corner = nearfield.fit(r, far, math.degrees(math.acos(max(-1.0, min(1.0, side)))))
            shelf = 10 ** (nearfield.shelf_db(min(lo, NEAR_BOOST), min(hi, NEAR_BOOST), corner, np.maximum(f, 1.0)) / 10)
            p0 = np.abs(np.fft.rfft(off[k * seg:(k + 1) * seg, ear])) ** 2
            p1 = np.abs(np.fft.rfft(capped[k * seg:(k + 1) * seg, ear])) ** 2
            for b in NEAR_BANDS:
                sel = (f >= b) & (f < 2 * b)
                worst = max(worst, abs(10 * np.log10(p1[sel].sum() / p0[sel].sum()) - 10 * np.log10((p0[sel] * shelf[sel]).sum() / p0[sel].sum())))
    ok("near field: s_nearFieldMaxBoost %g holds each ear's gain at it" % NEAR_BOOST, worst <= NEAR_TOLERANCE_DB,
       "largest difference %.2f dB from the shelves held at %g dB, at %.2f m (at most %.1f)" % (worst, NEAR_BOOST, r, NEAR_TOLERANCE_DB))

    # a pass 10 units away crosses the set's distance into the shelves and out
    # again: around each crossing (from the speed and the offset) no new step
    speed, _, _, offset = NEAR_PASS
    reach = far * UNITS_PER_METRE
    times = [(640.0 + sign * math.sqrt(reach ** 2 - offset ** 2)) / speed for sign in (-1, 1)]
    steps = {}
    for on in (0, 1):
        audio, rate = read_wav(wav(f"nearpass{on}"))
        ild = ild_track(audio, rate)
        centres = (np.arange(len(ild)) * int(TRACK_HOP * rate) + int(ITD_WINDOW * rate) / 2) / rate
        steps[on] = []
        for t in times:
            sel = np.where(np.abs(centres - t) <= NEAR_CROSSING)[0]
            steps[on].append(float(np.abs(np.diff(ild[sel])).max()))
    ok("near field: a pass %g units away gains no step where it crosses %g m" % (offset, far),
       all(a <= b + NEAR_STEP_DB for a, b in zip(steps[1], steps[0])),
       "largest ILD step within %.0f ms of each crossing (%.3f, %.3f s): %s dB, off %s (at most %.2f more)"
       % (NEAR_CROSSING * 1000, times[0], times[1], " / ".join("%.2f" % x for x in steps[1]), " / ".join("%.2f" % x for x in steps[0]), NEAR_STEP_DB))

    # the same pass with a source NEAR_WIDE_RADIUS across: all round the
    # listener at closest approach, so it keeps no point source's shelf
    mid = 640.0 / speed
    wide = {on: band_ild_db(read_wav(wav(f"nearwide{on}"))[0], rate, mid) for on in (0, 1)}
    ok("near field: a source %g units across, all round the listener, keeps off's ILD" % NEAR_WIDE_RADIUS,
       abs(wide[1] - wide[0]) <= NEAR_WIDE_DB,
       "100-500 Hz ILD at closest approach %+.1f dB, off %+.1f (within %.1f)" % (wide[1], wide[0], NEAR_WIDE_DB))


def hf_windows_db(audio, rate, window=0.01):
    """Each 10 ms window's power above NF_TEST_HF, both ears, in dB re the
    whole render's power; and the windows' centres in seconds."""
    n = int(window * rate)
    win = np.hanning(n)
    hi = np.fft.rfftfreq(n, 1 / rate) >= NF_TEST_HF
    ref = np.mean(audio ** 2) + 1e-20
    starts = np.arange(0, len(audio) - n, n // 2)
    db = []
    for s in starts:
        spec = np.fft.rfft(audio[s:s + n] * win[:, None], axis=0)
        db.append(10 * np.log10(2 * (np.abs(spec[hi]) ** 2).sum() / n / (win ** 2).sum() / 2 / ref + 1e-30))
    return (starts + n / 2) / rate, np.array(db)


def residual_db(a, b):
    """a against b, in dB re b's power"""
    return 10 * np.log10(np.mean((a - b) ** 2) / (np.mean(b ** 2) + 1e-20) + 1e-30)


def check_near_field_cases(ok, wav):
    """s_nearFieldTest (#163): s_nearField switched while a voice is near, and
    a near and a far voice in one mix. Sines, so a step shows as energy above
    NF_TEST_HF. The switches bring none, and each half second after one ends
    as the render held at that setting does: nothing is left in a filter.
    The mix is the near and the far voice's renders summed, while the near
    one crosses the set's distance, and the crossings bring no step."""
    r = {m: read_wav(wav(f"nf-{m}")) for m in NF_TEST_MODES}
    rate = r["toggle"][1]
    a = {m: r[m][0] for m in NF_TEST_MODES}

    def worst_hf(audio, near_times):
        t, db = hf_windows_db(audio, rate)
        keep = t >= NF_TEST_SKIP
        at = [float(db[keep & (np.abs(t - x) <= 0.05)].max()) for x in near_times]
        return float(db[keep].max()), at

    switches = [NF_TEST_SWITCH * k for k in (1, 2, 3)]
    hf, at = worst_hf(a["toggle"], switches)
    steady = max(worst_hf(a[m], switches)[0] for m in ("on", "off"))
    ok("near field: switching s_nearField while a voice is near brings no step", hf <= NF_TEST_HF_DB,
       "energy above %g Hz in any 10 ms window %.1f dB (at most %.0f); within 50 ms of the switches at %s s: %s dB; held on or off: %.1f dB"
       % (NF_TEST_HF, hf, NF_TEST_HF_DB, ", ".join("%g" % x for x in switches), ", ".join("%.1f" % x for x in at), steady))
    worst, rows = -999.0, []
    for k in range(4):
        held = "on" if k % 2 == 0 else "off"
        lo, hi = int((k * NF_TEST_SWITCH + NF_TEST_SKIP) * rate), int((k + 1) * NF_TEST_SWITCH * rate)
        d = residual_db(a["toggle"][lo:hi], a[held][lo:hi])
        worst = max(worst, d)
        rows.append("%g-%g s (%s) %.1f dB" % (k * NF_TEST_SWITCH + NF_TEST_SKIP, (k + 1) * NF_TEST_SWITCH, held, d))
    ok("near field: after each switch the voice plays as with s_nearField held there", worst <= NF_TEST_RESIDUAL_DB,
       "each half second, from %g s after its switch, against the render held on or off: %s (at most %.0f)"
       % (NF_TEST_SKIP, "; ".join(rows), NF_TEST_RESIDUAL_DB))
    ok("near field: switching it on changes the near voice", residual_db(a["off"], a["on"]) > -20.0,
       "held off against held on: %.1f dB" % residual_db(a["off"], a["on"]))

    lo = int(NF_TEST_SKIP * rate)
    d = residual_db(a["mix"][lo:], (a["near"] + a["far"])[lo:])
    ok("near field: a near and a far voice in one mix are their renders summed", d <= NF_TEST_RESIDUAL_DB,
       "the mix against the near voice's and the far voice's renders, each alone, summed: %.1f dB (at most %.0f)" % (d, NF_TEST_RESIDUAL_DB))
    hf, at = worst_hf(a["mix"], NF_TEST_CROSSINGS)
    ok("near field: in the mix, the near voice crosses the set's distance with no step", hf <= NF_TEST_HF_DB,
       "energy above %g Hz in any 10 ms window %.1f dB (at most %.0f); within 50 ms of the crossings at %s s: %s dB"
       % (NF_TEST_HF, hf, NF_TEST_HF_DB, ", ".join("%g" % x for x in NF_TEST_CROSSINGS), ", ".join("%.1f" % x for x in at)))


def check_near_field_without(args, work, ok, variant):
    """Tables cooked before #13, without the shelves: with s_nearField 1 the
    renderer says it has no near field, and renders as with it off."""
    home = os.path.join(work, f"distance-{variant}-without")
    shutil.rmtree(home, ignore_errors=True)
    os.makedirs(home)
    rate, chunks = hrtf_tables.read(args.hrtf_data)
    for c in ("NFRD", "NFTH", "NFLD"):
        chunks.pop(c, None)
    tables = os.path.join(home, "no-near-field.hrtf")
    hrtf_tables.write(tables, rate, chunks)
    d = NEAR_DISTANCES[0]
    out = run_engine(args, home, VARIANTS[variant] + ["+set", "s_hrtfData", tables, "+set", "s_occlusion", "0"] + exec_script(home, "without", [
        f"set s_nearField {on}\ns_spatialTest {POSITIONAL_SOUND} without{on}.wav {d}" for on in (0, 1)]) + ["+quit"])
    files = [os.path.join(home, "baseq3", f"without{on}.wav") for on in (0, 1)]
    said = "no near field (s_nearField): no near-field shelves" in out
    ok("near field: tables without the shelves say so, and render as off", said and all(map(os.path.exists, files)) and md5(files[0]) == md5(files[1]),
       "the renderer's line %s; the renders %s" % ("printed" if said else "MISSING",
                                                 "match" if all(map(os.path.exists, files)) and md5(files[0]) == md5(files[1]) else "differ or are missing"))

    # shelves whose angles run the wrong way (#163): NF_Locate needs them ascending
    rate, chunks = hrtf_tables.read(args.hrtf_data)
    chunks["NFTH"] = chunks["NFTH"][::-1].copy()
    backwards = os.path.join(home, "angles-descending.hrtf")
    hrtf_tables.write(backwards, rate, chunks)
    out = run_engine(args, home, VARIANTS[variant] + ["+set", "s_hrtfData", backwards, "+set", "s_nearField", "1"] + ["+quit"])
    said = "no near field (s_nearField): near-field angles not ascending" in out
    ok("near field: shelves with descending angles are refused", said,
       "the renderer's line %s" % ("printed" if said else "MISSING; engine log:\n" + out[-1500:]))


def test_distance(args, work, results, variant):
    """The distance cues of #15: air absorption's loss per band against ISO
    9613-1, and one-shot Doppler's pitch through a pass against 1 - v/c."""
    print(f"distance test ({variant})")
    home = os.path.join(work, f"distance-{variant}")
    shutil.rmtree(home, ignore_errors=True)
    os.makedirs(home)
    sweep = lambda on, r: "dop%d-%g-%g-%s" % ((on,) + r)
    runs = DOPPLER_RUNS if variant == DOPPLER_VARIANT else ()
    cmds = []
    for on in (0, 1):
        cmds += [f"set s_airAbsorption {on}"] + [f"s_spatialTest {POSITIONAL_SOUND} air{on}-{d}.wav {d}" for d in AIR_DISTANCES]
    cmds.append("set s_airAbsorption 0")
    for on in (0, 1) if runs else ():
        cmds += [f"set s_dopplerOneShot {on}"] + [f"s_spatialSweepTest {sweep(on, r)}.wav pass {r[0]} {r[1]} {DEVICE_FRAMES} {r[2]}"
                                                  for r in runs]
    if runs:
        cmds.append(f"s_spatialSweepTest {sweep(1, runs[0])}-repeat.wav pass {runs[0][0]} {runs[0][1]} {DEVICE_FRAMES} {runs[0][2]}")
    # the near field: the engine's own renderers, which read its shelves from the tables
    near = variant in OWN_RENDERERS
    for on in (0, 1) if near else ():
        cmds += [f"set s_nearField {on}"] + [f"s_spatialTest {POSITIONAL_SOUND} near{on}-{d}.wav {d}" for d in NEAR_DISTANCES + (NEAR_FAR,)]
        cmds.append(f"s_spatialSweepTest nearpass{on}.wav pass {NEAR_PASS[0]} {NEAR_PASS[1]} {DEVICE_FRAMES} {NEAR_PASS[2]} 0 {NEAR_PASS[3]}")
        cmds.append(f"s_spatialSweepTest nearwide{on}.wav pass {NEAR_PASS[0]} {NEAR_PASS[1]} {DEVICE_FRAMES} {NEAR_PASS[2]} {NEAR_WIDE_RADIUS} {NEAR_PASS[3]}")
    if near:
        cmds += [f"s_nearFieldTest nf-{m}.wav {m}" for m in NF_TEST_MODES]
        cmds += [f"set s_nearFieldMaxBoost {NEAR_BOOST}", f"s_spatialTest {POSITIONAL_SOUND} nearboost-{NEAR_DISTANCES[0]}.wav {NEAR_DISTANCES[0]}",
                 "reset s_nearFieldMaxBoost", "set s_nearField 0"]
    out = run_engine(args, home, VARIANTS[variant] + ["+set", "s_occlusion", "0"] + exec_script(home, "distance", cmds) + ["+quit"])
    wav = lambda stem: os.path.join(home, "baseq3", stem + ".wav")
    stems = ([f"air{on}-{d}" for on in (0, 1) for d in AIR_DISTANCES] + [sweep(on, r) for on in (0, 1) for r in runs]
             + [f"near{on}-{d}" for on in ((0, 1) if near else ()) for d in NEAR_DISTANCES + (NEAR_FAR,)]
             + [f"near{kind}{on}" for on in ((0, 1) if near else ()) for kind in ("pass", "wide")]
             + ([f"nearboost-{NEAR_DISTANCES[0]}"] if near else [])
             + [f"nf-{m}" for m in (NF_TEST_MODES if near else ())])
    if not all(os.path.exists(wav(s)) for s in stems + [sweep(1, r) + "-repeat" for r in runs[:1]]):
        results.add(f"[{variant}] distance renders", "FAIL", "missing output; engine log:\n" + out[-2000:])
        return

    def ok(name, cond, detail):
        results.add(f"[{variant}] {name}", "PASS" if cond else "FAIL", detail)

    # air absorption: the front placement, both ears, with it against without
    worst, rows = 0.0, []
    for d in AIR_DISTANCES:
        dry, rate = read_wav(wav(f"air0-{d}"))
        wet, _ = read_wav(wav(f"air1-{d}"))
        seg = len(dry) // len(PLACEMENT_DIRS)
        w, row = air_band_losses(dry[:seg], wet[:seg], rate, d)
        worst = max(worst, w)
        rows.append(row)
    ok("air absorption: the loss per band follows ISO 9613-1", worst <= AIR_TOLERANCE_DB,
       "largest difference %.2f dB (at most %.1f); %s" % (worst, AIR_TOLERANCE_DB, "; ".join(rows)))

    if near:
        check_near_field(args, ok, wav)
        check_near_field_cases(ok, wav)
        check_near_field_without(args, work, ok, variant)

    # one-shot Doppler: the pass with it against without; it is applied as the
    # sound is read (SP_Read), ahead of any renderer, so stereo panning has it alone
    if runs:
        first = sweep(1, runs[0])
        ok("Doppler: the same arguments render the same file", md5(wav(first)) == md5(wav(first + "-repeat")), "")
    for r in runs:
        speed, hz, sched = r
        ref, rate = read_wav(wav(sweep(0, r)))
        dop, _ = read_wav(wav(sweep(1, r)))
        centres, delays = delay_track(dop.sum(axis=1), ref.sum(axis=1), rate)
        # the pitch per hop, and as measured: its mean over DOPPLER_SLOPE
        span = max(1, int(round(DOPPLER_SLOPE * rate / DOPPLER_HOP)))
        box = np.ones(span) / span
        mean = lambda y: np.convolve(y, box, mode="valid")
        hop = DOPPLER_HOP / rate
        t = mean(centres[:-1] + DOPPLER_HOP / 2) / rate
        pitch = mean(1 - np.diff(delays) / DOPPLER_HOP)
        # the pass's: 1 - v/c of the rate at which the distance changes, glided
        # as the engine glides it (a one-pole per block of DOPPLER_HOP frames),
        # behind by a lag (the update's and the mix's), measured the same way
        def model(lag):
            tt = centres[:-1] / rate + hop / 2 - lag
            x = -640.0 + speed * tt
            target = 1 - speed * x / np.hypot(x, 32.0) / (SPEED_OF_SOUND * UNITS_PER_METRE)
            k = 1 - math.exp(-hop / DOPPLER_GLIDE)
            glided = np.empty_like(target)
            g = target[0]
            for i, v in enumerate(target):
                g += k * (v - g)
                glided[i] = g
            return mean(glided)
        keep = (t >= DOPPLER_TRIM) & (t <= t[-1] - DOPPLER_TRIM)
        lags = np.arange(0.0, DOPPLER_MAX_LAG + 1e-9, 0.0005)
        errs = [np.sqrt(np.mean((1200 * np.log2(pitch[keep] / model(l)[keep])) ** 2)) for l in lags]
        lag = float(lags[int(np.argmin(errs))])
        cents = float(min(errs))
        swing = 1200 * np.log2(pitch[keep].max() / pitch[keep].min()) / 2
        top = speed * 640.0 / np.hypot(640.0, 32.0) / (SPEED_OF_SOUND * UNITS_PER_METRE)
        ok("Doppler: pass at %g u/s, %g updates/s, %s: the pitch follows 1 - v/c" % r,
           cents <= DOPPLER_CENTS and lag * 1000 <= DOPPLER_LAG_MS,
           "RMS %.2f cents (at most %.1f) from 1 - v/c glided over %.0f ms and %.1f ms behind (at most %.0f); "
           "swing +-%.1f cents, 1 - v/c's +-%.1f; delay %+.1f to %+.1f ms"
           % (cents, DOPPLER_CENTS, DOPPLER_GLIDE * 1000, lag * 1000, DOPPLER_LAG_MS, swing,
              1200 * np.log2((1 + top) / (1 - top)) / 2, delays.min() / rate * 1000, delays.max() / rate * 1000))


WIDTH_STEP_DEG = 15                 # s_spatialWidthTest: widths from 0 to 180 degrees (#88)
WIDTH_LEVEL_TOL_DB = 0.5            # level of a wide source against point sources
WIDTH_MOTION = ("pass", 320, 125)   # s_spatialSweepTest: the source passes 32 units away at 320 u/s, 125 updates/s
WIDTH_MOTION_RADIUS = 96            # game units: the pass goes into the source's sphere and out again
WIDTH_MOTION_WIDTH_STEP_DEG = 30.0  # largest change in width between blocks: 17 at the sphere's surface, where
                                    # asin(R/d) is steepest; a jump from 90 to 180 there measures 67
WIDTH_MOTION_DIR_TOL_DEG = 1.0      # how much more the wide source's direction may change per block than a point's
WIDTH_MOTION_LEVEL_SPAN = 0.025     # seconds each side of a point for the level's steps (track_step)
WIDTH_MOTION_LEVEL_STEP_DB = 1.5    # largest step in the wide source's level less the point's
WIDTH_MOTION_LEVEL_TOL_DB = 1.5     # the wide source's level against the point's, over 100 ms
WIDTH_MOTION_ILD_SPAN = 0.05        # seconds each side of a point for the ILD's steps
WIDTH_MOTION_ILD_TOL_DB = 0.5       # how much larger the wide source's ILD steps may be than the point's
WIDTH_MOTION_FLUX_TOL_DB = 0.5      # the same for the spectral change at mix block boundaries
WIDTH_IACC_DROP = 0.2               # diffuse share: IACC ahead at width 0 minus at 180 degrees, at least


def test_width(args, work, results):
    report = []
    for variant in [v for v in VARIANTS if v in HRTF_VARIANTS]:
        print(f"width test ({variant})")
        home = os.path.join(work, f"width-{variant}")
        shutil.rmtree(home, ignore_errors=True)
        os.makedirs(home)
        mode, speed, hz = WIDTH_MOTION
        # the spread bus needs the tables, which the Steam Audio variants don't load otherwise
        tables = ["+set", "s_hrtfData", os.path.abspath(args.hrtf_data)] if args.hrtf_data and "s_hrtfData" not in VARIANTS[variant] else []
        out = run_engine(args, home, VARIANTS[variant] + tables + ["+set", "s_occlusion", "0"] + exec_script(
            home, "width", [f"s_spatialWidthTest {WIDTH_STEP_DEG}"] +
            [f"s_spatialSweepTest width-{kind}.wav {mode} {speed} {hz} {DEVICE_FRAMES} frame {radius}"
             for kind, radius in (("point", 0), ("wide", WIDTH_MOTION_RADIUS))]) + ["+quit"])
        test_width_motion(variant, home, out, results, report)
        rows = re.findall(r"widthtest: (\w+) renderer, width (\d+): level ([+-][\d.]+) dB, iacc ([\d.]+)", out)
        if "widthtest: no spread bus" in out:
            results.add(f"[{variant}] width", "INFO", "no spread bus (needs --hrtf-data): wide sources play as points")
            continue
        table = [(int(w), float(level), float(iacc)) for _, w, level, iacc in rows]
        if [w for w, _, _ in table] != list(range(0, 181, WIDTH_STEP_DEG)):
            results.add(f"[{variant}] width", "FAIL", "missing s_spatialWidthTest output; engine log:\n" + out[-2000:])
            continue
        renderer = rows[0][0]
        worst = max(abs(level) for _, level, _ in table)
        results.add(f"[{variant}] width: keeps the level", "PASS" if worst <= WIDTH_LEVEL_TOL_DB else "FAIL",
                    f"{renderer} renderer, largest change {worst:.2f} dB (limit {WIDTH_LEVEL_TOL_DB} dB)")
        drop = table[0][2] - table[-1][2]
        results.add(f"[{variant}] width: the ears decorrelate", "PASS" if drop >= WIDTH_IACC_DROP else "FAIL",
                    f"{renderer} renderer, IACC ahead {table[0][2]:.3f} at width 0, {table[-1][2]:.3f} at 180 "
                    f"(drop {drop:.3f}, at least {WIDTH_IACC_DROP})")
        text = ", ".join(f"{w}: {level:+.2f} dB / {iacc:.3f}" for w, level, iacc in table)
        results.add(f"[{variant}] width: level and IACC ahead", "INFO", f"{renderer} renderer, width (deg): {text}")
        report.append(dict(variant=variant, renderer=renderer,
                           widths=[dict(width_deg=w, level_db=level, iacc=iacc) for w, level, iacc in table]))
    with open(os.path.join(work, "width.json"), "w") as f:
        json.dump(report, f, indent=1)


SPEAKER_MAPS = ("q3tourney1", "q3dm7")    # maps with looping target_speakers (#92)
# maps with one-shot target_speakers (#159): q3dm0's are triggered and global, q3dm17's on the cgame's timer
SPEAKER_KIND_MAPS = ("q3dm0", "q3dm17")


def speaker_kind(noise, spawnflags):
    """The kind a target_speaker plays as, in Use_Target_Speaker's order
    (g_target.c), as SPK_KindOf (snd_sp_speakers.c) lists it: "loop" (looped on
    or off), "global" (spawnflags 4), "one-shot" (at the speaker, triggered or
    on a timer), or None: no noise, or played on its activator (spawnflags 8,
    or a player sound '*')."""
    if not noise or noise.startswith("*"):
        return None
    if spawnflags & 3:
        return "loop"
    if spawnflags & 8:
        return None
    return "global" if spawnflags & 4 else "one-shot"


def map_speakers(basepath, mapname):
    """The target_speakers of a map as the game registers them: (kind, sound
    with ".wav" added to a noise without it, origin as s_mapSpeakers prints
    it, radius key or 0), for the listed kinds."""
    out = []
    for kv in map_entities(basepath, mapname):
        if kv.get("classname") != "target_speaker":
            continue
        noise = kv.get("noise", "")
        kind = speaker_kind(noise, int(kv.get("spawnflags", "0")))
        if not kind:
            continue
        origin = (kv.get("origin", "0 0 0").split() + ["0", "0", "0"])[:3]
        out.append((kind, noise if ".wav" in noise else noise + ".wav", " ".join("%.0f" % float(v) for v in origin),
                    float(kv.get("radius", "0") or 0)))
    return out


def looping_speakers(basepath, mapname):
    """The looping target_speakers of a map: (sound, origin) pairs."""
    return [(sound, origin) for kind, sound, origin, _ in map_speakers(basepath, mapname) if kind == "loop"]


LEVEL_KEY_USERS = ("speakers", "reflections", "image sources", "rooms", "pathing")   # as s_levelKeyTest prints them
# variant -> (its extra settings, the users it must cover)
LEVEL_KEY_CASES = (
    (REFL_VARIANT, [], ("speakers", "reflections")),
    (PATHS_VARIANT, [], ("speakers", "pathing")),
    (REFL_ENGINE_VARIANT, ["+set", "s_reflectionEarly", "imagesource"], ("speakers", "image sources", "rooms")),
)


def test_level_key(args, work, results):
    """s_levelKeyTest (#159): as if a new gamestate brought another build of the
    map under the same name (a different checksum), every user that builds for
    the level must rebuild: the speaker list and Steam Audio's reflections
    (spatial-refl), the engine's pathing graph (spatial-paths), and the image
    sources and the engine tail's rooms (spatial-refl-engine). A user a variant
    must cover that isn't running there fails."""
    mapname = SPEAKER_MAPS[-1]
    cases = [c for c in LEVEL_KEY_CASES if c[0] in VARIANTS]
    if not cases:
        results.add("level key", "SKIP", "needs --steamaudio or --hrtf-data (spatial-refl, spatial-paths, spatial-refl-engine)")
    for variant, extra, covers in cases:
        print(f"level key test ({variant})")
        home = os.path.join(work, f"level-key-{variant}")
        shutil.rmtree(home, ignore_errors=True)
        os.makedirs(home)
        out = run_engine(args, home, VARIANTS[variant] + extra + [
            "+set", "com_maxfps", "125",
            "+devmap", mapname, "+wait 250", "+s_levelKeyTest", "+quit"])
        m = re.search(r"levelkeytest: (\S+) -> (\S+): " + ", ".join(f"{u} (\\S+)" for u in LEVEL_KEY_USERS), out)
        if not m:
            results.add(f"[{variant}] level key", "FAIL", "missing s_levelKeyTest output; engine log:\n" + out[-2000:])
            continue
        before, after = m.group(1), m.group(2)
        for user, state in zip(LEVEL_KEY_USERS, m.groups()[2:]):
            if state == "n/a" and user not in covers:
                continue
            results.add(f"[{variant}] {mapname}, the same name with another checksum: the {user} rebuild",
                        "PASS" if state == "rebuilt" and before != after else "FAIL", f"{before} -> {after}: {state}")


def test_speakers(args, work, results):
    """#92: the engine's list of a map's looping speakers matches the map's
    entities, and under baseq3, whose cgame adds them with
    S_AddRealLoopingSound, every such loop is matched and no other loop is."""
    variant = "spatial"
    for mapname in SPEAKER_MAPS:
        print(f"speaker test ({mapname})")
        home = os.path.join(work, f"speakers-{mapname}")
        shutil.rmtree(home, ignore_errors=True)
        os.makedirs(home)
        out = run_engine(args, home, VARIANTS[variant] + [
            "+set", "com_maxfps", "125",
            "+devmap", mapname, "+wait 250", "+s_mapSpeakers check", "+quit"])
        head = re.search(r"mapspeakers: maps/(\S+)\.bsp: (\d+) looping speakers", out)
        now = re.search(r"mapspeakers: loops now: (\d+) from S_AddRealLoopingSound, (\d+) of them matched; "
                        r"(\d+) from S_AddLoopingSound, (\d+) of them matched", out)
        if not head or not now:
            results.add(f"[{mapname}] map speakers", "FAIL", "missing s_mapSpeakers output; engine log:\n" + out[-2000:])
            continue
        want = sorted((s.lower(), o) for s, o in looping_speakers(args.basepath, mapname))
        got = sorted((s.lower(), o) for o, s in
                     re.findall(r"^speaker \d+: (\S+ \S+ \S+) looped-o(?:n|ff) (\S+)$", out, re.M))
        real, real_matched, other, other_matched = (int(v) for v in now.groups())
        results.add(f"[{mapname}] map speakers: the list matches the map's entities, sounds and origins",
                    "PASS" if got == want and len(want) > 0 else "FAIL",
                    f"{len(got)} listed, {len(want)} in the map")
        results.add(f"[{mapname}] map speakers: every loop of S_AddRealLoopingSound is matched",
                    "PASS" if real > 0 and real_matched == real else "FAIL", f"{real_matched} of {real}")
        results.add(f"[{mapname}] map speakers: no other loop is matched",
                    "PASS" if other_matched == 0 else "FAIL", f"{other_matched} of {other}")
        # loops of S_AddLoopingSound's kind (CPMA's speakers) at each speaker and just off it
        check = re.search(r"mapspeakers: check: of (\d+) speakers, (\d+) matched by a loop at their origin, "
                          r"(\d+) by one (\S+) units off; (\d+) with their own size", out)
        if not check:
            results.add(f"[{mapname}] map speakers: check", "FAIL", "missing s_mapSpeakers check output")
            continue
        tried, at, off = (int(v) for v in check.groups()[:3])
        results.add(f"[{mapname}] map speakers: an S_AddLoopingSound loop at a speaker's origin matches it",
                    "PASS" if tried > 0 and at == tried else "FAIL", f"{at} of {tried}")
        results.add(f"[{mapname}] map speakers: an S_AddLoopingSound loop {check.group(4)} units off matches none",
                    "PASS" if off == 0 else "FAIL", f"{off} of {tried}")
        check_speaker_sizes(mapname, out, int(check.group(5)), tried, args, results)


def check_speaker_sizes(mapname, out, sized, tried, args, results):
    """s_mapSpeakers's sizes (#159 item 3): each looping speaker's must be its
    radius key, else the engine's table's for its sound, else none; a loop
    matched at a speaker carries that speaker's; and SPK_SizeOf's order on
    made-up speakers is key, then table, then none."""
    table = {sound.lower(): float(size) for sound, size in re.findall(r"^speaker size table \d+: (\S+) (\S+)$", out, re.M)}
    got = {(sound.lower(), origin): (float(size), src) for origin, sound, size, src in
           re.findall(r"^speaker size \d+: (\S+ \S+ \S+) (\S+) (\S+) (key|table|none)$", out, re.M)}
    wrong, counts = [], {"key": 0, "table": 0, "none": 0}
    for kind, sound, origin, key in map_speakers(args.basepath, mapname):
        if kind != "loop":
            continue
        want = (key, "key") if key > 0 else (table[sound.lower()], "table") if sound.lower() in table else (0.0, "none")
        have = got.get((sound.lower(), origin))
        if have is None or abs(have[0] - want[0]) > 1e-3 or have[1] != want[1]:
            wrong.append(f"{sound} at {origin}: {have} (want {want})")
        else:
            counts[want[1]] += 1
    results.add(f"[{mapname}] map speakers: each has its radius key, else its sound's size in the table, else none",
                "PASS" if table and got and not wrong else "FAIL",
                "; ".join(wrong[:3]) if wrong else ", ".join(f"{n} from {k}" for k, n in counts.items()) + f"; the table has {len(table)} sounds")
    results.add(f"[{mapname}] map speakers: a loop matched at a speaker carries its size",
                "PASS" if tried > 0 and sized == tried else "FAIL", f"{sized} of {tried}")
    cases = re.findall(r"mapspeakers: check sizes: (\S+) with radius key (\S+): (\S+) from (\S+) \(the table has (\S+)\)", out)
    want = lambda key, in_table, table_size: (key, "key") if key > 0 else (table_size, "table") if in_table else (0.0, "none")
    bad = [c for c in cases if (float(c[2]), c[3]) != want(float(c[1]), c[0].lower() in table, float(c[4]) if c[0].lower() in table else 0.0)]
    results.add(f"[{mapname}] map speakers: a size comes from the radius key, else the table, else none",
                "PASS" if len(cases) == 4 and not bad else "FAIL",
                "; ".join(f"{c[0]} key {c[1]}: {c[2]} from {c[3]}" for c in (bad or cases)))


def test_speaker_kinds(args, work, results):
    """#159: the one-shot and global target_speakers. The engine's lists match
    the map's entities; each one-shot speaker's sound at its origin takes the
    width with s_ambientOneShots on, not off, not just off its origin, and a
    loop isn't one; each global speaker's sound on the listener's CHAN_AUTO
    plays local with s_globalSpeakersLocal on, not off, not on another channel
    or entity, and the other speakers' sounds there don't. s_mapSpeakers check
    calls the decisions SP_StartSound makes."""
    variant = "spatial"
    for mapname in SPEAKER_KIND_MAPS:
        print(f"speaker kinds test ({mapname})")
        home = os.path.join(work, f"speaker-kinds-{mapname}")
        shutil.rmtree(home, ignore_errors=True)
        os.makedirs(home)
        out = run_engine(args, home, VARIANTS[variant] + [
            "+set", "com_maxfps", "125",
            "+devmap", mapname, "+wait 250", "+s_mapSpeakers check", "+quit"])
        counts = re.search(r"mapspeakers: (\d+) one-shot speakers, (\d+) global speakers", out)
        one = re.search(r"mapspeakers: check one-shots: of (\d+) speakers, (\d+) wide at their origin, (\d+) with "
                        r"s_ambientOneShots 0, (\d+) (\S+) units off; (\d+) of (\d+) loops", out)
        glob = re.search(r"mapspeakers: check globals: of (\d+) speakers, (\d+) local on the listener's CHAN_AUTO, (\d+) of the (\d+) "
                         r"atmosphere with s_globalSpeakersLocal 0, (\d+) of the (\d+) narration, (\d+) on CHAN_VOICE, (\d+) on the world; "
                         r"(\d+) of (\d+) other speakers' sounds", out)
        if not counts or not one or not glob:
            results.add(f"[{mapname}] speaker kinds", "FAIL", "missing s_mapSpeakers output; engine log:\n" + out[-2000:])
            continue
        want = map_speakers(args.basepath, mapname)
        for kind, label in (("one-shot", "one-shot"), ("global", "global")):
            w = sorted((sound.lower(), origin) for k, sound, origin, _ in want if k == kind)
            got = sorted((sound.lower(), origin) for origin, sound in
                         re.findall(rf"^{label} speaker \d+: (\S+ \S+ \S+) (\S+)$", out, re.M))
            results.add(f"[{mapname}] {kind} speakers: the list matches the map's entities, sounds and origins",
                        "PASS" if got == w else "FAIL", f"{len(got)} listed, {len(w)} in the map")
        tried, wide, off, away, dist, loops, loops_tried = one.groups()
        tried, wide, off, away, loops, loops_tried = (int(v) for v in (tried, wide, off, away, loops, loops_tried))
        if any(k == "one-shot" for k, _, _, _ in want):
            results.add(f"[{mapname}] one-shot speakers: at its origin, each takes the width with s_ambientOneShots 1",
                        "PASS" if tried > 0 and wide == tried else "FAIL", f"{wide} of {tried}")
            results.add(f"[{mapname}] one-shot speakers: none takes it with s_ambientOneShots 0, nor {dist} units off",
                        "PASS" if off == 0 and away == 0 else "FAIL", f"{off} and {away} of {tried}")
        results.add(f"[{mapname}] one-shot speakers: a loop's sound at its speaker isn't a one-shot",
                    "PASS" if loops == 0 else "FAIL", f"{loops} of {loops_tried}")
        g_tried, g_local, g_off, g_atmos, n_off, n_narr, g_chan, g_world, others, others_tried = (int(v) for v in glob.groups())
        if any(k == "global" for k, _, _, _ in want):
            results.add(f"[{mapname}] global speakers: each plays local on the listener's CHAN_AUTO with s_globalSpeakersLocal 1",
                        "PASS" if g_tried > 0 and g_local == g_tried else "FAIL", f"{g_local} of {g_tried}")
            results.add(f"[{mapname}] global speakers: no atmosphere with s_globalSpeakersLocal 0, none on CHAN_VOICE or on the world",
                        "PASS" if g_off == 0 and g_chan == 0 and g_world == 0 else "FAIL",
                        f"{g_off} of {g_atmos}; {g_chan} and {g_world} of {g_tried}")
        if n_narr:
            results.add(f"[{mapname}] global speakers: the narration (sound/feedback/) is local with s_globalSpeakersLocal 0",
                        "PASS" if n_off == n_narr else "FAIL", f"{n_off} of {n_narr}")
        results.add(f"[{mapname}] global speakers: the other speakers' sounds on the listener's CHAN_AUTO stay as they are",
                    "PASS" if others == 0 else "FAIL", f"{others} of {others_tried}")
    test_global_speakers_end_to_end(args, work, results)


def test_global_speakers_end_to_end(args, work, results):
    """#159: through the game side's start and the voice's mix, as #155's
    s_localSoundTest does, a global speaker's sound on the listener's
    CHAN_AUTO with the reflections running: q3dm0's narration feeds no
    reflection slot with s_globalSpeakersLocal 0; its atmosphere feeds one
    with 0 and none with 1."""
    variant = REFL_ENGINE_VARIANT if REFL_ENGINE_VARIANT in VARIANTS else REFL_VARIANT
    if variant not in VARIANTS:
        results.add("global speakers: end to end", "SKIP", "needs --hrtf-data or --steamaudio (the reflections)")
        return
    mapname = "q3dm0"
    globs = [speaker[1] for speaker in map_speakers(args.basepath, mapname) if speaker[0] == "global"]
    narration = next((g for g in globs if g.lower().startswith("sound/feedback/")), None)
    atmosphere = next((g for g in globs if not g.lower().startswith("sound/feedback/")), None)
    if not narration or not atmosphere:
        results.add(f"[{variant}] global speakers: end to end", "FAIL", f"{mapname} lacks a narration or an atmosphere global speaker")
        return
    print(f"global speakers end to end ({variant}, {mapname})")
    home = os.path.join(work, "global-speakers")
    shutil.rmtree(home, ignore_errors=True)
    os.makedirs(home)
    # in a script, so that each setting comes before its tests (the command line's +set all run at startup)
    out = run_engine(args, home, VARIANTS[variant] + ["+set", "com_maxfps", "125"]
                     + exec_script(home, "globals", [
                         f"devmap {mapname}", "wait 250",
                         "set s_globalSpeakersLocal 0", f"s_localSoundTest {narration}", f"s_localSoundTest {atmosphere}",
                         "set s_globalSpeakersLocal 1", f"s_localSoundTest {atmosphere}", "quit"]))
    rows = [r for r in local_sound_rows(out) if r[0] == "own CHAN_AUTO"]
    if len(rows) != 3 or any(r[5] != "running" for r in rows):
        results.add(f"[{variant}] global speakers: end to end", "FAIL", "missing s_localSoundTest output, or no reflections; engine log:\n" + out[-2000:])
        return
    for (name, local, locked, fed, level, slots), (what, want_local) in zip(rows, (
            (f"the narration ({narration}) with s_globalSpeakersLocal 0", True),
            (f"the atmosphere ({atmosphere}) with s_globalSpeakersLocal 0", False),
            (f"the atmosphere ({atmosphere}) with s_globalSpeakersLocal 1", True))):
        ok = (local == "1" and fed == "0") if want_local else (local == "0" and int(fed) >= 1)
        results.add(f"[{variant}] global speakers, on the listener's CHAN_AUTO: {what} "
                    + ("feeds no reflection slot" if want_local else "keeps its reflections"),
                    "PASS" if ok and locked == "1" else "FAIL", f"local {local}, head-locked {locked}, {fed} slots fed")


def test_width_motion(variant, home, out, results, report):
    """A source of radius WIDTH_MOTION_RADIUS passing the listener, who walks
    into its sphere and out again (#88), against a point source on the same
    path. The pose the renderer gets may not jump between blocks, in width or
    direction. Both play the same noise, so the wide source's level less the
    point's leaves what the width does: it may not step, nor stray far. The
    wide source's ILD may step no more than the point's, and the mix block
    boundaries may add no more spectral change."""
    wide = re.search(r"sweeptest: wrote width-wide\.wav \(.*, radius \d+ ([^,]+), glide", out)
    poses = {kind: tuple(float(v) for v in m) for kind, *m in re.findall(
        r"sweeptest: width-(point|wide)\.wav: largest change per block: direction ([\d.]+) deg, width ([\d.]+) deg", out)}
    tracks = {}
    for kind in ("point", "wide"):
        path = os.path.join(home, "baseq3", f"width-{kind}.wav")
        if not os.path.exists(path) or not wide or kind not in poses:
            results.add(f"[{variant}] width in motion", "FAIL", "missing s_spatialSweepTest output; engine log:\n" + out[-2000:])
            return
        audio, rate = read_wav(path)
        tracks[kind] = (level_track(audio, rate), ild_track(audio, rate), boundary_flux_db(audio, rate))
    (level_p, ild_p, flux_p), (level_w, ild_w, flux_w) = tracks["point"], tracks["wide"]
    diff = level_w - level_p
    k = int(round(0.05 / TRACK_HOP))
    stray = float(np.abs(np.convolve(diff, np.ones(2 * k) / (2 * k), mode="valid")).max())
    m = dict(level_step_db=track_step(diff, TRACK_HOP, WIDTH_MOTION_LEVEL_SPAN), level_stray_db=stray,
             ild_step_wide_db=track_step(ild_w, TRACK_HOP, WIDTH_MOTION_ILD_SPAN),
             ild_step_point_db=track_step(ild_p, TRACK_HOP, WIDTH_MOTION_ILD_SPAN),
             flux_wide_db=flux_w, flux_point_db=flux_p)

    def check(name, ok, detail):
        results.add(f"[{variant}] width in motion: {name}", "PASS" if ok else "FAIL", detail)

    m.update(width_step_deg=poses["wide"][1], dir_step_wide_deg=poses["wide"][0], dir_step_point_deg=poses["point"][0])
    check("the width doesn't jump", poses["wide"][1] <= WIDTH_MOTION_WIDTH_STEP_DEG,
          "largest change per block %.1f deg (limit %.0f deg)" % (poses["wide"][1], WIDTH_MOTION_WIDTH_STEP_DEG))
    check("the direction doesn't jump", poses["wide"][0] <= poses["point"][0] + WIDTH_MOTION_DIR_TOL_DEG,
          "largest change per block %.2f deg wide, %.2f deg point (limit point + %.0f deg)"
          % (poses["wide"][0], poses["point"][0], WIDTH_MOTION_DIR_TOL_DEG))
    check("the level doesn't step", m["level_step_db"] <= WIDTH_MOTION_LEVEL_STEP_DB,
          "largest step in the level less a point's %.2f dB over %g ms (limit %.1f dB)"
          % (m["level_step_db"], WIDTH_MOTION_LEVEL_SPAN * 1e3, WIDTH_MOTION_LEVEL_STEP_DB))
    check("the level stays near a point's", stray <= WIDTH_MOTION_LEVEL_TOL_DB,
          "furthest %.2f dB over 100 ms (limit %.1f dB)" % (stray, WIDTH_MOTION_LEVEL_TOL_DB))
    check("the ILD doesn't step", m["ild_step_wide_db"] <= m["ild_step_point_db"] + WIDTH_MOTION_ILD_TOL_DB,
          "largest step over %g ms %.2f dB wide, %.2f dB point (limit point + %.1f dB)"
          % (WIDTH_MOTION_ILD_SPAN * 1e3, m["ild_step_wide_db"], m["ild_step_point_db"], WIDTH_MOTION_ILD_TOL_DB))
    check("no clicks at block boundaries", flux_w <= flux_p + WIDTH_MOTION_FLUX_TOL_DB,
          "block-boundary flux %+.2f dB wide, %+.2f dB point (limit point + %.1f dB)" % (flux_w, flux_p, WIDTH_MOTION_FLUX_TOL_DB))
    results.add(f"[{variant}] width in motion", "INFO", "radius %d %s, passing 32 units away at %g u/s"
                % (WIDTH_MOTION_RADIUS, wide.group(1), WIDTH_MOTION[1]))
    report.append(dict(variant=variant, motion=dict(radius=WIDTH_MOTION_RADIUS, mode=wide.group(1), **m)))


COST_VOICES = (8, 32, 96)   # s_spatialCostTest: voices at once (#10)


def test_cost(args, work, results):
    report = []
    for variant in [v for v in VARIANTS if v in HRTF_VARIANTS]:
        print(f"cost test ({variant})")
        home = os.path.join(work, f"cost-{variant}")
        shutil.rmtree(home, ignore_errors=True)
        os.makedirs(home)
        out = run_engine(args, home, VARIANTS[variant] + exec_script(
            home, "cost", [f"s_spatialCostTest {n}" for n in COST_VOICES]) + ["+quit"])
        rows = re.findall(r"costtest: (\w+) renderer, (\d+) voices, \d+ blocks of (\d+) frames: ([\d.]+) us per block "
                          r"\(([\d.]+) us per voice\), ([\d.]+)% of a core", out)
        if [int(r[1]) for r in rows] != list(COST_VOICES):
            results.add(f"[{variant}] cost", "FAIL", "missing s_spatialCostTest output; engine log:\n" + out[-2000:])
            continue
        for renderer, voices, block, us, per_voice, core in rows:
            results.add(f"[{variant}] cost, {voices} voices", "INFO",
                        "%s renderer: %s us per %s-frame block (%s us per voice), %s%% of a core"
                        % (renderer, us, block, per_voice, core))
            report.append(dict(variant=variant, renderer=renderer, voices=int(voices), block=int(block),
                               us_per_block=float(us), us_per_voice=float(per_voice), core_percent=float(core)))
    with open(os.path.join(work, "cost.json"), "w") as f:
        json.dump(report, f, indent=1)


LEAD_MAP = "q3dm6"
# addbot names at skill 4; sv_maxclients is raised, as its default of 8 leaves room for 7
LEAD_BOTS = ("sarge", "grunt", "major", "visor", "slash", "bitterman", "keel", "doom")
LEAD_FPS = 125
LEAD_MIX_AHEAD = (0.01, 0.015, 0.02, 0.04)  # s_spatialMixAhead, seconds; #3 names 0.01, 0.02 and 0.04
LEAD_THREADS = (0, 1)                   # s_spatialThread
LEAD_WARMUP = 20                        # seconds of play before the measured span


def test_lead(args, work, results):
    # the load of play: with Steam Audio, HRTF, reflections, occlusion and pathing
    if REFL_VARIANT in VARIANTS:
        load, load_args = "HRTF, reflections, occlusion, pathing", VARIANTS[REFL_VARIANT] + [
            "+set", "s_occlusion", "1", "+set", "s_pathing", "1"]
    else:
        load, load_args = "stereo pan, no Steam Audio", ["+set", "s_backend", "spatial", "+set", "s_reflections", "0"]
    print(f"lead test ({LEAD_MAP}, {len(LEAD_BOTS)} bots, {LEAD_FPS} fps, {args.lead_seconds} s per setting; {load})")
    report = []
    for thread in LEAD_THREADS:
        for ahead in LEAD_MIX_AHEAD:
            label = f"s_spatialThread {thread}, s_spatialMixAhead {ahead:g}"
            home = os.path.join(work, f"lead-{thread}-{int(round(ahead * 1000))}")
            shutil.rmtree(home, ignore_errors=True)
            os.makedirs(home)
            # waits count frames, at LEAD_FPS; the first s_info closes the warm-up
            script = exec_script(home, "lead", [
                f"map {LEAD_MAP}", "wait 50"] + [f"addbot {b} 4" for b in LEAD_BOTS] + [
                f"wait {LEAD_WARMUP * LEAD_FPS}", "s_info",
                f"wait {args.lead_seconds * LEAD_FPS}", "s_info", "quit"])
            start = time.time()
            out = run_engine(args, home, [
                *load_args, "+set", "s_volume", "0",
                "+set", "s_spatialThread", str(thread), "+set", "s_spatialMixAhead", "%g" % ahead,
                "+set", "com_maxfps", str(LEAD_FPS),
                "+set", "sv_maxclients", "12"] + script + ["+quit"],
                audio_device=True, timeout=args.lead_seconds + LEAD_WARMUP + 300)
            wall = time.time() - start
            expected = args.lead_seconds + LEAD_WARMUP
            if wall > expected + 120:
                results.add(f"[lead] {label}", "FAIL",
                            "%.0f s of wall-clock time for %d s of play at %d fps: the computer slept or the frame "
                            "rate fell, so the measured span is not %d s" % (wall, expected, LEAD_FPS, args.lead_seconds))
                continue
            blocks = out.split("----- Sound Info -----")[1:]
            if len(blocks) < 3:
                results.add(f"[lead] {label}", "FAIL", "missing s_info output; engine log:\n" + out[-2000:])
                continue
            before, after = blocks[-2], blocks[-1]
            underruns = int(re.search(r"(\d+) underruns", after).group(1)) - int(re.search(r"(\d+) underruns", before).group(1))
            lead = re.search(r"lowest before a fill (\d+) frames \(([0-9.]+) ms\), mean before (\d+), mean after (\d+), "
                             r"highest after a fill (\d+) frames \(([0-9.]+) ms\); (\d+) fills", after)
            # older builds also report the longest wait for the mixer lock
            wait = re.search(r"(?:longest wait for the lock (\d+) ms, )?longest fill (\d+) ms", after)
            row = dict(load=load, thread=thread, mix_ahead=ahead, seconds=args.lead_seconds, wall_seconds=round(wall),
                       underruns=underruns,
                       lead_min_frames=int(lead.group(1)) if lead else None,
                       lead_max_frames=int(lead.group(5)) if lead else None,
                       lock_wait_max_ms=int(wait.group(1)) if wait and wait.group(1) else None,
                       fill_max_ms=int(wait.group(2)) if wait else None)
            report.append(row)
            results.add(f"[lead] {label}", "INFO",
                        "%d underruns in %d s; last second: lowest lead before a fill %s, highest after %s frames; %s"
                        % (underruns, args.lead_seconds, row["lead_min_frames"], row["lead_max_frames"],
                           ("longest lock wait %d ms, " % row["lock_wait_max_ms"] if row["lock_wait_max_ms"] is not None else "")
                           + "longest fill %d ms" % row["fill_max_ms"] if wait else "main thread"))
    with open(os.path.join(work, "lead.json"), "w") as f:
        json.dump(report, f, indent=1)


def capture_demo(args, work, backend, run, extra=()):
    home = os.path.join(work, f"demo-{backend}-{run}")
    shutil.rmtree(home, ignore_errors=True)
    os.makedirs(home)
    # s_info after the demo, for the time the HRTF took (a cfg keeps the quotes)
    out = run_engine(args, home, VARIANTS[backend] + list(extra) + [
        "+set", "cl_aviFrameRate", "50",
        "+set", "cl_aviMotionJpeg", "1",
    ] + exec_script(home, "demoend", ['set nextdemo "s_info; quit"']) + [
        "+demo", DEMO, "+video",
    ])
    avi = os.path.join(home, "baseq3", "videos", "video0000.avi")
    if not os.path.exists(avi):
        raise RuntimeError(f"no capture for {backend}; engine log:\n" + out[-2000:])
    audio, rate = extract_avi_audio(avi)
    digest = hashlib.md5((audio * 32768).astype("<i2").tobytes()).hexdigest()
    if not args.keep:
        os.remove(avi)
    cost = re.search(r"HRTF cost: ([\d.]+) us per voice per block, ([\d.]+)% of a core per voice \((\d+) blocks\)", out)
    bus = re.search(r"HRTF bus cost: ([\d.]+) us per block, ([\d.]+)% of a core \((\d+) blocks\)", out)
    # s_info also runs when the sound system starts: the demo's end is the last one
    paths = (re.findall(r"pathing: the engine's, (.*)", out) or [None])[-1]
    return audio, rate, digest, (cost, bus, paths)


PULL_PERIODS = (64, 256)                # s_spatialPeriod for the pull smoke test
PULL_FPS = 125


def test_pull(args, work, results, golden):
    """Rendering in the device callback (s_spatialDriver pull, #6), with SDL's
    dummy driver: a level plays with the callback rendering at each period,
    and a demo captured with pull on is the push golden, since capture
    renders on the main thread with the callback stopped."""
    variant = "spatial-hoa5" if "spatial-hoa5" in VARIANTS else "spatial"
    for period in PULL_PERIODS:
        label = f"[pull] {variant}, period {period}"
        home = os.path.join(work, f"pull-{period}")
        shutil.rmtree(home, ignore_errors=True)
        os.makedirs(home)
        script = exec_script(home, "pull", [f"map {OCCLUSION_MAP}", f"wait {4 * PULL_FPS}", "s_info",
                                            f"wait {2 * PULL_FPS}", "s_info", "quit"])
        out = run_engine(args, home, VARIANTS[variant] + [
            "+set", "s_spatialDriver", "pull", "+set", "s_spatialPeriod", str(period),
            "+set", "com_maxfps", str(PULL_FPS)] + script + ["+quit"])
        blocks = out.split("----- Sound Info -----")[1:]
        mixer = [re.search(r"mixer: the device callback, period (\d+) frames \(([0-9.]+) ms\), block (\d+)", b) for b in blocks]
        calls = [re.search(r"callback: (\d+) calls, mean (\d+) us \(([0-9.]+)% of the period\); since the last s_info, "
                           r"longest (\d+) us \(([0-9.]+)%\); (\d+) took longer than their period, (\d+) started a period", b) for b in blocks]
        if len(blocks) < 2 or not mixer[-1] or not calls[-1] or not calls[-2]:
            results.add(label, "FAIL", "no callback report in s_info; engine log:\n" + out[-2000:])
            continue
        m, c, c0 = mixer[-1], calls[-1], calls[-2]
        block = int(m.group(3))
        ran = int(c.group(1)) - int(c0.group(1))
        ok = int(m.group(1)) == period and block == min(MIX_BLOCK, period) and ran > 0
        results.add(label, "PASS" if ok else "FAIL",
                    "period %s frames, block %d; %d callbacks in the last 2 s, mean %s us (%s%% of the period), "
                    "longest %s us (%s%%), %s over their period; %s started a period or more late since the start"
                    % (m.group(1), block, ran, c.group(2), c.group(3), c.group(4), c.group(5), c.group(6), c.group(7)))
    # s_spatialDriver auto hands rendering to the mix-ahead when the callback
    # runs late repeatedly (#90), once; an explicit pull keeps it. The test
    # cvar is a cheat: devmap.
    def mixing_ahead(out):
        """(ok, detail) for the last two s_info blocks: mixing ahead on the
        mixer thread or the main thread, at auto's 40 ms lead, with no
        underruns between them"""
        blocks = out.split("----- Sound Info -----")[1:]
        if len(blocks) < 2:
            return False, "fewer than two s_info reports"
        last, prev = blocks[-1], blocks[-2]
        mixer = re.search(r"mixer: (own thread|main thread)", last)
        lead = re.search(r"(\d+) mix ahead \(frames\)", last)
        speed = re.search(r"(\d+) speed", last)
        und = [re.search(r"(\d+) underruns", b) for b in (prev, last)]
        if not ( mixer and lead and speed and und[0] and und[1] ):
            return False, "s_info lines missing"
        want = int(0.04 * int(speed.group(1)))
        grew = int(und[1].group(1)) - int(und[0].group(1))
        ok = abs(int(lead.group(1)) - want) <= 1 and grew == 0
        return ok, f"{mixer.group(1)}, lead {lead.group(1)} frames (want {want}), {grew} underruns in the last 2 s"
    for driver, falls in (("auto", True), ("pull", False)):
        label = f"[pull] {driver}: a callback running late {'falls back to mixing ahead once' if falls else 'stays in the callback'}"
        home = os.path.join(work, f"pull-late-{driver}")
        shutil.rmtree(home, ignore_errors=True)
        os.makedirs(home)
        script = exec_script(home, "late", [f"devmap {OCCLUSION_MAP}", f"wait {PULL_FPS}", "set s_spatialTestLateCallback 12000",
                                            f"wait {4 * PULL_FPS}", "s_info", f"wait {2 * PULL_FPS}", "s_info", "quit"])
        out = run_engine(args, home, VARIANTS[variant] + [
            "+set", "s_spatialDriver", driver, "+set", "com_maxfps", str(PULL_FPS)] + script + ["+quit"])
        switched = len(re.findall(r"the device callback ran late \d+ times", out))
        info = out.split("----- Sound Info -----")[-1]
        if falls:
            ahead, detail = mixing_ahead(out)
            ok = switched == 1 and "auto mixes ahead: the device callback ran late" in info and ahead
        else:
            detail = "the device callback" if "mixer: the device callback" in info else "not the callback"
            ok = switched == 0 and "mixer: the device callback" in info
        results.add(label, "PASS" if ok else "FAIL", f"{switched} switch message(s); {detail}" + ("" if ok else "\n" + out[-1500:]))
    if REFL_VARIANT in VARIANTS:
        # reflections heavier than the reflections profile: with no lane they
        # mix ahead from the start; in the lane (#14) the callback renders,
        # with the lane on a thread of its own
        for block in (0, 512):
            home = os.path.join(work, f"pull-heavy-{block}")
            shutil.rmtree(home, ignore_errors=True)
            os.makedirs(home)
            script = exec_script(home, "heavy", [f"map {OCCLUSION_MAP}", f"wait {2 * PULL_FPS}", "s_info",
                                                 f"wait {2 * PULL_FPS}", "s_info", "quit"])
            out = run_engine(args, home, VARIANTS[REFL_VARIANT] + [
                "+set", "s_spatialDriver", "auto", "+set", "s_reflectionSources", "24", "+set", "s_reflectionBlock", str(block),
                "+set", "com_maxfps", str(PULL_FPS)] + script + ["+quit"])
            info = out.split("----- Sound Info -----")[-1]
            if block == 0:
                ahead, detail = mixing_ahead(out)
                ok = "auto mixes ahead: reflections heavier" in info and "mixer: the device callback" not in info and ahead
                results.add("[pull] auto with reflections heavier than the reflections profile and no lane mixes ahead",
                            "PASS" if ok else "FAIL", detail + ("" if ok else "\n" + out[-1500:]))
                continue
            lane = re.search(r"reflection lane: blocks of (\d+) frames, ([0-9.]+) ms after their sends \(\d+ frames\), (.*)", info)
            stats = re.search(r"reflection lane: since the last s_info, (\d+) blocks, mean (\d+) us \(([0-9.]+)% of a block\), "
                              r"longest (\d+) us \(([0-9.]+)%\); (\d+) underruns, (\d+) blocks dropped", info)
            ok = "mixer: the device callback" in info and "auto mixes ahead" not in info and lane and stats \
                and lane.group(3) == "on a thread of its own" and int(stats.group(1)) > 0
            detail = ("lane of %s frames, %s ms, %s; %s blocks in the last 2 s, mean %s%% of a block, longest %s%%; %s lane underruns, %s dropped"
                      % (lane.group(1), lane.group(2), lane.group(3), *stats.group(1, 3, 5, 6, 7))) if lane and stats else "no lane report"
            results.add("[pull] auto with reflections heavier than the reflections profile renders in the callback, with the lane",
                        "PASS" if ok else "FAIL", detail + ("" if ok else "\n" + out[-1500:]))
    print(f"pull test: demo capture ({variant})")
    try:
        # the period caps the block, and the golden is for MIX_BLOCK-frame blocks
        _, _, digest, _ = capture_demo(args, work, variant, "pull", ["+set", "s_spatialDriver", "pull",
                                                                     "+set", "s_spatialPeriod", str(MIX_BLOCK)])
        want = golden.get(f"demo/{variant}")
        if want:
            results.add(f"[pull] demo capture with pull on is the push golden ({variant})",
                        "PASS" if digest == want else "FAIL", "" if digest == want else f"{digest} != {want}")
        else:
            results.add(f"[pull] demo capture ({variant})", "SKIP",
                        "not checked (--no-golden)" if isinstance(golden, NoGolden) else "no golden for this build")
    except Exception as e:  # noqa: BLE001 - report and continue
        results.add(f"[pull] demo capture ({variant})", "FAIL", str(e))


LATENCY_CLICK_HZ = 3000.0               # s_latencyClick's burst (SP_MixClick)
LATENCY_CLICK_MS = 2.0
LATENCY_WAITS = (100, 37)               # frames before each click, in the capture


def latency_click_template(rate):
    n = max(int(rate * LATENCY_CLICK_MS / 1000), 1)
    k = np.arange(n)
    return 0.5 * np.cos(2 * np.pi * LATENCY_CLICK_HZ * k / rate) * (1.0 - k / n)


def test_latency(args, work, results, golden):
    """s_latencyClick (#7): a demo is captured with clicks at known frames,
    and each click must start at the first sample of the block the command
    printed, in both ears: the block it was drained in, not one before or
    after. With reflections on, the click must still be the bare burst (it
    goes in after the limiter, with no voice or reflection). s_info must
    print the output line with the driver's period and latency."""
    variants = [v for v in ("spatial-hoa5", REFL_VARIANT) if v in VARIANTS] or ["spatial"]
    for variant in variants:
        label = f"[latency] {variant}"
        print(f"latency test ({variant})")
        home = os.path.join(work, f"latency-{variant}")
        shutil.rmtree(home, ignore_errors=True)
        os.makedirs(home)
        lines = [f"demo {DEMO}", "video"]
        for w in LATENCY_WAITS:
            lines += [f"wait {w}", "s_latencyClick"]
        lines += ["wait 60", "s_info", "quit"]
        out = run_engine(args, home, VARIANTS[variant] + ["+set", "cl_aviFrameRate", "50", "+set", "cl_aviMotionJpeg", "1"]
                         + exec_script(home, "latency", lines))
        line = re.search(r"output: (\S+), device period (.*), latency below the callback (.*)", out)
        results.add(f"{label}: s_info output line", "PASS" if line else "FAIL",
                    line.group(0) if line else "no output line; engine log:\n" + out[-1500:])
        frames = [int(f) for f in re.findall(r"s_latencyClick: capture frame (\d+)", out)]
        avi = os.path.join(home, "baseq3", "videos", "video0000.avi")
        if len(frames) != len(LATENCY_WAITS) or not os.path.exists(avi):
            results.add(f"{label}: clicks", "FAIL", f"{len(frames)} clicks printed; engine log:\n" + out[-1500:])
            continue
        audio, rate = extract_avi_audio(avi)
        if not args.keep:
            os.remove(avi)
        t = latency_click_template(rate)
        span = 2 * MIX_BLOCK
        for i, f in enumerate(frames):
            found = []
            for ch in range(audio.shape[1]):
                lo, hi = max(f - span, 0), min(f + span, len(audio) - len(t))
                x = audio[:, ch]
                score = [np.dot(x[o:o + len(t)], t) / (np.linalg.norm(x[o:o + len(t)]) * np.linalg.norm(t) + 1e-12)
                         for o in range(lo, hi)]
                best = int(np.argmax(score))
                found.append((lo + best, score[best]))
            ok = all(at == f and s > 0.5 for at, s in found) and f % MIX_BLOCK == 0   # the demo plays under it
            results.add(f"{label}: click {i + 1} at its block", "PASS" if ok else "FAIL",
                        "printed capture frame %d (block %d); found at %s" % (
                            f, f // MIX_BLOCK, ", ".join("%d (match %.2f)" % fs for fs in found)))


def test_demo(args, work, results, golden):
    captures = {}
    for backend in [v for v in VARIANTS if v not in REFLECTION_TEST_ONLY]:
        print(f"demo test ({backend})")
        try:
            a1, rate, d1, (cost, bus, paths) = capture_demo(args, work, backend, 1)
            results.add(f"demo capture {backend}", "PASS", "%.1f s at %d Hz" % (len(a1) / rate, rate))
            if cost:
                results.add(f"demo {backend}: HRTF cost", "INFO",
                            "%s us per voice per block, %s%% of a core per voice, over %s blocks" % cost.groups())
            if bus:
                results.add(f"demo {backend}: HRTF bus cost", "INFO",
                            "%s us per block, %s%% of a core, over %s blocks" % bus.groups())
            if paths:
                results.add(f"demo {backend}: the engine's pathing", "INFO", paths)
            if backend not in ("base", "spatial"):
                # the demo's loud moments go over full scale without the limiter
                peak = float(np.abs(a1).max())
                results.add(f"demo {backend}: limiter keeps the peak below full scale",
                            "PASS" if peak <= LIMITER_CEILING + 1e-3 else "FAIL", "peak %.3f (ceiling %.2f)" % (peak, LIMITER_CEILING))
            if backend in NOT_GOLDEN:
                # randomised ray tracing: neither bit-exact nor golden
                captures[backend] = (a1, rate)
                continue
            if args.repeat:
                _, _, d2, _ = capture_demo(args, work, backend, 2)
                results.add(f"demo determinism {backend}", "PASS" if d1 == d2 else "FAIL",
                            "" if d1 == d2 else f"{d1} != {d2}")
            check_golden(results, golden, f"demo/{backend}", d1, args.update_golden)
            captures[backend] = (a1, rate)
        except Exception as e:  # noqa: BLE001 - report and continue
            results.add(f"demo capture {backend}", "FAIL", str(e))

    if "base" not in captures:
        return
    a, ra = captures["base"]
    for other in captures:
        if other == "base":
            continue
        b, rb = captures[other]
        # HRTF legitimately changes per-ear levels and spectra; only the
        # stereo-pan variant is held to the tight A/B limits
        corr_min, level_max = (AB_HRTF_MIN_ENVELOPE_CORR, AB_HRTF_MAX_LEVEL_DIFF_DB) if other != "spatial" \
            else (AB_MIN_ENVELOPE_CORR, AB_MAX_LEVEL_DIFF_DB)
        if other in NOT_GOLDEN:
            corr_min, level_max = AB_REFL_MIN_ENVELOPE_CORR, AB_REFL_MAX_LEVEL_DIFF_DB
        ea, eb = envelope(a, ra), envelope(b, rb)
        m = min(len(ea), len(eb))
        corr = min(np.corrcoef(ea[:m, c], eb[:m, c])[0, 1] for c in range(2))
        results.add(f"A/B base vs {other}: envelope correlation (timing and dynamics)",
                    "PASS" if corr >= corr_min else "FAIL", "%.3f (min %.2f)" % (corr, corr_min))
        diffs = [20 * np.log10(np.sqrt((b[:, c] ** 2).mean()) / np.sqrt((a[:, c] ** 2).mean())) for c in range(2)]
        worst = max(abs(d) for d in diffs)
        results.add(f"A/B base vs {other}: loudness", "PASS" if worst <= level_max else "FAIL",
                    "L %+.2f dB, R %+.2f dB (max %.1f)" % (diffs[0], diffs[1], level_max))
        dur = abs(len(a) / ra - len(b) / rb)
        results.add(f"A/B base vs {other}: duration", "PASS" if dur < 0.05 else "FAIL", "%.3f s apart" % dur)


# ---------------------------------------------------------------------------

def main():
    global BASEGAME, POSITIONAL_SOUND
    # this host's own build, not find_engine's search: the golden tables are kept per build
    build, engine = host_build()
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--engine", default=engine, help=f"client binary (default: this host's release build, {engine})")
    ap.add_argument("--basepath", default=os.environ.get("Q3_BASEPATH", os.path.expanduser("~/Downloads/q3a")),
                    help="directory containing baseq3/ with retail pak files (env Q3_BASEPATH)")
    ap.add_argument("--workdir", help="where to put engine home dirs and captures (default: temporary)")
    ap.add_argument("--only", choices=("positional", "motion", "distance", "occlusion", "reflection", "field", "imagesource", "pathing", "width", "speakers", "cost", "demo", "pull", "latency", "lead"),
                    help="run one test group")
    ap.add_argument("--repeat", action="store_true", help="capture each demo twice to check determinism")
    ap.add_argument("--update-golden", action="store_true", help="record current outputs as golden")
    ap.add_argument("--no-golden", action="store_true",
                    help="don't check the golden hashes (renders of the retail sound): for other game data")
    ap.add_argument("--basegame", default=BASEGAME,
                    help="the base game folder under --basepath (fs_basegame); other than baseq3, the data is used as it is")
    ap.add_argument("--sound", default=POSITIONAL_SOUND,
                    help="the sound the tests play, a path in the game data (default the retail footstep, %(default)s)")
    ap.add_argument("--json", help="write every result row here (name, status, detail)")
    ap.add_argument("--steamaudio", default=os.environ.get("STEAMAUDIO_LIB"),
                    help="path to libphonon.so, libphonon.dylib or phonon.dll; adds the spatial-hrtf variant (env STEAMAUDIO_LIB)")
    ap.add_argument("--hrtf-data", default=os.environ.get("HRTF_DATA", SHIPPED_HRTF),
                    help="HRTF tables (.hrtf, tools/audio/hrtf_cook.py) for the spatial-voice and spatial-hoa5 "
                         "variants: the engine's own renderers (s_hrtfRenderer voice and hoa5), without Steam Audio "
                         "(env HRTF_DATA; default the shipped tables, data/hrtf/sadie2-d1-48k.hrtf, which the goldens "
                         "are for; an empty value runs without tables)")
    ap.add_argument("--hrtf-file", default=os.environ.get("HRTF_FILE"),
                    help="full-sphere SOFA file; adds the spatial-sofa variant (needs --steamaudio, env HRTF_FILE). "
                         "The goldens are for SADIE II's D1_48K_24bit_256tap_FIR_SOFA.sofa as downloaded, not a cooked copy")
    ap.add_argument("--keep", action="store_true", help="keep AVI captures")
    ap.add_argument("--timeout", type=int, default=600)
    ap.add_argument("--lead-seconds", type=int, default=300, help="measured play per setting in the lead test")
    args = ap.parse_args()
    BASEGAME, POSITIONAL_SOUND = args.basegame, args.sound

    if not os.path.exists(args.engine):
        sys.exit(f"engine not found: {args.engine} (build it with make)")
    if args.update_golden and (args.no_golden or BASEGAME != "baseq3" or POSITIONAL_SOUND != ap.get_default("sound")):
        sys.exit("--update-golden records the retail data's renders: not with --no-golden, --basegame or --sound")
    if BASEGAME == "baseq3":
        if not os.path.exists(os.path.join(args.basepath, "baseq3", "pak0.pk3")):
            sys.exit(f"no baseq3/pak0.pk3 under {args.basepath}")
    else:
        game = os.path.join(args.basepath, BASEGAME)
        if not os.path.isdir(game) or not any(f.endswith(".pk3") for f in os.listdir(game)):
            sys.exit(f"no pk3 in {game}")

    work = args.workdir or tempfile.mkdtemp(prefix="q3e-audio-")
    os.makedirs(work, exist_ok=True)
    print(f"work dir: {work}")
    print(f"build: {build} (golden table)")
    if BASEGAME == "baseq3":
        args.basepath = retail_base(args.basepath, work)
    # offscreen where it works, else SDL's default driver: a 320x240 window
    # for each run (run_engine keeps it out of fullscreen) (#304)
    args.video_driver = headless_video_driver(args.engine, args.basepath, os.path.join(work, "video-probe"),
                                              ["+set", "fs_basegame", BASEGAME] if BASEGAME != "baseq3" else [])

    if args.steamaudio:
        if not os.path.exists(args.steamaudio):
            sys.exit(f"Steam Audio library not found: {args.steamaudio}")
        def hrtf_variant(sofa, reflections):
            return ["+set", "s_backend", "spatial", "+set", "s_spatialHRTF", "1",
                    "+set", "s_steamAudioLib", os.path.abspath(args.steamaudio), "+set", "s_hrtfRenderer", "steamaudio",
                    "+set", "s_reflectionDecoder", "steamaudio", "+set", "s_pathingEngine", "steamaudio",
                    # Steam Audio's reflections, early part included, which are no longer the default (#340)
                    "+set", "s_reflectionEngine", "steamaudio", "+set", "s_reflectionEarly", "steamaudio",
                    "+set", "s_hrtfFile", sofa, "+set", "s_reflections", str(reflections)]
        VARIANTS["spatial-hrtf"] = hrtf_variant("", 0)
        sofa = ""
        if args.hrtf_file:
            if not os.path.exists(args.hrtf_file):
                sys.exit(f"HRTF file not found: {args.hrtf_file}")
            sofa = os.path.abspath(args.hrtf_file)
            VARIANTS["spatial-sofa"] = hrtf_variant(sofa, 0)
        VARIANTS[REFL_VARIANT] = hrtf_variant(sofa, 1)
        VARIANTS[REFL3_SA_VARIANT] = VARIANTS[REFL_VARIANT] + ["+set", "s_reflectionDecoder", "steamaudio", "+set", "s_reflectionOrder", "3"]
        VARIANTS[PATH_ENGINE_VARIANT] = VARIANTS[REFL_VARIANT] + ["+set", "s_pathingEngine", "engine"]
        if args.hrtf_data:
            VARIANTS[REFL_MAGLS_VARIANT] = VARIANTS[REFL_VARIANT] + [
                "+set", "s_reflectionDecoder", "magls", "+set", "s_hrtfData", os.path.abspath(args.hrtf_data)]
            VARIANTS[REFL3_VARIANT] = VARIANTS[REFL_MAGLS_VARIANT] + ["+set", "s_reflectionOrder", "3"]
    else:
        print("note: no --steamaudio given, Steam Audio's HRTF not tested")
    if args.hrtf_data:
        if not os.path.exists(args.hrtf_data):
            sys.exit(f"HRTF tables not found: {args.hrtf_data}")
        for variant, (renderer, _) in OWN_RENDERERS.items():
            # no pathing and no reflections: the renderers alone
            VARIANTS[variant] = ["+set", "s_backend", "spatial", "+set", "s_spatialHRTF", "1",
                                 "+set", "s_steamAudioLib", "", "+set", "s_reflections", "0", "+set", "s_pathing", "0",
                                 "+set", "s_hrtfRenderer", renderer, "+set", "s_hrtfData", os.path.abspath(args.hrtf_data)]
        # Steam-free: the engine's renderer and its own pathing, deterministic, so it has goldens
        VARIANTS[PATHS_VARIANT] = VARIANTS["spatial-hoa5"] + ["+set", "s_pathing", "1", "+set", "s_pathingEngine", "engine"]
        # Steam-free reflections: the engine's late tail (#17), each variant
        # naming its rooms' model, since the default is field (#267), and
        # with no image sources, as their goldens were recorded before
        # imagesource became the default (#340)
        engine_tail = VARIANTS["spatial-hoa5"] + ["+set", "s_reflections", "1", "+set", "s_reflectionEngine", "engine",
                                                  "+set", "s_reflectionEarly", "none"]
        VARIANTS[REFL_ENGINE_VARIANT] = engine_tail + ["+set", "s_reflectionTail", "estimate"]
        VARIANTS[REFL_FIELD_VARIANT] = engine_tail + ["+set", "s_reflectionTail", "field"]
        # the reflections as they are by default (#340), pinning none of their
        # own cvars: the field tail, the image sources and the early fill
        VARIANTS[REFL_DEFAULT_VARIANT] = VARIANTS["spatial-hoa5"] + ["+set", "s_reflections", "1"]

    golden_file, golden = ({}, NoGolden()) if args.no_golden else load_golden(build)
    results = Results()
    if args.hrtf_data:
        # the own renderers' goldens hold only for these tables: when they differ, so do those
        check_golden(results, golden, "hrtf-data", tables_digest(args.hrtf_data), args.update_golden)
    if "spatial-sofa" in VARIANTS:
        # likewise spatial-sofa's goldens hold only for this SOFA file: SADIE's
        # as downloaded, not a cooked one (#280)
        check_golden(results, golden, "hrtf-file", md5(args.hrtf_file), args.update_golden)
    # reflections don't change the direct path these test
    # spatial-paths differs from spatial-hoa5 only by its pathing, which the
    # direct-sound tests don't run: it has the demo and the pathing test;
    # the engine's tails (spatial-refl-engine, -field, -default) likewise by their reflections: the demo and the reflection test
    direct_variants = [v for v in VARIANTS if v not in ("base", PATHS_VARIANT) + ENGINE_TAIL_VARIANTS + NOT_GOLDEN]
    if args.only in (None, "positional"):
        test_default_tables(args, work, results)
        for variant in direct_variants:
            test_positional(args, work, results, golden, variant)
    if args.only in (None, "motion"):
        # stereo panning has no interaural delay to follow
        for variant in [v for v in direct_variants if v != "spatial"]:
            test_motion(args, work, results, variant)
    if args.only in (None, "distance"):
        for variant in direct_variants:
            test_distance(args, work, results, variant)
    if args.only in (None, "occlusion"):
        for variant in direct_variants:
            test_occlusion(args, work, results, golden, variant)
        test_door(args, work, results, "spatial")
        test_trigger(args, work, results, "spatial")
    refl_variants = [v for v in REFL_VARIANTS if v in VARIANTS]
    if args.only in (None, "reflection"):
        for variant in refl_variants + [v for v in (REFL3_SA_VARIANT, REFL3_VARIANT) + ENGINE_TAIL_VARIANTS if v in VARIANTS]:
            test_reflections(args, work, results, variant, build)
        if REFL_FIELD_VARIANT in VARIANTS:
            test_room_rays(args, work, results)
        if REFL_VARIANT in VARIANTS and REFL3_SA_VARIANT in VARIANTS:
            test_steam_decoder_order3(work, results, build)
            test_steam_decoder_sides(args, work, results)
        if REFL_VARIANT in VARIANTS:
            test_reflection_order(args, work, results)
            test_reflection_borrow(args, work, results)
            test_reflection_lane(args, work, results)
        if REFL_ENGINE_VARIANT in VARIANTS or REFL_VARIANT in VARIANTS:
            test_local_sounds(args, work, results)
    if args.only in (None, "field"):
        test_reflection_field(args, work, results, golden)
    if args.only in (None, "imagesource"):
        test_imagesource_box(args, work, results)
        test_imagesource_air(args, work, results)
        test_imagesource_mover(args, work, results)
        test_imagesource_faces(args, work, results)
        test_imagesource_gate(args, work, results)
        test_imagesource_ab(args, work, results)
        test_imagesource_fill(args, work, results)
        test_imagesource_fill_direction(args, work, results)
        test_imagesource_fill_order3(args, work, results)
        test_imagesource_door(args, work, results)
    if args.only in (None, "pathing"):
        for variant in refl_variants + [v for v in ENGINE_PATH_VARIANTS if v in VARIANTS]:
            test_pathing(args, work, results, variant)
        if PATHS_VARIANT in VARIANTS:
            test_pathing_demo(args, work, results, PATHS_VARIANT)
            test_pathing_capture_clock(args, work, results, PATHS_VARIANT)
            test_pathing_door(args, work, results)
            test_pathing_pads(args, work, results)
            test_pathing_bobbing(args, work, results)
        if REFL_VARIANT in VARIANTS:
            test_path_compare(args, work, results)
    if args.only in (None, "width"):
        test_width(args, work, results)
    if args.only in (None, "speakers"):
        test_speakers(args, work, results)
        test_speaker_kinds(args, work, results)
        test_level_key(args, work, results)
    if args.only in (None, "cost"):
        test_cost(args, work, results)
    if args.only in (None, "demo"):
        test_demo(args, work, results, golden)
    if args.only in (None, "pull"):
        test_pull(args, work, results, golden)
    if args.only in (None, "latency"):
        test_latency(args, work, results, golden)
    if args.only == "lead":
        test_lead(args, work, results)

    if args.update_golden:
        with open(GOLDEN, "w") as f:
            json.dump(golden_file, f, indent=2, sort_keys=True)
            f.write("\n")

    if args.json:
        results.write_json(args.json)
    failed = results.failed
    print(f"\n{len(results.rows) - len(failed)} ok, {len(failed)} failed")
    if not args.workdir:
        shutil.rmtree(work, ignore_errors=True)
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
