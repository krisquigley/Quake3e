# Rollback prototype (#44)

Is rollback netcode workable for physics-driven melee? This experiment answers
that before the game commits to it. It isn't game code: it is a native program on
the physics wrapper (`code/physics`), with scripted fighters in place of players.

    tests/rollback/run_rollback.py                       # the table below, 5 minutes of play per row (~1 minute)
    tests/rollback/run_rollback.py -- --latency 6 --delay 2 --seconds 60

## What it simulates

- **Fighters:** two kinematic capsules. Each has a dynamic Jolt sword, driven towards its pose by velocity, so blades deflect off each other and off bodies.
- **Moves:** three swing types (horizontal, overhead, thrust) with windup, strike and recovery frames. A blade on a body during the strike is a hit. Facing the attacker while blocking turns it into a block, and blade on blade is a clash.
- **Game rules:** turning is capped (360°/s, 180°/s mid-swing). Hits cause stun and knockback.
- **Netcode:** a fixed 60 Hz tick, with inputs only on the wire. Each packet carries the last 16 inputs, so a lost packet costs nothing unless several are lost in a row. Remote input is predicted by repeating the last one, or by also extrapolating the aim. A late input that differs from the prediction rewinds the peer to that tick and re-simulates.
- **Scripted fighters:** they close to sword range, circle and step in and out, aim with a wandering error, swing every 20–45 ticks when in range, and often block a swing they see coming (a 12% chance each frame of its windup). Each decides from its own peer's view, mispredictions included. Aim changes almost every frame, as with a mouse.
- **Determinism check:** after each run every input is delivered. Both peers must then match, tick for tick, a reference run that had every input on time. All 32 runs below do. A copy that skips restoring the game state fails at tick 0, so the check works.

## Results

Five minutes of continuous close combat per row. "One way" is half the round trip, so 50 ms one way is a 100 ms ping. Distances are in game units (32 per metre); 8 units is 25 cm.

- **opp jump:** how far the opponent's body moves when a rollback lands.
- **blended max /frame:** when the jump is eased out instead (20% of the gap per frame), the largest part of one frame's movement that comes from the correction.
- **false hits:** hits a player saw that never happened.
- **late hits:** real hits that a player first saw after the fact.

These hit counts are per player, against roughly 35–60 real hits a minute.

