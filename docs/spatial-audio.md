# Spatial audio

A guide to the spatial sound backend (`s_backend spatial`): what each stage does, the output drivers on each platform, how to set it up, and how to test it. The cvar reference at the end is generated from the code (`tools/docs/cvar_reference.py`), and the descriptions live in the code. The work is tracked in [#2](https://github.com/krisquigley/Quake3e/issues/2), and each stage names its own issue.

## Choosing a setting

`s_profile <name>` sets a group of cvars. `s_profile` on its own lists the groups and marks the one in use. The launcher's "Sound profile" option does the same.

| Profile | What it sets |
|---|---|
| `classic` | the original Quake 3 mixer (`s_backend base`) |
| `pan` | the new mixer, with stereo panning only |
| `hrtf` | 3D positioning with an HRTF, and occlusion; no reflections |
| `reflections-low`, `reflections`, `reflections-high` | the same, with reflections: the engine's (image sources, the early fill and the field tail, #340) at, in turn, more rays, more bounces, longer responses, more sound positions and more frequent updates; or Steam Audio's, with `s_reflectionEngine steamaudio` |

The stages below are cvars on top of a profile. A latched cvar takes effect at the next `snd_restart`. `s_info` prints what is running: the renderer, the reflections, the output driver and its period, the latency below the callback where the driver reports it, and the underruns.

## The stages

### The direct sound

Every mix block ([`s_spatialBlock`](#s_spatialblock) frames), each sound's direction from the listener is updated. Between the game's updates it glides ([`s_spatialGlide`](#s_spatialglide)). [`s_hrtfRenderer`](#s_hrtfrenderer) picks what turns it into the two ears:

- **`hoa5`** (the default; #10) encodes every sound into one order-5 Ambisonics bus of 36 channels. The bus is decoded once per block by the order-5 MagLS decoder of the HRTF tables ([`s_hrtfData`](#s_hrtfdata)). Its cost per sound is the lowest, so it costs least once there are more than about 14 sounds.
- **`voice`** (#9) gives each sound its own HRTF. It blends the three measured directions round the sound and moves each ear's delay sample by sample.
- **`steamaudio`** is Steam Audio's binaural effect, with the SOFA file of [`s_hrtfFile`](#s_hrtffile). [`s_hrtfInterpolation`](#s_hrtfinterpolation) applies to it.

If the chosen renderer can't run (`voice` and `hoa5` need the tables, `steamaudio` needs the library), another that can is used. [`s_spatialHRTF 0`](#s_spatialhrtf) pans left and right instead.

Optional cues, all off by default because they change how the game sounds:

- **Near field** ([`s_nearField`](#s_nearfield), #13). A sound nearer than the HRTF set's measurement distance (1.2 m for SADIE II) is shelved per ear, as near a head: the near ear louder, the far ear quieter. It works with `voice` and `hoa5`, and with tables cooked since #13.
- **Air absorption** ([`s_airAbsorption`](#s_airabsorption), #15): highs fall with distance, by ISO 9613-1.
- **Doppler for one-shot sounds** ([`s_dopplerOneShot`](#s_doppleroneshot), #15), with no added delay. Looping sounds keep the game's own Doppler ([`s_doppler`](#s_doppler)).

### Width and the level's speakers

Looping sounds that a map places (`target_speaker`) are read from the level's entities (#128), and `s_mapSpeakers` lists them. Each plays as a sphere of [`s_ambientRadius`](#s_ambientradius) units (#88, #111):
- It fills the directions the sphere covers: wider as the listener comes closer, and all round inside it.
- Its low end and part of its highs play as a point. The rest is spread over the covered directions by decorrelated copies (the spread bus, `snd_spread.c`).

### Occlusion

[`s_occlusion`](#s_occlusion) muffles sounds hidden behind the level's geometry, per band.
- **How much:** by the mass law, thicker walls block more, and highs more than lows. [`s_occlusionStrength`](#s_occlusionstrength) scales it, up to [`s_occlusionMaxLoss`](#s_occlusionmaxloss) dB.
- **Movers:** doors and platforms block sound as well ([`s_occlusionMovers`](#s_occlusionmovers)). Jump pads and teleporters don't: their brushes are solid in the map, but they're triggers (#297).
- **Where it runs:** the traces run on the game thread, and the filters glide on the render side.

### Pathing

A sound blocked by walls also comes round them, and is heard from the doorway or corner it passes ([`s_pathing`](#s_pathing)). [`s_pathingEngine`](#s_pathingengine) picks what does it:
- **`engine`** (the default, #87) uses the engine's own graph of probes ([`s_pathingSpacing`](#s_pathingspacing)). It is baked a slice per frame and saved in `spatial/`. Each path plays through the HRTF renderer from its own direction, with no Steam Audio.
- **`steamaudio`** uses Steam Audio's pathing, played with the reflections ([`s_pathingRender`](#s_pathingrender)).

### Reflections

[`s_reflections`](#s_reflections) turns on the reflections and the reverb of the level. [`s_reflectionEngine`](#s_reflectionengine) picks what makes them. [`s_reflectionGain`](#s_reflectiongain) sets their level.

By default (#340) they are the engine's own and need no Steam Audio: the image sources and the early fill for the early part ([`s_reflectionEarly`](#s_reflectionearly) `imagesource`, [`s_reflectionFill`](#s_reflectionfill)), then the reverb, its rooms from the tracer's fields ([`s_reflectionTail`](#s_reflectiontail) `field`). That is the setting chosen by ear on #17, #261, #267 and #275. Steam Audio's reflections are still there, with `s_reflectionEngine steamaudio` and `s_reflectionEarly steamaudio`, until it is removed (#340). `s_reflectionEarly none` plays the engine's reverb with no image sources and no fill.

What the level is made of sets how much each surface absorbs and scatters: stone, metal, wood, glass, tile, soft or fabric. A level cooked from a manifest (`tools/assets/cook_level.py`) can name the material of its surfaces by shader pattern, in its `surfaces` (#257). These are the same entries the physics takes, so a surface is one material for both, the first entry that matches it. Other surfaces, and every surface of a level without them (the retail maps), get a material guessed from the shader's flags and name. `s_surfaceMaterials` lists what each shader of the level gets, and from where.

- **Steam Audio's** (`steamaudio`) trace rays over the level's triangles ([`s_reflectionRays`](#s_reflectionrays), [`s_reflectionBounces`](#s_reflectionbounces)).
  - They do this every [`s_reflectionInterval`](#s_reflectioninterval) ms, for up to [`s_reflectionSources`](#s_reflectionsources) sound positions. Each response is [`s_reflectionDuration`](#s_reflectionduration) s long.
  - They are convolved in a lane of their own, off the device callback (#14), in blocks of [`s_reflectionBlock`](#s_reflectionblock) frames. That costs them the block plus a period of delay: 16 ms at 512 frames with a 256-frame period. Steam Audio's paths, the image sources and the engine's reverb stay in the mix block with no added delay. `s_reflectionBlock 0` convolves them in the mix block, as before.
  - They use Embree where the library has it ([`s_reflectionEmbree`](#s_reflectionembree)).
  - [`s_reflectionOrder 3`](#s_reflectionorder) renders the first [`s_reflectionEarlyTime`](#s_reflectionearlytime) s at order 3 (#12), for sharper directions.
  - [`s_reflectionDecoder`](#s_reflectiondecoder) `magls` (the default, #11) decodes them with the tables' MagLS decoder, rotated to the listener every block.
- **The engine's** (`engine`, #17; the default, #340) are a late reverb for each sound position: a feedback delay network playing the room round it, from the level's triangles. They need no Steam Audio.
  - [`s_reflectionTail`](#s_reflectiontail) says where the room comes from: the engine's ray tracer's energy field there (`field`, #216; the default, chosen by ear, #267), or estimated from rays round the position (`estimate`).
  - The field's decays play as traced. It costs about 7 ms a room on the sound worker, against the estimate's 0.3 ms: 9 to 14% of a core on the `four` and `cpma65` demos, none of it on the audio callback.
  - [`s_reflectionDecayScale`](#s_reflectiondecayscale) sets the estimate's reverb length.
  - [`s_reflectionTailHighDecay`](#s_reflectiontailhighdecay) and [`s_reflectionTailLevel`](#s_reflectiontaillevel) set its tone and strength, with either room (#261): how much faster its highs die away than its lows, and its level in dB apart from its length. By default (chosen by ear, #275) above 8 kHz it dies away in a fifth of the room's time (`0.2`), at its calibrated level (`0`).
- **Image sources** ([`s_reflectionEarly imagesource`](#s_reflectionearly), #16; the default, #340) give the early reflections.
  - **What they are:** mirror images of each sound across the level's flat faces, played as delayed taps of the sound with no added latency.
  - **Validity:** each path is checked for a clear line on a thread of its own, every [`s_imageSourceInterval`](#s_imagesourceinterval) ms.
  - **A new sound's attack** (#212): its paths are found within a few ms of its start, not at the next check (1.3 ms on average on `four`, against 19 ms), and they start whole while what they read is still the silence before the sound, so the first reflections of a gunshot or a footstep are heard rather than faded in.
  - **Doors and platforms** (#229): the faces of the level's brush entities that block sound (doors, platforms, `func_static` and the rest, but not the jump pads and teleporters, #297) reflect too, and their triangles block the paths' legs and the early fill's rays. Each is read in its own frame and placed where the latest snapshot has it, for the entities the snapshot holds. The worker places them at each check, building a small hierarchy of their triangles anew only when one has moved, and a reflection off a moving door follows it every block. On q3dm2, a closed door gives a path to a listener in front of it, and the paths and the fill through its doorway are gone. `s_imageSourceTest mover` checks a panel placed as a mover against the same panel built in place.
    - **The engine's reverb takes them too** (#273): the rooms it plays (the estimate and the tracer's fields) trace the movers where each job finds them, and a mover that moves measures again how much of each room the listener hears. Through q3dm2's closed door, the listener hears none of the source's room (0.73 before). A room is made with the movers where they were when it was made. Steam Audio's scene stays the world's alone.
    - **Movers out of view:** a mover the snapshot doesn't hold (out of the listener's potentially visible set) has no faces. The listener can't see it, so no first-order path reaches the listener off it. On `cpma65` (q3dm7: 7 brush entities, 3 of them with faces that reflect, 1.4 in the snapshot on average), keeping every mover at its last known or spawn position changed nothing measurable: 9.5 paths a check against 9.4, none off a mover either way, and the same paths coming and going (#273). So it isn't done.
  - **Faces** (#273): the level's triangles are merged into flat faces of one material. Triangles meet where their edges overlap on a line, so a face that a T-junction split is still one face (on an edge along an axis or of a simple slope: on a slanted one the split's vertex is rarely on the line in the 1/8-unit grid, and the face stays split), with no outline on its seam for [`s_imageSourceEdge`](#s_imagesourceedge) to keep a reflection away from. A face grows from its largest triangle and keeps that triangle's plane, so a curved wall of small facets can't drift off it a degree at a time. Curved patches are never faces. On the retail maps the compiler had already fixed the T-junctions, so this changes little there: q3dm1 has 3,627 faces (3,828 before), q3dm7 7,141 (7,357). `s_imageSourceTest faces` checks a T-junction, a curved wall and a patch.
  - **Hand-over:** over Steam Audio's reflections, [`s_imageSourceHandOver`](#s_imagesourcehandover) sets what Steam Audio keeps. With the engine's reverb, they are its early part.
  - **The pool of image voices** (64, #212). When every one is in use, a sound 6 dB louder than the quietest (its send level over its distance) takes that one: the quiet sound's reflections fade out, and the voice is held 50 ms for the loud one. A sound whose image voice a louder one took takes only a free one for a second, so one loud sound displaces one quiet one rather than a chain. In play the pool is rarely full: never on `four` or `cpma65`. With 8 voices on `four`, in the blocks where a sound found none free, the sounds with image voices carried 54% of the sends' loudness, against 28% before. `s_info` shows the share and the count.
  - **The early fill** ([`s_reflectionFill`](#s_reflectionfill), #212), with the engine's reverb. The image sources play only specular paths off one or two faces. Steam Audio's early response carries much more: higher orders and the walls' diffuse share. The fill plays that energy:
    - **Its source:** the engine's tracer (`snd_tracer.c`, #188), over the first [`s_reflectionEarlyTime`](#s_reflectionearlytime). It leaves out the specular paths the image sources play. It traces on the sound worker that the reverb's rooms use (#253), every [`s_reflectionInterval`](#s_reflectioninterval) ms of sound, and at once for a new sound position: the mix asks the worker for it without a lock, and a room estimate in progress stops after the room in hand to let it go first.
    - **How it plays:** as sparse noise from all round, about 140 taps for each sound position, with no added latency. At most [`s_reflectionFillMaxTaps`](#s_reflectionfillmaxtaps) play in a block, the loudest positions'.
    - **Its direction** ([`s_reflectionFillDirection`](#s_reflectionfilldirection)): from all round by default. At 1 (#253, #291) the tracer traces the field at order 1 too, and each tap leans toward its band's and 10 ms bin's mean direction. At 2 (#344) the tracer traces the fill's bins at order 3, and each tap comes from one of the 24 points of a spherical 7-design, drawn (stratified by the tap's rank in its bin) from that bin's order-3 distribution of energy, clipped at zero; with [`s_hrtfRenderer`](#s_hrtfrenderer) `hoa5` the taps play through one band filter per point and are encoded at order 3 onto hoa5's bus, turned to where the listener faces every block, gliding over a block. The taps themselves are the decorrelated signals: each is its own sparse noise at its own time, so no decorrelation filter is needed. Without hoa5 it plays on the image sources' order-3 early bus when they have one (HRTF tables with an order-3 decoder), and as 1 otherwise.
      - **Against Steam Audio's order-3 early part**, at the field test's places on q3dm1, q3dm6, q3dm7 and q3dm17: the tracer's energy in the first 100 ms is within −0.45 to +0.33 dB of Steam Audio's (mean −0.04); the mean directions are 9° apart (median), and the shape of orders 2 and 3 correlates at 0.98 (median, 0.81 at the least). At the ears (0–100 ms, against Steam Audio at order 3 through MagLS, as the fill is calibrated): the energy per band is as 0's and 1's, about 1–3 dB under Steam Audio's, and the interaural cross-correlation is a little nearer Steam Audio's than at 1.
      - **Cost:** the order-3 terms take 16 floats a band and bin, over the early part's bins only (the rest of the field stays at order 1); a trace costs about 5% more (on `four`, 3.6 to 3.8 ms with the `reflections` profile, 9.0 to 9.5 ms with `reflections-high`), and the sound worker is as busy. The render costs about twice 1's: 93–108 µs a block against 47–54.
    - **The reverb:** it then starts at the end of the early part, lowered by its own decay over the delay, so it is as before from there on.
    - **Against no fill** (at tone 1, the `imagesource` group's check since #340, the same to 0.1 dB on linux-x86_64 and darwin-aarch64): with a click at q3dm1's spawns 0 and 3, the fill raises the first 10 ms by 5.6 and 2.5 dB and the first 20 ms by 5.9 and 7.5 dB; 10–20 ms has no energy at all without it. It lowers the first 100 ms by 4.0 and 2.8 dB, because the reverb then waits for the early part's end, and without the fill it carries more from 20 to 100 ms than the fill does. From 100 to 500 ms it changes them by +0.4 dB.
    - **Measured against Steam Audio** (at [`s_reflectionEarlyTone`](#s_reflectionearlytone) 1): with an impulse at six places on q3dm1 and q3dm6, the first 100 ms came within −5.3 to −0.1 dB of Steam Audio's (−8.8 to −0.1 without the fill), and the first 10 ms within −4.5 to −0.2 dB (−11.8 to −5.6). At three places 10–20 ms stayed 9–12 dB under Steam Audio's: its reconstructor ramps each 10 ms bin's amplitude in from the bin before, which carries part of a strong bin into the next (8–9 dB of the gap where checked, #229). The fill plays the energy in the bin where it arrived.
  - **Tone and strength** (#275): [`s_reflectionEarlyTone`](#s_reflectionearlytone) and [`s_reflectionEarlyLevel`](#s_reflectionearlylevel) set the engine's early part by ear, the image sources and the fill alike, apart from the reverb. The tone is the energy above 8 kHz as a share of what the faces and the air leave; 800 Hz to 8 kHz gets its square root, and below 800 Hz is unchanged. The strength is in dB. Both take effect at once, gliding over a block, for a multiply per band on each tap and on each of the fill's bands. At 1 and 0 they change no sample. The defaults, chosen by ear on q3dm1, are 0.1 and 0: 10 dB less above 8 kHz and 5 dB less from 800 Hz to 8 kHz, at the room's level.
  - **The early part's tone** (#275): at tone 1, with a click at #261's nine places, the first 100 ms follow the direct sound's tone within −0.9 to +1.7 dB in every octave from 125 Hz to 16 kHz, and above 8 kHz they are 1.2 dB under 800 Hz to 8 kHz. Most of that energy is the fill's, which follows the tracer's field within about 1 dB per band; the image sources carry about 5%. The faces' Steam Audio presets are nearly flat (stone absorbs 0.05 below 800 Hz and 0.08 above 8 kHz, and scatters 0.05 in every band), so a room of hard faces gives back about the sound it was given.
  - **Cost:** each reflection is a tap, and a mix block costs about as much as the taps it renders. At most [`s_imageSourceMaxTaps`](#s_imagesourcemaxtaps) play in a block, the loudest (#190). A reflection of a sound that has stopped isn't rendered once its echo has passed.
  - **Order:** first by default; [`s_imageSourceOrder`](#s_imagesourceorder) 2 adds reflections off two faces (#154). A pair is traced only when both reflection points lie within their faces' bounds, and a source's pairs are searched every third update (and at once for a new sound); in between, its paths off two faces are checked again. On `four` that costs the worker about 2.3 ms an update against 0.3 ms at first order. Measured with `s_reflectionTest` on six places in q3dm1 and q3dm6, the second order raises the image sources' first 100 ms by up to 2.4 dB (up to 5.6 dB in the 10 to 20 ms before the engine's tail starts) and shortens their early decay, but with the tail the whole 100 ms changes by 0.2 dB at most, so it stays off by default.

The cost differs a great deal. On macOS arm64, on the `four` demo, Steam Audio's reflections at order 1 took 22% of a core on the audio callback, and need a 256-frame period, before the lane. On Linux, the lane brought the callback down from 37% to 9% of its period with the `reflections` profile, and from 81% to 9% with `reflections-high`. The engine's reverb with image sources took 11%, at 128 frames ([#148](https://github.com/krisquigley/Quake3e/issues/148)).

### The output

[`s_limiter`](#s_limiter) turns the mix down smoothly where it would go over full scale, instead of clipping.

## Output drivers

[`s_driver`](#s_driver) picks the platform's output. The Makefile builds with SDL on every platform (`USE_SDL=1`), and the native drivers below come with it on macOS and Linux:

| Platform | Drivers | Notes |
|---|---|---|
| macOS | `auto`, `coreaudio`, `sdl` | `auto` (the default) tries Core Audio, then SDL |
| Linux | `auto`, `pipewire`, `sdl` | `pipewire` is built in when the build finds PipeWire's headers (`pkg-config libpipewire-0.3`). `auto` (the default) tries PipeWire, then SDL. PipeWire's library is loaded at run time ([`s_pipewireLib`](#s_pipewirelib)), so the engine runs without it. A build without SDL has one driver of its own: ALSA (`linux_snd.c`) |
| Windows | `sdl`; or `wasapi`, `dsound` in a build without SDL (the MSVC projects, or MinGW with `USE_SDL=0`) | The Makefile's build has only SDL. A build without SDL has no `auto`: the default is WASAPI on Windows 7 and later, else DirectSound, which also plays when WASAPI doesn't start. WASAPI's shared mode runs at the audio engine's smallest period on Windows 10 and later ([`s_wasapiLowLatency`](#s_wasapilowlatency)), and [`s_wasapiExclusive`](#s_wasapiexclusive) takes the device for itself. WASAPI renders in the device's callback only with `s_spatialDriver pull`, and that hasn't yet run on Windows |

`auto` uses SDL when the `SDL_AUDIODRIVER` environment variable names a driver other than the native one.

[`s_spatialDriver`](#s_spatialdriver) picks how the mix reaches the device:
- **In the device's callback.** `auto` renders there with SDL, PipeWire and Core Audio. [`s_spatialPeriod`](#s_spatialperiod) 0 picks the period: 128 frames (2.7 ms at 48 kHz), or 256 with Steam Audio's reflections (`s_reflectionEngine steamaudio`; the engine's, the default, keep 128). The mix block is made no larger than the period.
- **Pushed ahead.** Otherwise the mix is pushed into the device's buffer ahead of playback ([`s_spatialMixAhead`](#s_spatialmixahead)), on a thread of its own ([`s_spatialThread`](#s_spatialthread)) or on the main thread. `auto` also falls back to push after the callback has run late repeatedly, or with `s_reflectionBlock 0` when Steam Audio's reflections are heavier than the `reflections` profile. In their lane, the default, they never are.

`s_info` prints the driver, the period and the latency below the callback. For example: Core Audio on a MacBook's speakers, 926 frames (19.3 ms) at a 128-frame period. To measure from key press to sound with a microphone, use `s_latencyTest`; [`tools/audio/README.md`](../tools/audio/README.md#measuring-key-to-sound-latency-s_latencytest-7) has the procedure.

## Setting it up

**The engine's own renderers need only HRTF tables, and the engine ships them.** These are the default `hoa5`, `voice`, the image sources and the engine's reverb.
- **The shipped tables:** `data/hrtf/sadie2-d1-48k.hrtf`, SADIE II KU100 `D1_48K_24bit_256tap_FIR_SOFA.sofa` (University of York, Apache 2.0, https://zenodo.org/records/12092466) cooked by `tools/audio/hrtf_cook.py` with its defaults (#340). Its licence and notice are beside it (`LICENSE.txt`, `NOTICE`).
- **Installed by the build:** the Makefile, CMake, the MSVC 2017 project and `make-macosx-app.sh` copy `data/hrtf` into `baseq3/hrtf/` beside the binary (in the app bundle, `Contents/MacOS/baseq3/hrtf/`).
- **Found by default:** [`s_hrtfData`](#s_hrtfdata) is `hrtf/sadie2-d1-48k.hrtf`. The default is read from `baseq3/` beside the binary first, so a pk3 can't stand in for it, then through the game's file system; another relative path the other way round. So it is found whatever `fs_basepath` is. If it is missing, `hoa5` and `voice` can't start, the sound pans in stereo, and the start-up lines say where the engine looked.
- **Other tables:** `tools/audio/hrtf_cook.py` cooks them from a SOFA file. Python needs numpy, scipy and h5py; see [`tools/audio/README.md`](../tools/audio/README.md#hrtf_cookpy). Point `s_hrtfData` at the cooked `.hrtf` file.
- With the shipped tables and no Steam Audio, the `hrtf` profile plays HRTF and occlusion, and the `reflections` profiles add the engine's reflections: the image sources, the early fill and the reverb (the defaults since #340).

**Steam Audio is optional.** It plays the `steamaudio` renderer, and its own reflections and pathing when asked for (`s_reflectionEngine steamaudio`, `s_pathingEngine steamaudio`). It is being removed (#340).
- **Library:** it is in the Steam Audio 4.8.1 SDK (`steamaudio_4.8.1.zip`, see [`code/steamaudio/README.md`](../code/steamaudio/README.md)), and is loaded at run time from [`s_steamAudioLib`](#s_steamaudiolib). Without it the engine still runs. The SDK has no library for Linux arm64 or Windows arm64.
- **HRTF:** it takes its HRTF from a SOFA file ([`s_hrtfFile`](#s_hrtffile)). Leave that empty for its built-in HRTF, which has no data below about 45° down. The cooker also writes a `.sofa` copy for it, with smoothed spectra and no onset delay (1.70 ms less latency with SADIE II D1).

**The launcher** (`python3 launch.py`; see [the README](../README.md#launcher)) has an option for each of these. It cooks the tables and the SOFA copy before launching, whenever they are missing or out of date ("Smooth the HRTF file"). By default it looks for the Steam Audio library under `~/workspace/steamaudio-4.8.1/steamaudio/lib/<platform>/`, and for the SOFA file at `~/workspace/hrtf-sadie2/D1_HRIR_SOFA/D1_48K_24bit_256tap_FIR_SOFA.sofa`. Its options are listed in `tools/launcher/features.json`.

## Testing

`tests/audio/run_audio_tests.py` runs the engine and checks what it renders, by group:

```
python3 tests/audio/run_audio_tests.py --only positional \
    --basepath <q3a> --steamaudio <libphonon> --hrtf-file <D1.sofa>
```

- **Groups:** `positional`, `motion`, `distance`, `occlusion`, `reflection`, `field`, `imagesource`, `pathing`, `width`, `speakers`, `cost`, `demo`, `pull`, `latency` and `lead`. The docstring at the top of the script says what each checks.
- **Inputs:** it needs the retail `pak0.pk3` to `pak8.pk3` (`--basepath` or `Q3_BASEPATH`). Each other input adds variants: Steam Audio (`--steamaudio`) and a SOFA file (`--hrtf-file`). The engine's renderers play the tables of `--hrtf-data`, by default the shipped `data/hrtf/sadie2-d1-48k.hrtf`, so every build's goldens are of the same bytes (an empty value runs without them). The other variants play with no tables, as their goldens were recorded. The goldens are for SADIE II's `D1_48K_24bit_256tap_FIR_SOFA.sofa` as downloaded: a copy cooked by `hrtf_cook.py` renders differently, and the `hrtf-file` golden (the file's MD5) fails with it (#280).
- **Goldens:** hashes of the renders that are repeatable, kept per build in `tests/audio/golden.json` (`linux-x86_64` and `darwin-aarch64`). `--update-golden` records them. A change that alters them is re-recorded on each build. [`CLAUDE.md`](../CLAUDE.md#tests) says who records which.

`s_spatialTest`, `s_spatialSweepTest`, `s_occlusionTest`, `s_reflectionTest`, `s_imageSourceTest` and the other `s_*Test` commands render the cases the harness checks, and can be run from the console.

`s_reflectionTest` also prints the energy fields of #17's step 1, the first step towards the engine's own reflections: the engine's diffuse tracer (`snd_tracer.c`) and, when Steam Audio's reflections are on, Steam Audio's response at the same listener and source. For each, the decay times per band (EDT, T20 and T30, by Schroeder's backward integration) and the energy per band in 10 ms bins, from the direct sound's arrival, in dB over a unit source's at 1 m, with what each cost. The `field` group compares the two on five maps.

What each costs is timed for 1, 4 and 32 sources at the same place (#198):
- the tracer on the machine's workers (half its logical processors, `TR_DefaultThreads`), on 2 and on 1. All three must give the same fields, and the line prints the field's hash;
- Steam Audio's simulation alone, on its live 2 threads and on as many as the tracer.

The tracer's hierarchy (`snd_sp_bvh.c`) is 4 wide and tests four boxes or four triangles at once, with SSE2 on x86, NEON on arm64, or plain C elsewhere. All three give the same answers; define `BVH_SCALAR` to build the plain C one. MinGW builds the engine with `-ffast-math`, which may reorder the sums, so there they agree only within rounding.

## Cvar reference

<!-- BEGIN cvar reference: generated by tools/docs/cvar_reference.py; edit the descriptions in the code -->
Generated from the code; each description is its cvar's `Cvar_SetDescription`. A section lists every cvar its file can register, and some exist only in some builds: `win_snd.c`'s only on Windows without SDL, `linux_snd.c`'s and `snd_dma.c`'s `s_device` only without SDL. Flags:

- **archived**: saved in q3config.cfg
- **latched**: a change takes effect at the next `snd_restart` (or the next start)
- **cheat**: set only with `sv_cheats 1`
- **developer**: set only with `developer 1`
- **protected**: can't be set by a game module or a server
- **command line only**: set only on the command line
- **read only**: set by the engine

### `code/client/snd_dma.c`

#### `s_device`

Default `default`; archived, latched.

Set ALSA output device

- Use "default", "sysdefault", "front", etc.
- Enter aplay -L in your shell to see all options.
- Please note that only mono/stereo devices are acceptable.

#### `s_khz`

Default `22`; archived, latched; 0 to 48, integer.

Specifies the sound sampling rate, (8, 11, 22, 44, 48) in kHz. Default value is 22.

#### `s_mixAhead`

Default `0.2`; archived; 0.001 to 0.5, number.

Amount of time to pre-mix sound data to avoid potential skips/stuttering in case of unstable framerate. Higher values add more CPU usage.

#### `s_mixOffset`

Default `0`; archived, developer; 0 to 0.5, number.

No description in the code.

#### `s_show`

Default `0`; cheat.

Debugging output (used sound files).

#### `s_testsound`

Default `0`; cheat.

Debugging tool that plays a simple sine wave tone to test the sound system.

### `code/client/snd_hrtfdata.c`

#### `s_hrtfData`

Default `hrtf/sadie2-d1-48k.hrtf`; archived, latched.

Spatial backend: HRTF tables for s_hrtfRenderer voice and hoa5, the reflections' decoders and wide sources: a full path, or a path in the game's file system, also looked for under baseq3/ beside the engine's binary. The default (hrtf/sadie2-d1-48k.hrtf) is SADIE II's D1 at 48 kHz, which the build installs (data/hrtf, Apache 2.0). Cook others with tools/audio/hrtf_cook.py &lt;in.sofa> &lt;out.hrtf>; empty, there are none, and voice and hoa5 can't start. Requires snd_restart.

### `code/client/snd_main.c`

#### `s_backend`

Default `base`; archived, latched.

Sound backend:

- `base`: classic Quake 3 mixer
- `spatial`: new mixer that 3D sound processing is being built on (headphones)

Requires snd_restart.

#### `s_doppler`

Default `1`; archived; 0 to 1, integer.

Enables doppler effect on moving projectiles.

#### `s_initsound`

Default `1`.

Whether or not to startup the sound system.

#### `s_musicVolume`

Default `0.25`; archived; 0 to 1, number.

Sets volume for in-game music only.

#### `s_muteWhenMinimized`

Default `1`; archived; 0 to 1, integer.

Mutes all audio while game is minimized.

#### `s_muteWhenUnfocused`

Default `1`; archived; 0 to 1, integer.

Mutes all audio while game window is unfocused.

#### `s_volume`

Default `0.8`; archived; 0 to 1, number.

Sets master volume for all game audio.

### `code/client/snd_mem.c`

#### `com_soundMegs`

Default `8`; archived, latched; 1 to 512, integer.

Amount of memory (RAM) assigned to the sound buffer (in MB).

### `code/client/snd_spatial.c`

#### `s_airAbsorption`

Default `0`; archived; 0 to 1, integer.

Spatial backend: sounds lose their highs with distance as the air takes them, by ISO 9613-1 at 20 C and 50% humidity: at 1,000 units (31 m) 3.3 dB at 8 kHz and 0.9 dB at 4 kHz. The image sources' reflections (s_reflectionEarly imagesource) lose it over their own, longer paths. Takes effect at once.

#### `s_ambientOneShots`

Default `0`; archived; 0 to 1, integer.

Spatial backend: 1 gives the one-shot sounds of the map's target_speakers (growls, choirs, bubbles: triggered by the map, or on the speaker's timer) the width of s_ambientRadius, as the looping ones have; their level stays the classic one-shot level. 0 plays them as points, as before (#159). For sounds started after it is set.

#### `s_ambientRadius`

Default `192`; archived; 0 to 1024, number.

Spatial backend: size, in game units, of the looping sounds that maps place (target_speaker): they fill the directions such a sphere covers, wider as the listener comes closer and all round inside it. Below 500 Hz, and for the share ((1 + cos w) / 2)^2 of the power above, a wide sound plays as a point at its direction; the rest is decorrelated over the directions its width w covers (snd_spread.c). Needs the HRTF tables (s_hrtfData); without them, and at 0, the sounds play as point sources. Takes effect at once.

#### `s_ambientSizes`

Default `0`; archived; 0 to 1, integer.

Spatial backend: 1 sizes each of the map's speakers by its own source (#159): the entity's radius key when the map sets one, else the measured size of its sound's source (fires 24 to 40 units, lava 64), else s_ambientRadius (wind, drones and other areas). 0 gives every speaker s_ambientRadius, as before. Takes effect at once for the loops, and for one-shots started after it is set.

#### `s_dopplerOneShot`

Default `0`; archived; 0 to 1, integer.

Spatial backend: Doppler shift for one-shot sounds. A sound that starts with this on plays higher while its distance falls and lower while it grows, by the speed at which the distance changes over the speed of sound (a player running past at 320 units/s: 3%, half a semitone). Adds no delay. Looping sounds keep the game's own Doppler (s_doppler).

#### `s_globalSpeakersLocal`

Default `0`; archived; 0 to 1, integer.

Spatial backend: 1 plays the atmosphere of the map's global target_speakers (drones, klaxons, a gong), which the game plays as if from the player's head, as local sounds: nothing to the reflections. 0 lets it send reflections from the player's position, as before (#159). Their narration (q3dm0's, sound/feedback/) is always local, like the announcer; the powerups' global pickup and respawn sounds aren't changed. For sounds started after it is set.

#### `s_hrtfFile`

Default (empty); archived, latched.

Spatial backend: path to an HRTF in SOFA format (SimpleFreeFieldHRIR), e.g. a full-sphere dataset such as SADIE II. Empty uses Steam Audio's built-in HRTF, which has no data below about 45 degrees down. Requires snd_restart.

#### `s_hrtfInterpolation`

Default `nearest`; archived.

Spatial backend: how the HRTF is taken between measured directions.

- `nearest`: the nearest measured direction; keeps the time difference between the ears and steps between directions (small steps with dense sets such as SADIE II; tools/audio/hrtf_cook.py smooths their spectra)
- `bilinear`: blend of the four nearest; Steam Audio 4.8.1 then keeps little of the time difference between the ears

Takes effect at once.

#### `s_hrtfRenderer`

Default `hoa5`; archived, latched.

Spatial backend: what renders the direct sound's HRTF (`SR_Names()`).

- `steamaudio`: Steam Audio's binaural effect with the SOFA file of s_hrtfFile (s_steamAudioLib)
- `voice`: the engine's own, with the tables of s_hrtfData (tools/audio/hrtf_cook.py): blends the three measured directions around each sound and moves each ear's delay per sample
- `hoa5`: the engine's order-5 Ambisonics: every sound into one 36-channel bus, decoded once per block by the order-5 decoder of s_hrtfData; costs less per sound than voice

If the one chosen can't run (voice and hoa5 need s_hrtfData), another that can is used. Requires snd_restart.

#### `s_imageSourceEdge`

Default `8`; archived; 0 to 64, number.

Spatial backend: with s_reflectionEarly imagesource, game units of hysteresis at a face's edges: a reflection starts when it lands this far inside the face and stops when it lands this far outside, so it doesn't flicker on the edge. s_info counts the paths that come and go a second (on cpma65, 16 at 8 against 27 at 0).

#### `s_imageSourceFade`

Default `20`; archived; 1 to 500, number.

Spatial backend: with s_reflectionEarly imagesource, milliseconds over which a reflection fades in or out when it appears or disappears. A new sound's reflections don't fade in: they start with it, as its direct sound does (#212).

#### `s_imageSourceHandOver`

Default `keep`; archived.

Spatial backend: with s_reflectionEarly imagesource over Steam Audio's reflections, what Steam Audio keeps. keep: its whole response at order 1, with the image sources' paths sharp at the higher orders on top; cut: only its response after s_reflectionEarlyTime, the image sources alone before it (first-order paths only, so a sparser, quieter early part; for every sound, so one with no image sources, beyond the 64 at once or with s_imageSourceMaxPaths 0, has no early reflections). Takes effect at once.

#### `s_imageSourceInterval`

Default `33`; archived; 5 to 500, integer.

Spatial backend: with s_reflectionEarly imagesource, milliseconds between checks of which reflection paths are clear (on a thread of their own). Between checks each path's delay, level and direction still follow the sound and the listener every mix block, and a new sound's paths are found within a few ms rather than at the next check (#212).

#### `s_imageSourceMaxPaths`

Default `8`; archived; 0 to 16, integer.

Spatial backend: with s_reflectionEarly imagesource, the most reflection paths each sound plays; the strongest are kept.

#### `s_imageSourceMaxTaps`

Default `128`; archived; 0 to 2048, integer.

Spatial backend: with s_reflectionEarly imagesource, the most reflections rendered in a mix block, over all sounds; 0 for no limit. A block's cost goes with them, so this bounds it. The loudest play; one over the limit fades out over s_imageSourceFade, and a new one starts only when one has finished. Takes effect at once.

#### `s_imageSourceMinArea`

Default `1`; archived; 0 to 100, number.

Spatial backend: with s_reflectionEarly imagesource, square metres a flat face needs to reflect (1 m is 32 game units). Applies from the next level.

#### `s_imageSourceOrder`

Default `1`; archived; 1 to 2, integer.

Spatial backend: with s_reflectionEarly imagesource, the most reflections in a path: 1, off one face, or 2, off two in turn (#154). The strongest s_imageSourceMaxPaths of either order play. Order 2 costs the checks of the paths (on their own thread) more; the rendering stays within s_imageSourceMaxTaps. Takes effect at the next check.

#### `s_khz`

Default `22`; archived, latched; 0 to 48, integer.

Specifies the sound sampling rate, (8, 11, 22, 44, 48) in kHz. Default value is 22. The spatial backend always uses at least 44 kHz.

#### `s_limiter`

Default `1`; archived; 0 to 1, integer.

Spatial backend: turn the output down smoothly when it would go over full scale, instead of clipping (which is heard as pops).

#### `s_nearField`

Default `0`; archived; 0 to 1, integer.

Spatial backend: a sound nearer than the HRTF set's measurement distance (1.2 m, 38 units, for SADIE II) changes each ear as it does near a head: the near ear louder, most at low frequencies, and the far ear quieter, most at high ones. With the engine's renderers (s_hrtfRenderer voice and hoa5) and tables cooked since #13. Takes effect at once.

#### `s_nearFieldMaxBoost`

Default `9`; archived; 0 to 24, number.

Spatial backend, with s_nearField 1: the most the near field may raise an ear, in dB. With SADIE II the near ear gains at most 6.3 dB, for a sound 0.2 m away or nearer. Takes effect at once.

#### `s_occlusion`

Default `1`; archived; 0 to 1, integer.

Spatial backend: muffle sounds hidden behind world geometry.

#### `s_occlusionMaxLoss`

Default `30`; archived; 0 to 100, number.

Spatial backend: most a sound can lose through walls, in dB (highest band; lower bands are scaled down with it), so sounds behind thick walls stay audible.

#### `s_occlusionMovers`

Default `1`; archived; 0 to 1, integer.

Spatial backend: doors, platforms and other moving brushes block sound too, and with the engine's pathing (s_pathingEngine engine) shut the paths round corners through them.

#### `s_occlusionStrength`

Default `1`; archived; 0 to 3, number.

Spatial backend: scales how much sound walls block (1 = mass law: thicker walls block more, highs more than lows).

#### `s_pathing`

Default `1`; archived; 0 to 1, integer.

Spatial backend: sound blocked by walls finds its way round them and is heard from the doorway or corner it comes through (s_pathingEngine; Steam Audio's needs its reflections, s_reflections). Each level is baked once (saved in spatial/).

#### `s_pathingEngine`

Default `engine`; archived.

Spatial backend, with pathing: what finds the way round obstacles and plays it.

- `steamaudio`: Steam Audio's pathing, played with the reflections (s_pathingRender)
- `engine`: the engine's own graph of the probes (baked a slice per frame, saved in spatial/), its paths played through the HRTF renderer, each from its own direction; needs no Steam Audio (default)

Takes effect at once.

#### `s_pathingGain`

Default `1`; archived; 0 to 4, number.

Spatial backend: level of sound that comes round obstacles (pathing).

#### `s_pathingRender`

Default `ambisonic`; archived.

Spatial backend, with pathing: "ambisonic" renders sound that comes round obstacles at order 1 with the reflections; "source" renders it through the HRTF from the direction it arrives from (needs s_spatialHRTF 1).

#### `s_pathingSpacing`

Default `96`; archived; 48 to 256, number.

Spatial backend: distance between pathing probes in game units. Smaller is more precise but bakes for longer. Applies from the next level.

#### `s_reflectionBlock`

Default `512`; archived, latched.

Spatial backend, with Steam Audio's reflections: frames in each block of their convolution, which runs in a lane of its own, off the device callback (#14).

- `0`: no lane: the reflections are convolved in the mix block, with the rest of the mix
- `256/512`: a lane of that block (512, the default, costs least); the reflections then play the block plus two device periods less a mix block later than the direct sound (16 ms at 512 with a 256-frame period and mix block), and Steam Audio's paths, the image sources and the engine's tail stay in the mix block with no added delay

Requires snd_restart.

#### `s_reflectionBounces`

Default `8`; archived; 1 to 64, integer.

Spatial backend: bounces per ray (more = longer, more accurate reverb tails, slower).

#### `s_reflectionDecayScale`

Default `0.2`; archived; 0.05 to 2, number.

Spatial backend, with s_reflectionEngine engine and s_reflectionTail estimate: the reverb's decay times over those the room estimate gives; 1 is the estimate's own. The reverb keeps its energy, so a shorter one starts louder. 0.2 (the default) is about as long as Steam Audio's. Takes effect at once.

#### `s_reflectionDecoder`

Default `magls`; archived.

Spatial backend: what turns the reflections (Ambisonics) into the two ears.

- `steamaudio`: Steam Audio's decoder, with the HRTF of s_hrtfFile
- `magls`: the engine's MagLS decoder from s_hrtfData (tools/audio/hrtf_cook.py), rotated to the listener every block; Steam Audio's if the tables have none (default)

Takes effect at once.

#### `s_reflectionDuration`

Default `1.0`; archived, latched; 0.2 to 3, number.

Spatial backend: seconds of each reflection response simulated. Requires snd_restart.

#### `s_reflectionEarly`

Default `imagesource`; archived.

Spatial backend, with s_reflections: what plays the early reflections, the first s_reflectionEarlyTime seconds after the sound starts (#16).

- `none`: no image sources: with the engine's tail, no early part apart from the tail's own start, and no early fill; with Steam Audio's reflections, its own early part
- `steamaudio`: with Steam Audio's reflections, its own early part, convolved in blocks; with the engine's tail, as none
- `imagesource`: the engine's image sources: mirror images of each sound across the level's flat faces, checked for a clear path and played as delayed taps of the sound with no added latency, at order 5 with s_hrtfRenderer hoa5, else at order 3 through the MagLS decoder (with Steam Audio's reflections, s_reflectionOrder 3 and s_reflectionDecoder magls). On top of Steam Audio's reflections as s_imageSourceHandOver says, or of the engine's tail (s_reflectionEngine engine). The level's faces are read only while this is set (default)

Takes effect at once.

#### `s_reflectionEarlyLevel`

Default `0`; archived; -12 to 12, number.

Spatial backend: the strength in dB of the engine's early reflections, the image sources (s_reflectionEarly imagesource) and the early fill (s_reflectionFill) alike (#275), apart from the late reverb. 0 (default) is as the room gives them; s_reflectionGain sets all the reflections. Takes effect at once.

#### `s_reflectionEarlyTime`

Default `0.1`; archived, latched; 0 to 3, number.

Spatial backend: with s_reflectionOrder 3, seconds of each reflection response rendered at order 3, rounded up to the reflections' block (the mix block, or s_reflectionBlock's lane); 0 renders it all at order 1. At s_reflectionDuration or more it is all at order 3 from one simulation, whose responses take about 8 times the memory of order 1's (1224 MB against 509 MB after loading q3dm6 with the reflections profile). Requires snd_restart.

#### `s_reflectionEarlyTone`

Default `0.1`; archived; 0.1 to 1, number.

Spatial backend: the tone of the engine's early reflections, the image sources (s_reflectionEarly imagesource) and the early fill (s_reflectionFill) alike (#275): their energy above 8 kHz as a share of what the surfaces and the air leave, 800 Hz to 8 kHz getting its square root and below 800 Hz unchanged, so lower is duller (0.5: -3 dB above 8 kHz and -1.5 dB from 800 Hz to 8 kHz). 1 is the room's; 0.1 (default, -10 dB and -5 dB) was chosen by ear (#275). Steam Audio's own early reflections don't change. Takes effect at once.

#### `s_reflectionEmbree`

Default `1`; archived, latched; 0 to 1, integer.

Spatial backend: trace reflections with Intel Embree (faster) instead of Steam Audio's own ray tracer. Requires snd_restart.

#### `s_reflectionEngine`

Default `engine`; archived, latched.

Spatial backend, with s_reflections: what makes the reflections and reverb.

- `steamaudio`: Steam Audio's ray tracing and convolution (needs s_steamAudioLib)
- `engine`: the engine's own late reverb (#17): a delay network for each sound position, playing the room round it, from the level's triangles (s_reflectionTail); needs no Steam Audio; its early reflections come from the image sources and the early fill (s_reflectionEarly imagesource, s_reflectionFill) (default)

Requires snd_restart.

#### `s_reflectionFill`

Default `1`; archived; 0 to 2, integer.

Spatial backend: with s_reflectionEngine engine and s_reflectionEarly imagesource, the early fill (#212): the energy of the first s_reflectionEarlyTime that the image sources' specular paths leave out (higher orders and the walls' diffuse share), from the engine's tracer (traced on the sound worker every s_reflectionInterval ms, and at once for a new sound position) and played as sparse noise from all round, with no added latency; the engine's tail then starts at the early part's end. 0: the image sources and the tail alone; 2: the whole field, the image sources' specular share too. Takes effect at the next trace.

#### `s_reflectionFillDirection`

Default `0`; archived; 0 to 2, integer.

Spatial backend: with s_reflectionFill, whether the early fill leans toward where the room's early energy comes from (#253). 0: from all round, as the engine's tail (default). 1: the tracer's field is traced with its direction too, and each tap of the fill leans toward the energy's mean direction in its band and 10 ms bin, so a near wall's side gets more of it and the fill is less wide; it is turned to where the listener faces every block. Takes effect at the next trace: from 0 to 1 the taps glide to their directions over a block, from 1 to 0 they step back to all round in the next block, with no glide (#310). 2: the field is traced at order 3 over the early part, and each tap comes from a direction drawn from that band's and bin's order-3 distribution of energy, rendered at order 3 onto hoa5's bus (s_hrtfRenderer hoa5) or the image sources' order-3 early bus, and turned to the listener every block (#344); without either bus it plays as 1. Takes effect at the next trace, the taps gliding to their new directions over a block.

#### `s_reflectionFillMaxTaps`

Default `1024`; archived; 0 to 8192, integer.

Spatial backend: with s_reflectionFill, the most taps of the early fill rendered in a mix block, over all sound positions (each takes about 140); 0 for no limit. The loudest positions play; one over the limit fades out over a block, and a new one starts only where there is room. The engine's tail starts after the early part for every position, its fill playing or not, so a position over the limit has the image sources alone until then. Takes effect at once.

#### `s_reflectionGain`

Default `0.5`; archived; 0 to 4, number.

Spatial backend: level of reflections and reverb. 1 is physically based relative to a sound 1 m away; the default is quieter so nearby sounds stay clear.

#### `s_reflectionInterval`

Default `100`; archived; 10 to 1000, integer.

Spatial backend: milliseconds between reflection simulations (lower = follows movement faster, more CPU).

#### `s_reflectionOrder`

Default `1`; archived, latched; 1 to 3, integer.

Spatial backend: Ambisonics order of the early reflections, 1 or 3 (2 counts as 1). At 3, the first s_reflectionEarlyTime seconds of each response are rendered at order 3 (sharper directions) and the rest at order 1, from a second, short simulation at order 3. On the bots demo with the reflections profile it took the reflections' mixing from 16% to 28% of a core and each simulation step from 12 to 20 ms; memory after loading q3dm6 with the reflections profile was 509 MB at order 1 and 612 MB at order 3 (1224 MB with s_reflectionEarlyTime covering the whole response). Needs s_reflectionType convolution. Requires snd_restart.

#### `s_reflectionRays`

Default `2048`; archived, latched; 256 to 16384, integer.

Spatial backend: rays traced per reflection simulation (more = smoother, slower). Requires snd_restart.

#### `s_reflections`

Default `1`; archived, latched; 0 to 1, integer.

Spatial backend: sound reflections and reverb from the level's geometry (Steam Audio's or the engine's, s_reflectionEngine), the image sources' early reflections (s_reflectionEarly) included. Requires snd_restart.

#### `s_reflectionSources`

Default `12`; archived; 1 to 32, integer.

Spatial backend: most sound positions with their own reflections (each costs CPU); further sounds share the nearest one.

#### `s_reflectionTail`

Default `field`; archived.

Spatial backend, with s_reflectionEngine engine: where the late reverb's room comes from, at each sound position (#216).

- `estimate`: estimated from rays round the position: its volume, the mean path between reflections and the surfaces' absorption (Eyring), its decay times scaled by s_reflectionDecayScale. About 0.3 ms a room on the sound worker
- `field`: the engine's ray tracer's energy field at the position, with s_reflectionRays (2048 at most, #348), s_reflectionBounces and s_reflectionDuration: the decay per band by Schroeder's backward integration, played as traced (s_reflectionDecayScale doesn't apply), and the level of its late part. About 7 ms a room on the sound worker, 9 to 14% of a core on the four and cpma65 demos, and nothing on the audio callback (default)

Takes effect at once: each position's room is made again.

#### `s_reflectionTailHighDecay`

Default `0.2`; archived; 0.1 to 1, number.

Spatial backend, with s_reflectionEngine engine: the late reverb's tone (#261). Its decay time above 8 kHz as a share of the room's; from 800 Hz to 8 kHz the share's square root, and below 800 Hz as the room gives, as air and soft surfaces take more of the highs. Each band starts as loud and dies sooner, so lower is duller. 1 is the room's; 0.2 (the default) was chosen by ear (#275). With either s_reflectionTail; the image sources and the early fill have their own, s_reflectionEarlyTone. Takes effect at once.

#### `s_reflectionTailLevel`

Default `0`; archived; -12 to 12, number.

Spatial backend, with s_reflectionEngine engine: the late reverb's strength (#261), its level in dB, apart from its length. 0 (the default) is as calibrated against Steam Audio's. With either s_reflectionTail; the image sources and the early fill have their own, s_reflectionEarlyLevel (s_reflectionGain sets all of them). Takes effect at once.

#### `s_reflectionType`

Default `convolution`; archived, latched.

Spatial backend: "convolution" convolves each whole reflection response; "hybrid" convolves the first 0.2 s and models the rest (usually slower with few positions). Requires snd_restart.

#### `s_show`

Default `0`; cheat.

Debugging output (used sound files).

#### `s_spatialBlock`

Default `256`; archived, latched.

Spatial backend: frames per mix block, 64, 128 or 256. Smaller blocks follow movement and reach the device sooner, at more cost per frame. Requires snd_restart.

#### `s_spatialDriver`

Default `auto`; archived, latched.

Spatial backend: how audio reaches the device.

- `auto`: rendered in the device's callback where that is measured to work (SDL, PipeWire, Core Audio), otherwise push; push also with reflections heavier than s_profile reflections with no lane (s_reflectionBlock 0), or after the callback runs late repeatedly (until snd_restart)
- `pull`: rendered in the device's callback with any driver that can (SDL; WASAPI, experimental: not yet tested on Windows)
- `push`: mixed ahead into the device's buffer, on the mixer thread (s_spatialThread) or the main thread

Requires snd_restart.

#### `s_spatialGlide`

Default `2`; archived; 0 to 2, integer.

Spatial backend: how a sound's direction and gains move between the game's updates.

- `0`: each update's values over the next mix block
- `1`: over the time to the next update, reaching each update's values one update later
- `2`: as 1, with the direction aimed where it will be at the next update if it keeps turning

Gaps over 100 ms are not glided across.

#### `s_spatialHRTF`

Default `1`; archived; 0 to 1, integer.

Spatial backend: 1 = 3D sound with HRTF (headphones, needs Steam Audio), 0 = classic left/right panning.

#### `s_spatialMixAhead`

Default `0`; archived; 0 to 0.25, number.

Spatial backend: seconds of audio mixed ahead of the playback position. 0 picks 0.02 with the mixer thread (s_spatialThread) and 0.04 without it, or when s_spatialDriver auto mixes ahead because the device callback would be late. Lower values cut latency; if crackling is heard, raise it and check s_info for underruns.

#### `s_spatialPeriod`

Default `0`; archived, latched.

Spatial backend: the device period in frames when rendering in the device's callback (s_spatialDriver), 64 to 1024, a power of two; 0 picks 128, or 256 with Steam Audio's reflections (s_reflections). The mix block is made no larger. Requires snd_restart.

#### `s_spatialProfile`

Default `0`; 0 to 1, integer.

Spatial backend: time each stage of the mix (the voices' reading, sends, filters and renderer, the bus, the reflections and the rest) and of the game side's work each frame, and print the times with s_info, since the last s_info. Off, each stage costs one test. Takes effect at once.

#### `s_spatialShow`

Default `0`.

Spatial backend: print underruns as they happen.

#### `s_spatialTestLateCallback`

Default `0`; cheat.

Spatial backend, tests only: microseconds each device callback busy-waits, to make it run late.

#### `s_spatialThread`

Default `1`; archived, latched; 0 to 1, integer.

Spatial backend: with s_spatialDriver push, mix on a thread of its own (SDL sound driver only), so frame hitches don't cause crackles. Needs snd_restart.

#### `s_steamAudioLib`

Default `SP_STEAMAUDIO_LIB` (set in the code); archived, latched.

Spatial backend: Steam Audio library to load for HRTF, a file name (searched by the system and next to the executable) or a full path. Requires snd_restart.

#### `s_testsound`

Default `0`; cheat.

Debugging tool that plays a simple sine wave tone to test the sound system.

### `code/sdl/sdl_snd.c`

#### `s_driver`

Default `auto` or `sdl`, by build; archived, latched.

Sound output driver:

- `auto`: the native driver below where it runs, otherwise SDL; SDL when the SDL_AUDIODRIVER environment variable names another driver
- `pipewire`: a PipeWire stream (libpipewire-0.3, s_pipewireLib), on Linux; SDL if it doesn't start
- `coreaudio`: Core Audio's output unit on the default output device, on macOS; SDL if it doesn't start
- `sdl`: SDL2's audio (every platform)

#### `s_sdlBits`

Default `16`; archived, latched; 8 to 16, integer.

Bits per-sample to request for SDL audio output (possible options: 8 or 16). When set to 0 it uses 16.

#### `s_sdlCapture`

Default `1`; archived, latched.

Set to 1 to enable SDL audio capture.

#### `s_sdlChannels`

Default `2`; archived, latched; 1 to 2, integer.

Number of audio channels to request for SDL audio output. The Quake 3 audio mixer only supports mono and stereo. Additional channels are silent.

#### `s_sdlDevSamps`

Default `0`; archived, latched.

Number of audio samples to provide to the SDL audio output device. When set to 0 it picks a value based on s_sdlSpeed.

#### `s_sdlMixSamps`

Default `0`; archived, latched.

Number of audio samples for Quake 3's audio mixer when using SDL audio output.

### `code/unix/pipewire_snd.c`

#### `s_pipewireLib`

Default `libpipewire-0.3.so.0`; archived, latched, protected.

PipeWire's client library, loaded when s_driver is auto or pipewire. Read once, when it first loads: a change takes effect when the game restarts.

### `code/unix/linux_snd.c`

#### `s_driver`

Default `alsa` or `oss`; archived, latched.

Sound output driver of a build without SDL, which has one: alsa on Linux, oss on other systems.

#### `sndbits`

Default `16`; archived, latched.

Bit resolution.

#### `sndchannels`

Default `2`; archived, latched.

Number of channels.

#### `snddevice`

Default `/dev/dsp`; archived, latched.

No description in the code.

#### `sndspeed`

Default `0`; archived, latched.

No description in the code.

### `code/win32/win_snd.c`

#### `s_driver`

Default `defdrv` (set in the code); archived, latched.

Sound output driver of a Windows build without SDL (MSVC, or MinGW with USE_SDL=0):

- `wasapi`: WASAPI, the default on Windows 7 and later; with s_spatialDriver pull it renders in the device's callback (experimental: not yet run on Windows)
- `dsound`: DirectSound, the default before Windows 7, and what plays when WASAPI doesn't start

#### `s_wasapiExclusive`

Default `0`; archived, latched; 0 to 1, integer.

WASAPI: open the device in exclusive mode, at its smallest period. Other applications are silent meanwhile; falls back to shared mode if the device refuses.

#### `s_wasapiLowLatency`

Default `1`; archived, latched; 0 to 1, integer.

WASAPI shared mode: run at the audio engine's smallest period (Windows 10+, IAudioClient3) when the sound runs at the engine's own rate. 0 uses the engine's default period (usually 10 ms).
<!-- END cvar reference -->
