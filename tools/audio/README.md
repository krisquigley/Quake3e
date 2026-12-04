# Audio tools

## bandwidth_extend.py

Adds high-frequency content to 22 kHz sounds with
[AudioSR](https://github.com/haoheliu/versatile_audio_super_resolution) (MIT),
adds bass to thin sounds, and writes a 48 kHz pk3 that overrides the
originals. Processed id Software sounds are for personal use only.

- **Top end:** below the crossover (the top of the original's recorded band,
  found against the 8/16-bit quantisation floor) the original is kept; only
  AudioSR's new band above it is mixed in, level-matched over the highest
  octave the original has and gated by the original's envelope.
- **Bass:** a subharmonic synthesiser (no ML): the lowest strong octave
  below 1.3 kHz is band-passed, halved in frequency with a zero-crossing
  flip-flop, shaped by that band's envelope and mixed back in. The amount
  depends on the sound's path (`bass_amount`): footsteps −8 dB, weapons
  and impacts −10 dB, world/items −14 dB, none for voices, announcer and UI,
  and none for sounds already holding ≥20% of their energy below 60 Hz.
  Where the extra bass would clip, the sound is turned down by up to 2 dB
  and then only the bass is limited.
- **Peaks:** many retail sounds (announcer especially) are clipped at full
  scale, and resampling plus the new top end overshoot that by up to 9 dB,
  so a 10 ms look-ahead limiter turns down just the peaks (ceiling −0.2 dB)
  instead of the whole sound. Loudness stays within ±3 dB of the original
  (median −0.1 dB).

## Generating the higher-quality sounds

You need your own copy of Quake III Arena (`baseq3/pak0.pk3` to `pak8.pk3`)
and a GPU that PyTorch supports (CUDA or ROCm). Without a GPU, `--no-sr`
still adds bass in seconds, but the top end is not extended.

**1. Set up AudioSR** in its own environment, outside the repo (Python 3.11):

```
python3.11 -m venv ~/audiosr-venv
~/audiosr-venv/bin/pip install torch torchaudio torchvision   # use the index for your GPU, see pytorch.org
~/audiosr-venv/bin/pip install --no-deps audiosr==0.0.7
~/audiosr-venv/bin/pip install tqdm pyyaml einops chardet "numpy==1.26.4" soundfile "librosa==0.9.2" scipy pandas \
    unidecode "torchlibrosa>=0.0.9" "transformers==4.30.2" "huggingface_hub<0.26" progressbar ftfy timm \
    phonemizer matplotlib
```

AMD Strix Halo (gfx1151): PyTorch wheels from `https://rocm.nightlies.amd.com/v2/gfx1151/`.
The first run downloads the AudioSR model weights from Hugging Face.

**2. Extract the game's sounds.** Later pk3s override earlier ones, as in
the game. By default this includes sounds from any custom maps in that
directory; `--retail` takes only id's pak0–pak8 (598 sounds):

```
python3 tools/audio/extract_sounds.py --retail /path/to/quake3/baseq3 ~/q3-sounds
```

**3. Process them.** About 15 s per sound on a Radeon 8060S, so ≈2.5 h for
all ~600; it can be stopped and restarted, and picks up where it left off:

```
~/audiosr-venv/bin/python tools/audio/bandwidth_extend.py ~/q3-sounds ~/zz-hd-sounds.pk3
```

**4. Install** the pack into your home `baseq3` (it sorts after the retail
paks, so it overrides their sounds):

```
cp ~/zz-hd-sounds.pk3 ~/.q3a/baseq3/          # Linux; on Windows, your Quake3e home or install baseq3
```

Then play with the spatial backend, e.g. `+set s_steamAudioLib <path to libphonon> +set s_hrtfFile <SOFA file> +s_profile reflections`.
Remove the pk3 to go back to the original sounds. Use the pack on servers with
`sv_pure 0` (pure servers only allow their own paks). The processed sounds are
derived from id Software's assets: keep them for personal use and don't
redistribute them.

## Options and details

```
bandwidth_extend.py <dir> zz-hd-sounds.pk3 [--work dir] [--no-sr] [--no-bass] [--device cpu] [--steps 50]
```

Each result is cached in the
work directory (default `<pk3 name>-work`), so an interrupted run picks up
where it stopped; delete it to reprocess. Rerunning with a warm cache only
redoes bass and peaks (seconds). `--no-sr` doesn't run AudioSR: it uses whatever earlier runs cached and plain
48 kHz for the rest, so you can build a playable pack now and fill in the top end later.

A CSV report is written next to the pk3.

Long sounds are given to AudioSR in 5.12 s windows that overlap by 0.5 s and are
crossfaded. Its cost grows much faster than the clip length, and one huge job
on an integrated GPU (e.g. Strix Halo) starves the desktop's graphics queue: the
kernel logs `ring gfx_0.0.0 timeout` and the desktop can freeze. If a window has
too little high-frequency content for AudioSR, that window keeps the original.

If the desktop still stutters while it runs, leave some of the GPU free with
`HSA_CU_MASK=0:0-27` (ROCm; uses 28 of 40 compute units, ≈15% slower), or run it
while you're away from the desktop. `--device cpu` avoids the GPU but is about
50 times slower (≈14 min per sound on 32 threads).

## hrtf_cook.py

The HRTF cooker (#8). Reads a SimpleFreeFieldHRIR SOFA file; the output's
extension picks what it writes:
- `.sofa`: a copy for Steam Audio (`s_hrtfFile`);
- `.hrtf`: tables for the engine's own renderers (#9 onwards).

Both outputs share the processing in `hrtf_dsp.py`: minimum-phase HRIRs with
the magnitude smoothed over 1/3 octave (`--smooth`, 0 for none), per-ear
delays that keep the input's low-frequency ITD (GCC-PHAT below 1.5 kHz),
and no common onset delay.

```
python3 tools/audio/hrtf_cook.py D1_48K_24bit_256tap_FIR_SOFA.sofa D1_cooked.sofa --report cook.json
python3 tools/audio/hrtf_cook.py D1_48K_24bit_256tap_FIR_SOFA.sofa D1.hrtf --report tables.json
```

Needs Python 3 with numpy and h5py, and scipy for `.hrtf`; tested with
numpy 2.2.6, h5py 3.16.0 and scipy 1.15.3.

### For Steam Audio (.sofa)

The copy's HRIRs keep the input's length, and each ear starts 2 samples plus
half the largest ITD in. With `s_hrtfInterpolation nearest` the engine then
renders the full ITD with smoothed spectra; Steam Audio's bilinear
interpolation removes most of the ITD whatever the file.

For SADIE II D1 at 48 kHz:
- the ITD at 90 degrees is -794 us, and cooking keeps every direction's ITD
  within 5.2 us (RMS 1.4 us);
- the first arrival moves from sample 83.84 to sample 2.00, so every sound
  reaches the ear 1.70 ms sooner;
- `s_spatialSweepTest` (yaw at 90 deg/s, nearest) measures an ITD 95th
  percentile of 788 us, against 786 us for the original file.

The launcher's "Smooth the HRTF file" option (on by default) cooks the chosen SOFA file this way into `build/hrtf/` before the first launch and loads the copy.

### Tables for the engine's renderers (.hrtf)

**The shipped tables** (#340): `data/hrtf/sadie2-d1-48k.hrtf` is SADIE II D1's
`D1_48K_24bit_256tap_FIR_SOFA.sofa` as downloaded (Zenodo 12092466, V2-2),
cooked with the defaults. It is `s_hrtfData`'s default, the build installs
it into `baseq3/hrtf/`, and the audio harness plays it (`--hrtf-data`'s
default), so every build's goldens are of the same bytes. When the cooker or
the table format changes what it makes, cook it again and record the goldens
that play it on each build:

```
python3 tools/audio/hrtf_cook.py D1_48K_24bit_256tap_FIR_SOFA.sofa data/hrtf/sadie2-d1-48k.hrtf
python3 tests/audio/check_shipped_hrtf.py <a fresh cook>   # what CI checks
```

Update the cook date in `data/hrtf/NOTICE` with it. The file is about
10.6 MB, and git keeps each version. The HRIRs and the decoders go through
the platform's FFT, BLAS and LAPACK, so a cook on another machine can
differ from the shipped file in their last bits (#343); CI's check allows
that, and the shipped file is what every build plays.

The measured directions, their minimum-phase HRIRs with no delay (128 taps,
`--taps`), the per-ear delays, and a triangulation of the directions
(`hrtf_grid.py`) with a lookup table. Four or more directions on one circle,
such as two azimuths at two elevations of a grid, can be split into
triangles more than one way; each such group is split from its
lowest-indexed direction, so the same set gives the same triangles whatever
its rounding or platform. The directions, the triangles' inverses and the
cell table are worked out with correctly rounded arithmetic alone, so they
have the same bits on every platform too (#320;
`tests/audio/run_cooker_tests.py`). The HRIRs and the Ambisonics decoders
don't yet: they come from FFTs and linear algebra whose last bits depend on
the platform's libraries (#343). A renderer plays direction d (a unit vector in the listener's frame: forward,
left, up) as follows:

1. Start from the cell table's triangle for d (cell row `floor(elevation +
   90)`, 179 at the top; column `floor(azimuth)` with azimuth from 0 to 360
   degrees counter-clockwise from the front), or from the triangle the voice
   used last.
2. Walk: g = TINV[t] d. While the smallest g is below -1e-4, step to the
   triangle across the edge opposite that vertex (TNBR[t][k]) and recompute.
   From the cell table this takes at most 4 steps for SADIE II D1 and H4.
3. Weights w = g / (g0 + g1 + g2). The HRIR pair is the weighted sum of the
   three directions' HRIRs, and each ear's delay the weighted sum of their
   delays.
4. Delay each ear by its delay (fractional, in samples at the file's rate)
   and filter it by its HRIR. The smallest delay in the file is 0, so the
   delay line's own latency adds to every delay.

The file also holds Ambisonics binaural decoders at orders 1, 3 and 5, for
the order-5 renderer of direct sounds (#10) and for reflections (#11), and
the diffuse-field interaural coherence per ERB band, for the reflections'
tail (#11). `hrtf_magls.py` designs them from the cooked set itself, the
minimum-phase HRIRs with their delays, so that every renderer approximates
one set:
- weighted least squares below `--transition` (default 1.5 kHz, the top of
  the band the cooker measures the ITD in), phase included, so the low band
  keeps the ITD; each direction weighs the area of its spherical Voronoi
  cell;
- magnitude least squares (MagLS) above it, after Schörkhuber, Zaunschirm
  and Höldrich 2018. Each frequency takes the phase that the decoder of the
  frequency below gives at each direction, advanced by the delay of the head
  centre (half way between the ears' delays). Without the advance the high
  band's group delay falls to 0 and half of it lands before the filter's
  start;
- a 2 × 2 matrix per frequency that makes the decoders' interaural
  covariance in a diffuse field equal the cooked set's, with the least
  change to the decoders (Zaunschirm, Schörkhuber and Höldrich 2018);
- 128 taps (`--decoder-taps`), designed on a 512-point FFT, cut at sample
  0 and at the last tap. The decoders come out `DLAT` = 8 samples later than
  the HRIRs with their delays (0.17 ms at 48 kHz), the same as the voice
  renderer's fractional-delay kernel, so both renderers play a sound at the
  same time.

Ambisonics in the engine follow `sh.py`: real spherical harmonics in ACN
order with N3D normalisation and no Condon-Shortley phase, in the tables'
frame (x forward, y left, z up). A plane wave from direction d is the signal
times Y(d), so W carries it at gain 1. A decoder's output for one ear is the
sum over channels c of channel c convolved with `DECn`[c][ear].

The file is little-endian (`hrtf_tables.py` writes and reads it):

| Field | Type | Meaning |
|---|---|---|
| magic | char[4] | `Q3HT` |
| version | uint32 | 1 |
| rate | uint32 | sample rate in Hz |
| chunks | uint32 | number of chunks that follow |

Each chunk:

| Field | Type | Meaning |
|---|---|---|
| id | char[4] | below |
| size | uint32 | bytes that follow in the chunk, a multiple of 4 |
| type | uint32 | 1 float32, 2 int32, 3 UTF-8 text |
| ndim | uint32 | number of dimensions |
| dims | uint32[ndim] | row-major; for text, the byte count |
| data | | text is padded with zero bytes to a multiple of 4 |

A reader skips chunks it does not know, so chunks are added without a new
version. Version 1 has (n directions, t triangles, b bands):

| Id | Type | Shape | Contents |
|---|---|---|---|
| `NOTE` | text | | what the file was cooked from and how, and the measured set's licence |
| `DIRS` | float32 | n × 3 | measured directions, unit vectors: forward, left, up |
| `HRIR` | float32 | n × 2 × taps | minimum-phase HRIRs, left then right, with no delay |
| `DLAY` | float32 | n × 2 | per-ear delay in samples, left then right; the smallest is 0 |
| `TRIS` | int32 | t × 3 | triangles of directions, counter-clockwise seen from outside |
| `TNBR` | int32 | t × 3 | the triangle across the edge opposite each vertex |
| `TINV` | float32 | t × 3 × 3 | inverse of the matrix whose columns are the triangle's directions |
| `CELL` | int32 | 180 × 360 | a triangle holding the centre of each 1 × 1 degree cell, by elevation then azimuth |
| `DEC1` | float32 | 4 × 2 × dtaps | order-1 binaural decoder: channel (ACN, N3D), ear, tap |
| `DEC3` | float32 | 16 × 2 × dtaps | order-3 decoder, as `DEC1` |
| `DEC5` | float32 | 36 × 2 × dtaps | order-5 decoder, as `DEC1` |
| `DLAT` | int32 | 1 | samples the decoders add: a plane wave from a measured direction comes out `DLAY` + `DLAT` late |
| `COHR` | float32 | b × 3 | diffuse-field interaural coherence per ERB band from 50 Hz to 20 kHz: low edge (Hz), high edge (Hz), coherence |
| `NFRD` | float32 | nr | near field (#13): source distances in m from the head's centre, from 0.2 m to the set's own measurement distance (the last) |
| `NFTH` | float32 | nt | near field: angles in degrees between the source and the ear's axis, 0 to 180 |
| `NFLD` | float32 | nr × nt × 3 | near field: each ear's first-order shelf against the set's distance: gain at low frequencies (dB), at high frequencies (dB), corner (Hz) where the dB gain is half way |

### Near field (`nearfield.py`)

A source closer than the set's measurement distance (1.2 m for SADIE II)
changes each ear differently: the near ear gains level, most at low
frequencies, and the far ear loses it, most at high ones. `nearfield.py`
models this as a rigid sphere (Duda and Martens 1998), whose ratio near over
far for each ear (the distance variation function of Kan, Jin and van
Schaik 2009) is applied to the set's far-field HRIR. Each ratio is fitted with
a first-order shelf, within 1.1 dB from 0.2 m at every angle, and the cooker
writes the shelves for the set's own distance (`NFRD`, `NFTH`, `NFLD`). The
engine designs each ear's filter from them every block
(`code/client/snd_nearfield.c`).

In the engine it is `s_nearField` (off by default), with the voice and hoa5
renderers:
- **voice:** each ear's output goes through its shelf;
- **hoa5:** a near voice's shelved copy for each ear goes into a bus of that
  ear's own, decoded for that ear only.

At the set's distance the shelves are flat, so a voice moves in and out
without a step. `s_nearFieldMaxBoost` (default 9 dB) limits how much an ear
may gain. With SADIE II the near ear gains at most 6.3 dB, at 0.2 m, so the
limit only matters for sets measured further away. The harness's `distance`
group checks, with both renderers:
- **At 0.25 and 0.5 m,** each ear changes by its shelf at every placement,
  within 0.08 dB per octave from 250 Hz to 8 kHz.
- **At 2 m,** turning it on changes nothing.
- **A pass 1 m away,** which crosses 1.2 m twice, gains no ILD steps or
  block-boundary flux.

Checked against a measured set: the TH Köln near-field compilation of the
KU100, the head SADIE II's D1 is (Arend, Neidhardt and Pörschmann 2016;
Pörschmann, Arend and Neidhardt 2017; [Zenodo 4297951](https://zenodo.org/records/4297951),
CC BY 4.0, used here for the check only). Its horizontal circle, made from its
1.5 m set, every 5 degrees, interaural level difference RMS over third
octaves from 200 Hz to 16 kHz:

| Distance | far-field HRIR | with the shelves |
|---|---|---|
| 0.25 m | 7.2 dB (5.9 below 1.5 kHz) | 2.9 dB (1.0) |
| 0.5 m | 2.8 dB | 1.2 dB |
| 0.75 m | 1.4 dB | 0.7 dB |
| 1 m | 0.7 dB | 0.4 dB |

Over the full sphere (300 directions) at 0.5 m: 2.8 dB to 1.8 dB. Each ear's
spectrum comes closer too (2.2 dB RMS at 0.25 m, from 4.1 dB). Choosing each
ear's HRIR from its own direction to the source (parallax) did worse than the
shelves, and worse still with them; the interaural time difference changed by
none of the corrections tried, so the engine leaves it alone. To run the
check (`HRIR_CIRC360_SOFA.zip` from the record, unpacked):

```sh
python3 tools/audio/nearfield.py --check NFHRIR_CIRC360_SOFA
```

The cooker reads the file back before it ends, and refuses to keep one that
does not read back identically. It reports (`hrtf_report.py`):
- the ITD of each measured direction as played (its HRIRs with its delays)
  against the measured ITD;
- ITD outliers: directions more than 150 us from the median of their
  neighbours, which a renderer would play as a jump;
- leave-one-out (every 10th direction) and leave-one-ring-out (each ring of
  equal elevation), each interpolated from the rest, against the nearest
  remaining direction: the ITD error, and the spectral distortion (RMS over
  ERB bands from 100 Hz to 18 kHz, both ears) against the left-out
  direction's own cooked HRIRs;
- the walk over the file's float32 tables from the cell table, and the
  energy of the minimum-phase HRIRs past `--taps`;
- each decoder, for a plane wave from every measured direction: the ITD
  error and the spectral distortion as above, and the energy that the cut at
  sample 0 removes; in a diffuse field, the error of the interaural
  coherence and of each ear's level per ERB band; and the ITD error and
  spectral distortion with the transition at 1, 1.5, 2 and 3 kHz;
- the diffuse-field coherence of the cooked set against the measured set's.

SADIE II at 48 kHz, 1/3-octave smoothing, 128 taps:

| | D1 (KU100) | H4 (human) |
|---|---|---|
| Directions, triangles | 8,802, 17,600 | 2,818, 5,632 |
| ITD at the measured directions: RMS / max | 1.6 / 5.2 us | 1.2 / 5.2 us |
| ITD outliers | 0 | 39: 28 at -75 degrees elevation, 8 at -65, 3 at -81 |
| Leave-one-out ITD error, RMS / max: triangle / nearest | 1.8 / 5 us, 7.7 / 122 us | 38.4 / 620 us, 48.7 / 727 us |
| Leave-one-ring-out ITD error, RMS / max: triangle / nearest | 8.1 / 42 us, 34.5 / 104 us | 53.9 / 573 us, 68.8 / 711 us |
| Leave-one-ring-out spectral distortion, mean: triangle / nearest | 0.85 dB, 1.12 dB | 1.23 dB, 1.81 dB |
| Energy past 128 taps, worst direction | -32.9 dB | -25.3 dB |
| Decoder ITD error, RMS / max: order 1, 3, 5 | 175 / 438, 14.0 / 36, 8.2 / 31 us | 204 / 831, 68.8 / 641, 56.2 / 578 us |
| Decoder spectral distortion, mean / 95%: order 1, 3, 5 | 3.42 / 6.27, 1.88 / 3.82, 1.20 / 2.52 dB | 5.72 / 14.6, 3.57 / 10.9, 2.57 / 8.72 dB |
| Decoder diffuse-field coherence error, largest: order 1, 3, 5 | 0.107, 0.013, 0.016 | 0.049, 0.018, 0.016 |
| Decoder diffuse-field level error, largest: order 1, 3, 5 | 0.60, 0.22, 0.26 dB | 0.37, 0.21, 0.21 dB |
| Order-5 energy before sample 0, mean / worst direction | -30.0 / -22.9 dB | -29.9 / -23.6 dB |
| Diffuse-field coherence at 250, 500, 1000 Hz | 0.57, 0.06, -0.01 | 0.55, 0.06, -0.06 |

H4's large errors are all below -45 degrees. At -65 and -75 degrees its
measured ITD departs from both neighbouring rings and from the mirror
direction on the other side (az 283.3, el -64.8: +1013 us; az 77.5, el
-64.8: -271 us), and no band limit of the GCC removes it, so the cooker
reports those directions. It does not repair them. The decoders, which
change slowly with direction, do not follow them either: below -45 degrees H4's order-5
ITD error is 115 us RMS, against 11 to 18 us in the other regions.

The decoders' settings come from the report, for D1:
- Transition: at 1 kHz the low band no longer holds the ITD (order 5:
  63 us RMS); at 2 and 3 kHz the ITD gains 2 us while the spectral
  distortion grows (order 3: 1.99 and 2.29 dB, against 1.88 at 1.5 kHz).
- Latency: with 0 samples the order-5 decoder's ITD error is 16.6 us RMS and
  its coherence error 0.064, against 8.2 us and 0.016 at 8 samples; 16
  samples gains less than 1 us.
- Length: 256 taps change order 5's ITD error from 8.2 to 6.5 us RMS and
  its spectral distortion by 0.01 dB, at twice the convolution's cost.
- Order 1 holds no ITD above about 600 Hz at any transition. Its coherence
  and level in a diffuse field, which the reflections' tail depends on, are
  within 0.11 and 0.6 dB.

### Sparse and dense sets (`--upsample`, `--decimate`)

`hrtf_sparse.py` gives the cooker two options for `.hrtf` tables, one at a
time:

```sh
python3 tools/audio/hrtf_cook.py sparse.sofa sparse.hrtf --upsample 2000   # add the directions of a 2,000-point grid
python3 tools/audio/hrtf_cook.py D1_48K_24bit_256tap_FIR_SOFA.sofa D1-thin.hrtf --decimate 1,10   # dB, us
```

`--upsample N` is for sets measured at few directions. The tables keep the
measured directions and add those of an N-point near-uniform grid
(spherical Fibonacci) further than half its spacing from any of them. A new
direction's HRIRs blend the measured ones round it, as the voice renderer
would. Every direction's ITD comes from a spherical-harmonic (SH) fit of the
measured ITDs, at the highest order the set supports (1.5 directions per
term, order 15 at most). Onset-based time alignment interpolates the arrival
times in SH in the same way (Arend, Brinkmann and Pörschmann 2021, JAES
69(1/2), section 2.1).

That paper's method SH-interpolates the time-aligned spectra too. Here the
HRIRs are minimum phase, so already time-aligned, and SH interpolation of
their spectra did worse than the blend. This was measured with a one-off
script on SADIE II D1, thinned to the directions nearest a Fibonacci grid
and scored at 1,000 held-out measured directions. Each was compared with
the cooked HRIRs (spectral distortion, SD, as in the report) and the
measured ITD:

| Directions (SH order) | Blend: SD mean / 95% | SH, complex | SH, log magnitude | SH, magnitude-corrected (MCA) | Blend: ITD RMS | SH ITD: RMS |
|---|---|---|---|---|---|---|
| 26 (3) | 1.53 / 2.87 dB | 2.00 / 3.56 | 1.74 / 2.91 | 1.73 / 2.90 | 34.7 µs | 14.6 µs |
| 54 (5) | 1.31 / 3.23 dB | 1.58 / 3.44 | 1.42 / 2.85 | 1.40 / 2.85 | 17.5 µs | 10.4 µs |
| 96 (7) | 0.97 / 2.24 dB | 1.16 / 2.37 | 1.05 / 2.07 | 1.03 / 2.04 | 10.5 µs | 6.7 µs |
| 150 (9) | 0.76 / 1.86 dB | 0.94 / 2.06 | 0.93 / 1.97 | 0.89 / 1.90 | 7.3 µs | 4.9 µs |
| 216 (11) | 0.66 / 1.84 dB | 0.79 / 1.94 | 0.79 / 1.86 | 0.76 / 1.78 | 5.5 µs | 4.4 µs |
| 383 (15) | 0.50 / 1.68 dB | 0.58 / 1.54 | 0.61 / 1.61 | 0.58 / 1.58 | 3.8 µs | 3.7 µs |

- **MCA** is the magnitude correction of Arend, Pörschmann, Weinzierl and
  Brinkmann 2023 (IEEE/ACM TASLP 31): ERB band levels interpolated, applied
  above the aliasing frequency N c / (2π r), with r = 9.19 cm.
- **SH below that frequency with the blend above** came within 0.05 dB of
  the blend alone.

So the option gains on the ITD, not the spectra. The decoders gain too. They
are designed from the set's directions, and an order-5 decoder has 36
channels to fit. Order 5, at the same 1,000 held-out directions:

| Directions | Decoder from the set as it is | From the set upsampled to 2,000 |
|---|---|---|
| 21 | 4.70 dB SD mean, 183 µs ITD RMS | 2.14 dB, 25.2 µs |
| 49 | 2.11 dB, 12.1 µs | 1.60 dB, 11.3 µs |
| 83 | 1.72 dB, 10.5 µs | 1.50 dB, 11.6 µs |
| 134 | 1.42 dB, 8.7 µs | 1.25 dB, 8.8 µs |
| 8,802 (all of D1) | 1.23 dB, 8.3 µs | |

The report (`sparse`) holds out every 10th measured direction and renders it
from the rest, as they are and upsampled. It also gives the decoders' errors
at the measured directions.

`--decimate DB,US` is for dense sets. It drops directions while every one
dropped, rendered from those kept as the voice renderer does, stays within
DB dB of its own spectrum (SD) and US µs of its own ITD:
- Rounds remove directions no two of which share a triangle, and keep those
  over a limit.
- When no round removes any more, every dropped direction is checked
  against the final set, and the worst over a limit come back until none
  is.
- The decoders and the coherence they keep are designed from the whole
  set; those designed from the thinned set measured 0.2 dB worse.
- The thinned set's delays are the whole set's, so its smallest may be a
  little above 0.

SADIE II D1 (8,802 directions):

| Limits | Kept | Every dropped direction: SD mean / 95% | ITD error RMS / max | Tables |
|---|---|---|---|---|
| 1 dB, 10 µs | 424 | 0.47 / 0.85 dB | 3.0 / 7.8 µs | 0.8 MB (10.6 MB whole) |
| 1.5 dB, 20 µs | 212 | 0.74 / 1.22 dB | 5.4 / 18.2 µs | |

The harness's placement checks pass with both kinds of table, in both
renderers.

### Licence

SADIE II is copyright the University of York under the Apache License 2.0,
stated in each SOFA file's `License` attribute. A cooked `.sofa` file is a
byte copy of the original with new HRIR values, so it keeps that attribute;
the processing is recorded in `<cooked file>.txt` beside it, because Steam
Audio 4.8.1's SOFA reader refuses a file whose attributes were rewritten
(h5py) or which was written anew (netCDF4). A `.hrtf` file carries the same
notice and licence text in its `NOTE` chunk. The shipped tables have the
record's `LICENSE.txt` and a `NOTICE` (copyright, what was changed, the
citation) beside them in `data/hrtf`, and the build installs all three; keep
them together. Cite the dataset when using it:
Armstrong, C., Thresh, L., Murphy, D. and Kearney, G. (2018). A perceptual
evaluation of individual and non-individual HRTFs: a case study of the
SADIE II database. Applied Sciences 8(11), 2029,
https://doi.org/10.3390/app8112029.

## Air absorption (`air.py`, #15)

With `s_airAbsorption 1`, every positioned sound goes through two equal
one-pole low-passes whose pole is set from its distance, so that together
they lose ISO 9613-1's loss at 10 kHz (20 °C, 50% humidity;
`code/client/snd_air.c`). ISO's loss in dB grows about as the square of the
frequency above 2 kHz, as a one-pole's does well below its corner, so the
pair follows it. `air.py` holds ISO 9613-1 (the harness's `distance` test
reads it there) and compares the pair with ISO's loss at 48 kHz, and with a
fourth band in occlusion's filter (splits at 500 Hz, 2 kHz and 6 kHz, each
band's gain fitted), as #15 first planned:

| Distance | two one-poles, to 11 kHz | four bands, to 11 kHz | two one-poles, to 16 kHz | four bands, to 16 kHz |
|---|---|---|---|---|
| 8 m (256 units) | 0.02 / 0.04 dB | 0.13 / 0.60 dB | 0.08 / 0.51 dB | 0.33 / 1.44 dB |
| 16 m | 0.05 / 0.12 dB | 0.25 / 1.14 dB | 0.21 / 1.29 dB | 0.62 / 2.67 dB |
| 32 m | 0.17 / 0.42 dB | 0.45 / 1.94 dB | 0.57 / 3.33 dB | 1.01 / 4.01 dB |
| 42 m (1,330 units) | 0.29 / 0.69 dB | 0.52 / 2.20 dB | 0.84 / 4.84 dB | 1.06 / 3.51 dB |

RMS / largest error from 200 Hz. The retail sounds are sampled at 22 kHz,
so the range to 11 kHz is theirs. At the game's ranges the effect is small:
at 1,000 units (31 m), 3.3 dB at 8 kHz and 0.9 dB at 4 kHz.

```sh
python3 tools/audio/air.py
```

## Measuring key-to-sound latency (`s_latencyTest`, #7)

This measures the whole chain, from pressing a key to the sound leaving the
headphones: the input, the frame the command runs in, the mixer, the device
period and everything the driver and the operating system buffer below it.
`s_info`'s `output:` line shows what the engine knows of the last part: the
device period, and the latency below the callback where the driver reports
it (`not reported by the driver` with SDL, whose API has no way to ask).

On Linux the SDL builds play through PipeWire where it runs (`s_driver
auto`, the default, or `pipewire`; `sdl` for SDL's own audio). PipeWire
reports its latency: the delay from the stream to the device, as the
server measures it. `s_driver auto` uses SDL when the `SDL_AUDIODRIVER`
environment variable names another driver than `pipewire`, as the test
scripts' `dummy` does. `pw-top` shows the quantum the graph runs at; the
engine asks for its period with `node.latency`, and a smaller one asked by
another client wins. When the PipeWire server restarts, the stream
reconnects within a second or so; VoIP's microphone still goes through
SDL. `s_pipewireLib` is read once, when the library first loads.

On macOS the SDL builds play through Core Audio (`s_driver auto`, the
default, or `coreaudio`; `sdl` for SDL's own audio), on the default output
device, with its IO buffer set to the engine's period. The latency it
reports is that buffer plus what the device reports below it: its safety
offset, its latency and its stream's. On a MacBook Pro's speakers that last
part is 798 frames (16.6 ms at 48 kHz), most of it the speakers' own
processing; headphones report their own. The engine's rate is kept, and Core
Audio converts only when the device runs at another (a startup line says
so); Audio MIDI Setup sets the device's rate. When the default output
device changes (headphones plugged in, say) or the device goes away, the
engine restarts its output on the new default device. As on Linux, `s_driver auto` uses SDL when `SDL_AUDIODRIVER`
names another driver than `coreaudio`, and VoIP's microphone goes through
SDL.

You need a microphone and anything that records it to a WAV file at 44.1 or
48 kHz, such as Audacity. A phone's voice recorder will do if it saves
uncompressed audio.

1. Use the spatial backend (`s_backend spatial`, any `s_profile` except
   `classic`; the command doesn't exist with the classic mixer). Use wired
   headphones. Bluetooth adds 100–300 ms of its own, which is worth
   measuring once but isn't the engine's.
2. Load any map, for example `\map q3dm1`, and stand still somewhere quiet.
3. In the console, bind a key with a clear mechanical click (a mechanical
   keyboard is best): `\s_latencyTest k`. The console prints which mixer
   path the click uses and the device period.
4. Set the level with the click itself, before recording: press the key and
   adjust the system or headphone volume. The click is a 2 ms burst fixed at
   -6 dBFS in both ears, whatever `s_volume` is, so turning the game's volume
   down doesn't make it quieter; start with the system volume low.
5. Put the microphone a few centimetres from the key, and hold one
   headphone cup against it as well, so both sounds reach the microphone
   at the same distance (sound takes about 0.03 ms per centimetre, so a few
   centimetres don't matter).
6. Start recording, then press the key about 20 times, a second or so
   apart. Stop recording.
7. In the recording, each press shows two sharp onsets: the key's
   mechanical click, then the headphone click. Zoom in and measure the
   interval from the first to the second, onset to onset, for each press.
   The key's onset is when it bottoms out; most keyboards send the press a
   little before that, so the result is a slight underestimate.
   Afterwards, `\unbind k` (the binding is saved with your config).
8. Note the median and the range over the presses. The range is mostly the
   frame the press lands in, plus the device period.
9. Repeat with `\com_maxfps 125` and `\com_maxfps 250`, and on each
   platform (Windows, Linux, macOS), with the mixer as it is by default
   (`s_spatialDriver auto`) and with `\s_spatialDriver push` followed by
   `\snd_restart` for comparison.

Record each result with: the platform and audio driver (`s_info`'s
`output:` line), the headphones, `com_maxfps`, the `s_profile`, the
`mixer:` line from `s_info`, and the median and range in ms.

For the harness, `s_latencyClick` also prints the capture frame when it runs
during video capture. The `latency` test group checks that the click starts
at the first sample of that block (`run_audio_tests.py --only latency`).