| one way | jitter | loss | delay | predict | rollbacks/s | resim avg / max | opp jump p95 / max | opp jumps >8u /min | blended max /frame | sword tip p95 | own body p95 | hits /min | false hits /min | late hits /min (avg / max frames) | frame ms p99 / max | same as reference |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 50 ms | 0 ms | 0% | 0 (0 ms) | repeat | 59.9 | 3.0 / 3 | 14.0 / 19.0 | 506.9 | 4.5 | 19.0 | 8.5 | 40.4 | 9.70 | 8.0 (1.4 / 3) | 0.05 / 0.15 | yes |
| 50 ms | 0 ms | 0% | 1 (16 ms) | repeat | 59.9 | 2.0 / 2 | 9.0 / 12.7 | 192.8 | 2.7 | 12.3 | 7.7 | 39.6 | 3.10 | 4.9 (1.2 / 2) | 0.04 / 0.12 | yes |
| 50 ms | 0 ms | 0% | 2 (33 ms) | repeat | 59.9 | 1.0 / 1 | 4.4 / 6.3 | 0.0 | 1.3 | 6.3 | 0.2 | 34.0 | 0.20 | 0.7 (1.0 / 1) | 0.03 / 0.17 | yes |
| 50 ms | 0 ms | 0% | 3 (50 ms) | repeat | 0.0 | 0.0 / 0 | 0.0 / 0.0 | 0.0 | 0.0 | 0.0 | 0.0 | 40.0 | 0.00 | 0.0 (0.0 / 0) | 0.01 / 0.06 | yes |
| 50 ms | 0 ms | 0% | 0 (0 ms) | aim | 59.8 | 3.0 / 3 | 14.3 / 19.0 | 527.9 | 4.1 | 19.4 | 8.5 | 45.8 | 8.50 | 8.2 (1.2 / 3) | 0.05 / 0.85 | yes |
| 50 ms | 0 ms | 0% | 1 (16 ms) | aim | 59.8 | 2.0 / 2 | 8.9 / 12.7 | 172.0 | 2.7 | 12.5 | 6.7 | 42.4 | 3.60 | 3.7 (1.0 / 1) | 0.04 / 0.11 | yes |
| 50 ms | 0 ms | 0% | 2 (33 ms) | aim | 59.7 | 1.0 / 1 | 4.5 / 6.3 | 0.0 | 1.3 | 6.3 | 0.2 | 34.0 | 0.50 | 0.4 (1.0 / 1) | 0.03 / 0.06 | yes |
| 50 ms | 0 ms | 0% | 3 (50 ms) | aim | 0.0 | 0.0 / 0 | 0.0 / 0.0 | 0.0 | 0.0 | 0.0 | 0.0 | 40.0 | 0.00 | 0.0 (0.0 / 0) | 0.01 / 0.06 | yes |
| 50 ms | 16 ms | 2% | 0 (0 ms) | repeat | 44.4 | 3.7 / 6 | 18.2 / 29.5 | 450.4 | 6.2 | 24.8 | 11.3 | 44.0 | 8.40 | 9.3 (1.8 / 5) | 0.06 / 0.11 | yes |
| 50 ms | 16 ms | 2% | 1 (16 ms) | repeat | 44.4 | 2.7 / 5 | 12.7 / 25.3 | 222.0 | 5.0 | 18.1 | 8.5 | 42.6 | 4.70 | 6.9 (1.4 / 3) | 0.05 / 0.09 | yes |
| 50 ms | 16 ms | 2% | 2 (33 ms) | repeat | 44.4 | 1.7 / 4 | 6.3 / 19.0 | 63.3 | 3.6 | 11.7 | 6.6 | 37.8 | 1.80 | 2.3 (1.3 / 2) | 0.04 / 0.08 | yes |
| 50 ms | 16 ms | 2% | 3 (50 ms) | repeat | 30.1 | 1.0 / 3 | 3.7 / 12.7 | 1.6 | 2.6 | 6.3 | 0.8 | 35.6 | 0.20 | 0.3 (1.0 / 1) | 0.03 / 0.07 | yes |
| 50 ms | 16 ms | 2% | 0 (0 ms) | aim | 44.3 | 3.7 / 6 | 18.0 / 31.5 | 442.2 | 6.1 | 25.4 | 8.5 | 46.6 | 7.60 | 7.9 (1.3 / 4) | 0.06 / 0.11 | yes |
| 50 ms | 16 ms | 2% | 1 (16 ms) | aim | 44.3 | 2.7 / 5 | 12.7 / 31.7 | 222.0 | 6.0 | 18.2 | 7.7 | 44.0 | 3.70 | 6.2 (1.2 / 3) | 0.05 / 0.13 | yes |
| 50 ms | 16 ms | 2% | 2 (33 ms) | aim | 44.3 | 1.7 / 4 | 6.8 / 25.2 | 63.5 | 4.9 | 11.9 | 6.8 | 39.4 | 1.50 | 1.8 (1.0 / 1) | 0.04 / 0.06 | yes |
| 50 ms | 16 ms | 2% | 3 (50 ms) | aim | 30.0 | 1.0 / 3 | 4.5 / 13.4 | 1.3 | 2.7 | 6.3 | 0.9 | 35.4 | 0.30 | 0.1 (1.0 / 1) | 0.03 / 0.07 | yes |
| 100 ms | 0 ms | 0% | 0 (0 ms) | repeat | 59.9 | 6.0 / 6 | 27.6 / 41.2 | 800.0 | 8.2 | 36.8 | 16.2 | 57.2 | 16.90 | 26.9 (2.0 / 6) | 0.09 / 0.14 | yes |
| 100 ms | 0 ms | 0% | 1 (16 ms) | repeat | 59.8 | 5.0 / 5 | 21.6 / 33.7 | 439.1 | 6.4 | 25.3 | 12.5 | 52.0 | 11.30 | 18.9 (2.0 / 5) | 0.08 / 0.17 | yes |
| 100 ms | 0 ms | 0% | 2 (33 ms) | repeat | 59.9 | 4.0 / 4 | 14.7 / 25.3 | 316.4 | 5.1 | 19.1 | 9.8 | 51.4 | 6.90 | 13.3 (1.6 / 4) | 0.07 / 0.14 | yes |
| 100 ms | 0 ms | 0% | 3 (50 ms) | repeat | 59.9 | 3.0 / 3 | 9.5 / 19.0 | 166.1 | 3.8 | 14.1 | 6.8 | 46.4 | 3.80 | 7.1 (1.5 / 3) | 0.06 / 0.14 | yes |
| 100 ms | 0 ms | 0% | 0 (0 ms) | aim | 59.9 | 6.0 / 6 | 27.9 / 39.4 | 786.9 | 7.7 | 40.2 | 18.6 | 55.8 | 18.90 | 20.1 (1.7 / 6) | 0.09 / 0.16 | yes |
| 100 ms | 0 ms | 0% | 1 (16 ms) | aim | 59.8 | 5.0 / 5 | 21.1 / 33.7 | 456.2 | 6.6 | 30.3 | 14.4 | 53.8 | 13.80 | 13.1 (1.5 / 5) | 0.08 / 0.14 | yes |
| 100 ms | 0 ms | 0% | 2 (33 ms) | aim | 59.8 | 4.0 / 4 | 14.7 / 28.8 | 332.5 | 5.2 | 23.8 | 10.5 | 45.8 | 8.70 | 10.6 (1.4 / 4) | 0.06 / 0.11 | yes |
| 100 ms | 0 ms | 0% | 3 (50 ms) | aim | 59.8 | 3.0 / 3 | 11.0 / 19.0 | 177.5 | 4.1 | 16.8 | 6.8 | 43.0 | 6.40 | 4.6 (1.2 / 2) | 0.06 / 0.13 | yes |
| 100 ms | 33 ms | 5% | 0 (0 ms) | repeat | 36.7 | 7.2 / 10 | 33.3 / 58.9 | 533.7 | 11.5 | 40.6 | 17.8 | 62.2 | 13.70 | 31.1 (2.4 / 8) | 0.11 / 0.24 | yes |
| 100 ms | 33 ms | 5% | 1 (16 ms) | repeat | 36.7 | 6.2 / 9 | 27.0 / 50.7 | 468.3 | 9.9 | 34.9 | 17.0 | 55.4 | 10.50 | 24.6 (2.4 / 7) | 0.10 / 0.91 | yes |
| 100 ms | 33 ms | 5% | 2 (33 ms) | repeat | 36.7 | 5.2 / 8 | 21.9 / 44.3 | 351.5 | 8.9 | 29.3 | 12.9 | 54.6 | 6.10 | 21.1 (2.0 / 6) | 0.09 / 0.22 | yes |
| 100 ms | 33 ms | 5% | 3 (50 ms) | repeat | 36.7 | 4.2 / 7 | 17.0 / 44.3 | 255.6 | 8.4 | 24.4 | 8.0 | 49.0 | 6.00 | 13.0 (1.7 / 6) | 0.07 / 0.21 | yes |
| 100 ms | 33 ms | 5% | 0 (0 ms) | aim | 36.7 | 7.2 / 10 | 33.7 / 56.9 | 557.8 | 11.0 | 46.3 | 19.8 | 59.4 | 15.90 | 28.6 (2.2 / 7) | 0.11 / 0.16 | yes |
| 100 ms | 33 ms | 5% | 1 (16 ms) | aim | 36.7 | 6.2 / 9 | 28.0 / 50.7 | 449.5 | 9.6 | 39.7 | 17.3 | 58.8 | 12.40 | 23.0 (2.0 / 6) | 0.09 / 0.17 | yes |
| 100 ms | 33 ms | 5% | 2 (33 ms) | aim | 36.7 | 5.2 / 8 | 21.9 / 44.3 | 339.5 | 8.4 | 32.5 | 13.5 | 53.2 | 10.80 | 17.3 (1.6 / 5) | 0.08 / 0.11 | yes |
| 100 ms | 33 ms | 5% | 3 (50 ms) | aim | 36.6 | 4.2 / 7 | 17.3 / 38.0 | 253.3 | 7.6 | 27.0 | 10.3 | 48.8 | 7.30 | 9.0 (1.7 / 4) | 0.07 / 0.11 | yes |

