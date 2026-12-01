# Bot movement tests (#75)

`run_bot_speed.py` measures what `bot_strafejump` does to how fast bots move.
It plays the same matches with strafe-jumping off and on and compares the
bots' horizontal speed from `bot_speedstats`.

```
make release
tests/bots/run_bot_speed.py                 # q3dm6, q3dm7, q3dm12, q3dm17 x ffa, team x 30 seeds: about 20 s
tests/bots/run_bot_speed.py --verbose       # also every seed's speeds
tests/bots/run_bot_speed.py --mod cpma --bots arQon,rat,aph,arQon --modes ffa
```

Needs retail `baseq3` (`--basepath`, default `~/Downloads/q3a`).

## How it measures

- **Deterministic mode.** Each match runs with `com_deterministic 1` (see
  `tests/determinism`), so every host frame runs one server frame back to
  back and a seed plays the same match every time. The bot AI still runs once
  per server frame. `timescale` is never used: a dedicated server runs the bot
  AI once per real frame, so speeding up time makes the bots think less often.
- **Paired seeds.** Off and on play from the same seeds 1–30. The two matches
  of a seed part ways at the first jump, so each seed is one noisy sample:
  per-seed differences of 50 ups are common. Real-time matches are worse:
  identical runs differ by 10% or more.
- **Two modes.** `ffa` is a free for all: the bots fight and travel. `team`
  puts every bot on red in a team deathmatch, so they only travel the map
  collecting items, and stand around once they have them. CPMA sets its game
  mode through its own settings and ignores `g_gametype`, so use `--modes ffa`
  with it.
- **Strong-bot settings:** `sv_fps 40`, `bot_thinktime 25`, skill 5, four bots
  (sarge, doom, xaero, hunter).
- **`bot_speedstats N`** prints, every N game seconds, the bots' average
  horizontal speed and the share of time above 400 ups and below 50 ups
  (standing, or stuck). Dead and spectating bots are left out. It samples
  once per `SV_BotFrame`: once per server frame on a dedicated server, once
  per client frame on a listen server.

A run passes when:
- for every map and mode, strafe-jumping bots are not significantly slower
  (the paired t statistic over the seeds is above −2), and their time below
  50 ups is not higher by over 2 points with a paired t above 2 (this catches
  bots that get stuck: the jump pad bug below added 10 points);
- over all maps and modes, the relative gain is significant (t above 2).

A single map is not required to be faster: on most of these maps the effect
is smaller than the seed-to-seed noise.

## Results

Linux x86-64, 30 seeds × 5 game minutes per map and mode.

| Mode | Map | Off | On | t | Above 400 ups | Below 50 ups |
|---|---|---|---|---|---|---|
| ffa | q3dm6 | 260 ups | 261 ups (+0.4%) | +0.3 | 0.4% → 5.4% | 8.9% → 10.5% |
| ffa | q3dm7 | 271 ups | 281 ups (+3.8%) | +6.4 | 0.6% → 5.5% | 7.2% → 6.9% |
| ffa | q3dm12 | 231 ups | 231 ups (0.0%) | 0.0 | 1.3% → 4.6% | 12.0% → 12.6% |
| ffa | q3dm17 | 265 ups | 270 ups (+1.9%) | +3.3 | 3.8% → 8.4% | 6.5% → 6.7% |
| team | q3dm6 | 147 ups | 149 ups (+1.9%) | +0.4 | 0.0% → 2.7% | 45.4% → 46.0% |
| team | q3dm7 | 168 ups | 183 ups (+8.8%) | +2.2 | 0.0% → 2.5% | 41.9% → 38.1% |
| team | q3dm12 | 234 ups | 236 ups (+1.1%) | +0.6 | 1.1% → 6.8% | 14.5% → 16.1% |
| team | q3dm17 | 304 ups | 314 ups (+3.3%) | +1.5 | 13.3% → 16.3% | 12.3% → 8.7% |

Overall, strafe-jumping bots are 2.6% faster (t +2.9). The gain is clear on
q3dm7 and in free for all on q3dm17; on q3dm6 and q3dm12 it is lost in the
noise.

CPMA, `--modes ffa`, the CPMA bots arQon, rat, aph and arQon: +3.0% on q3dm6
(t +5.5), and no significant change on q3dm7, q3dm12 or q3dm17; +1.1% overall
(t +0.9). CPMA's bots use the botlib's movement only part of the time.

## What the numbers say

- Strafe-jumping makes bots a little faster, a few percent at most, and bots
  spend much more time above 400 ups.
- The gain is small because bots jump only on straight, gap-free stretches of
  walking route at least 200 units long, and on these maps the route to the
  next item rarely has one: it bends, or reaches a jump pad, a ledge or the
  goal first. On q3dm17 with one team, a count over 75 seconds of four bots
  found 33 jumps started in 3,354 checks on the ground; most checks found
  less than 200 units of route.
- Jumping on more of the route (curved paths, shorter runs) is #24's work.
  So is the take-off frame: at `sv_fps 40` a bot has risen about 6 units on
  the think after it jumps, which `AAS_OnGround` (10 units) still counts as
  on the ground, so that jump gets no air steering unless the run checks pass
  again.

## Fixed along the way

- **The straight-run checks traced at the wrong height.** AAS route points are
  at the height of a standing bot's origin, not on the floor, so the checks
  ran 24 units too high at the far end. Floor checks failed on downward slopes
  and the obstacle checks tested a sloping line.
- **The line tolerance was 40 units.** Walking links zig-zag between area
  edges even across open floor, so most straight runs were refused. It is 96
  now; the traces along the line still check for floor and obstacles.
- **The air-strafe angle assumed 0.71 × pm_maxspeed all the time.** id's game
  code scales bot input so the larger of forward and side is full, which
  gives the full 320 ups of wish speed in any direction. Only with jump held
  (upmove 127) does `PM_CmdScale` cut it, to between 0.71 and 0.82 of it. The
  angle now uses 320 while rising and 0.71 × 320 while jump is held.
- **The strafe-jump flag outlived the jump.** It now ends on every ground
  frame of `BotMoveToGoal` and whenever the game AI moves the bot itself
  (`BotMoveInDirection`, in fights), so a knockback or combat jump is never
  steered as a strafe jump.
- **Bots stuck on a jump pad that pushes straight up** (q3dm17, near
  (240, 53)), with strafe-jumping on or off. The AAS has no reachability for
  that pad, and the botlib's check for a pad used without a plan looks back
  only two think frames, about 50 units at `bot_thinktime 25`, so the bot
  bounced on the pad for the rest of the match. A bot in the air with no
  reachability and almost no horizontal speed now looks for a pad on the
  floor right below it, follows the pad's reachability if it has one, and
  otherwise steers towards its goal to drift off.
