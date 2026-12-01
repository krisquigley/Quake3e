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

The measured directions, their minimum-phase HRIRs with no delay (128 taps,
`--taps`), the per-ear delays, and a triangulation of the directions
(`hrtf_grid.py`) with a lookup table. A renderer plays direction d (a unit
vector in the listener's frame: forward, left, up) as follows:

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
version. Version 1 has (n directions, t triangles):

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
  energy of the minimum-phase HRIRs past `--taps`.

SADIE II at 48 kHz, 1/3-octave smoothing, 128 taps:

| | D1 (KU100) | H4 (human) |
|---|---|---|
| Directions, triangles | 8,802, 17,600 | 2,818, 5,632 |
| ITD at the measured directions: RMS / max | 1.6 / 5.2 us | 1.2 / 5.2 us |
| ITD outliers | 0 | 40: 29 at -75 degrees elevation, 8 at -65, 3 at -81 |
| Leave-one-out ITD error, RMS / max: triangle / nearest | 1.8 / 5 us, 6.8 / 68 us | 38.5 / 620 us, 47.4 / 727 us |
| Leave-one-ring-out ITD error, RMS / max: triangle / nearest | 8.1 / 42 us, 34.5 / 104 us | 53.7 / 573 us, 68.8 / 711 us |
| Leave-one-ring-out spectral distortion, mean: triangle / nearest | 0.85 dB, 1.12 dB | 1.23 dB, 1.81 dB |
| Energy past 128 taps, worst direction | -32.9 dB | -25.3 dB |

H4's large errors are all below -45 degrees. At -65 and -75 degrees its
measured ITD departs from both neighbouring rings and from the mirror
direction on the other side (az 283.3, el -64.8: +1013 us; az 77.5, el
-64.8: -271 us), and no band limit of the GCC removes it, so the cooker
reports those directions. It does not repair them.

### Licence

SADIE II is copyright the University of York under the Apache License 2.0,
stated in each SOFA file's `License` attribute. A cooked `.sofa` file is a
byte copy of the original with new HRIR values, so it keeps that attribute;
the processing is recorded in `<cooked file>.txt` beside it, because Steam
Audio 4.8.1's SOFA reader refuses a file whose attributes were rewritten
(h5py) or which was written anew (netCDF4). A `.hrtf` file carries the same
notice and licence text in its `NOTE` chunk. Cite the dataset when using it:
Armstrong, C., Thresh, L., Murphy, D. and Kearney, G. (2018). A perceptual
evaluation of individual and non-individual HRTFs: a case study of the
SADIE II database. Applied Sciences 8(11), 2029,
https://doi.org/10.3390/app8112029.