The frame times come from one machine (a desktop CPU) and change between runs; every other column is the same on every run of the same seed.

Every row above is seed 1, and each row is a different match: the fighters decide from what they see, so they fight differently in each setup. Differences under about 1 hit a minute between rows are noise. The ranges below are over seeds 1–6, 5 minutes each:

| one way | delay | rolled back (frames) | predict | hits /min | false hits /min | late hits /min |
|---|---|---|---|---|---|---|
| 50 ms | 0 | 3 | repeat | 40–50 | 6.1–9.7 | 8.0–9.8 |
| 50 ms | 1 (16 ms) | 2 | repeat | 40–45 | 2.0–4.3 | 4.8–6.1 |
| 50 ms | 2 (33 ms) | 1 | repeat | 34–40 | 0.2–1.0 | 0.7–1.6 |
| 50 ms | 2 (33 ms) | 1 | aim | 34–40 | 0.4–1.2 | 0.3–0.7 |
| 100 ms | 2 (33 ms) | 4 | repeat | 48–55 | 6.5–7.3 | 12.6–13.9 |
| 100 ms | 3 (50 ms) | 3 | repeat | 46–54 | 3.6–4.7 | 7.1–10.2 |
| 100 ms | 3 (50 ms) | 3 | aim | 43–48 | 4.4–7.2 | 4.2–6.0 |
| 100 ms | 4 (66 ms) | 2 | repeat | 39–51 | 2.1–3.5 | 3.4–5.5 |
| 100 ms | 5 (83 ms) | 1 | repeat | 35–43 | 0.2–1.1 | 1.0–1.9 |
| 100 ms | 5 (83 ms) | 1 | aim | 35–43 | 0.2–1.0 | 0.3–1.0 |

    for s in 1 2 3 4 5 6; do rollback_proto --latency 6 --delay 5 --seed $s; done

## Findings

1. **Determinism holds, in one binary.** Jolt swords collide, deflect and get rewound about 60 times a second, and both peers still end bit-identical to the reference in all 32 runs (5 minutes each). Skipping either the physics restore or the game-state restore fails the check. This is the same binary on one CPU. Matching across machines and compilers is what `tests/physics` checks, for the physics alone.
2. **CPU cost is negligible at this size.** A tick costs about 10 µs, and the slowest frames stay under 1 ms. The few frames near 1 ms are scheduling noise, also seen on rows that roll back only 3 ticks. The real scene will cost more: the map's collision, more bones per fighter (#47). Re-measure then. About 8 re-simulated ticks have to fit in a 16 ms frame, so a tick must stay under about 0.5 ms.
3. **What decides hit quality is how many frames get rolled back, not the ping.**
   - With about 1 frame rolled back (input delay = one-way latency − 1 frame), hits are nearly clean at either ping: 0.2–1.1 false and 0.3–1.9 late hits a minute, out of 35–45.
   - At 2 frames that rises to 2–4 false and 3–6 late.
   - At 3 or more, to 4–10 false and 7–14 late, a quarter to half of all hits.
   - Late hits are at most 1 frame late when only 1 frame is rolled back.
4. **So input delay tracks ping.**
   - At 100 ms ping, 2 frames (33 ms) is enough, as with fighting games (GGPO's default is 2 frames).
   - At 200 ms ping it takes 5 frames (83 ms), which makes the controls feel heavier.
   - With jitter and loss the effective latency is higher, and so is the delay needed.
5. **The opponent needs blending.** Without it, the body jumps up to 19–59 units, several times a second. Easing the correction out keeps the correction's share of each frame's movement under about 6 units at 100 ms ping (1.3 with a 2-frame delay and a steady connection), and under 12 at 200 ms.
6. **Aim extrapolation is a trade, not a win.**
   - It turns some late hits into false ones.
   - At 1 frame rolled back it roughly halves late hits, for about the same false hits.
   - At 3 frames it cuts late hits by a third but adds false ones.
   - Extrapolating only over a frame or two is worth trying in the real game, with people.
7. **False hits are short-lived.** Measured with a variant that records how long each false hit stays on screen:
   - At 100 ms ping with no delay, 93 of 97 were gone within 3 frames, and none lasted more than 4.
   - At 200 ms with jitter, loss and a 2-frame delay, 48 of 61 were gone within 3 frames, and none lasted more than 7.

## Recommendation: go, with conditions

Use rollback for melee, with these conditions:

- **Input delay:** adaptive, so that about 1 frame is rolled back: the one-way latency in frames minus 1, from 2 frames at 100 ms ping to 5 at 200 ms. Allowing 2 rollback frames to keep the controls lighter at high ping doubles the wrong hits, but may be the better trade there; that is for play-testing.
- **Matchmaking:** prefer low ping, and show it. Somewhere between 100 and 200 ms the delay starts to feel heavy; play-testing should set the limit, since only those two pings were run.
- **Blending:** blend remote corrections, for bodies and for blades not mid-swing. Never blend the local player's own position. A late hit on you is the knockback itself.
- **Hit feedback:** hold back the sounds and effects that confirm a hit by about 3 frames (finding 7). Show the swing's contact right away and the score effects on confirmation.
- **Prediction:** repeat the remote player's last input, and try short aim extrapolation as a tuning option.

**What this doesn't answer:**
- **Feel:** these are scripted fighters, not people. Their aim changes almost every frame, so they are probably a worst case, but play-testing is still needed. Do that once the skeleton (#47) and the rollback netcode (#49) give a playable build.
- **Swing timing:** windup lengths weren't varied. Shorter windups probably make rollback harder, but that wasn't measured.
- **Clocks:** the peers here share a perfect clock. A real implementation needs time sync and drift correction.
