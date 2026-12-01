# Bot movement tests (#75)

`run_bot_speed.py` measures what `bot_strafejump` does to how fast bots move.
It plays the same matches with strafe-jumping off and on and compares the
bots' horizontal speed from `bot_speedstats`.

```
make release
tests/bots/run_bot_speed.py            # q3dm6, q3dm7, q3dm12, q3dm17; 6 seeds; 5 game minutes per match
tests/bots/run_bot_speed.py --ffa      # free for all: reported, not pass/fail
```

Needs retail `baseq3` (`--basepath`, default `~/Downloads/q3a`). All 48 matches
take a few seconds.

## How it measures

- **Deterministic mode.** Each match runs with `com_deterministic 1` (see
  `tests/determinism`), so every host frame runs one server frame back to
  back and a seed plays the same match every time. The bot AI still runs once
  per server frame. `timescale` is never used: a dedicated server runs the bot
  AI once per real frame, so speeding up time makes the bots think less often.
- **Paired seeds.** Off and on play from the same seeds 1–6. Real-time matches
  vary by 10% or more between identical runs, more than the difference being
  measured.
- **One team by default.** Every bot is on red in a team deathmatch, so the
  bots travel the map collecting items and never fight. Strafe-jumping changes
  how bots follow a route; in a free for all most of the time goes on fights.
- **Strong-bot settings:** `sv_fps 40`, `bot_thinktime 25`, skill 5, four bots
  (sarge, doom, xaero, hunter).
- **`bot_speedstats N`** prints, every N game seconds, the bots' average
  horizontal speed and the share of time above 400 ups and below 50 ups
  (standing, or stuck). Dead and spectating bots are left out.

A run passes when, on every map, the average over the seeds is higher with
strafe-jumping on, and the time below 50 ups is no more than 2 points higher.
The second check catches bots that get stuck.

## Results

Linux x86-64, 6 seeds × 5 game minutes per map.

| Map | Off | On | Faster on | Above 400 ups | Below 50 ups |
|---|---|---|---|---|---|
| q3dm6 | 153 ups | 155 ups (+1.2%) | 4 of 6 seeds | 0.0% → 2.5% | 43.8% → 43.7% |
| q3dm7 | 172 ups | 182 ups (+5.4%) | 5 of 6 | 0.0% → 2.3% | 40.4% → 39.0% |
| q3dm12 | 228 ups | 244 ups (+6.8%) | 4 of 6 | 0.8% → 6.2% | 16.1% → 14.0% |
| q3dm17 | 315 ups | 319 ups (+1.1%) | 4 of 6 | 13.7% → 16.8% | 8.9% → 8.7% |

With one team, bots stand around a lot on q3dm6 and q3dm7 once they hold the
items they want, in both settings.

Free for all (`--ffa`), the same maps and seeds:

| Map | Off | On | Faster on |
|---|---|---|---|
| q3dm6 | 264 ups | 255 ups (−3.2%) | 2 of 6 seeds |
| q3dm7 | 265 ups | 280 ups (+5.5%) | 6 of 6 |
| q3dm12 | 238 ups | 232 ups (−2.2%) | 2 of 6 |
| q3dm17 | 265 ups | 272 ups (+2.9%) | 5 of 6 |

CPMA (`--mod cpma --bots arQon,rat,aph,arQon`): q3dm6 155 → 162 ups (+4.6%,
6 of 6 seeds), q3dm17 277 → 282 ups (+2.0%, 4 of 6). CPMA sets its game mode
through its own settings and ignores `g_gametype`, so these are free-for-all
matches whichever mode the script asks for.

## What the numbers say

- Strafe-jumping makes bots faster while they travel, by 1–7% on average.
  The gain is small because the bots jump only on straight, gap-free
  stretches of walking route at least 200 units long. On these maps the
  route to the next item rarely has one: it bends, or reaches a jump pad, a
  ledge or the goal first. On q3dm17 with one team, a count over 75 seconds
  of four bots found 33 jumps started in 3,354 checks on the ground; most
  checks found less than 200 units of route.
- In a free for all, q3dm6 and q3dm12 come out 2–3% slower with strafe-jumping
  on, with 2 points more time below 50 ups. Why isn't known yet. Smoother,
  more frequent jumping is #24's work, and it should start by finding this.

## Fixed along the way

- **The straight-run checks traced at the wrong height.** AAS route points are
  at the height of a standing bot's origin, not on the floor, so the checks
  ran 24 units too high at the far end. Floor checks failed on downward slopes
  and the obstacle checks tested a sloping line.
- **The line tolerance was 40 units.** Walking links zig-zag between area
  edges even across open floor, so most straight runs were refused. It is 96
  now; the traces along the line still check for floor and obstacles.
- **Bots stuck on a jump pad that pushes straight up** (q3dm17, near
  (240, 53)), in both settings. The AAS has no reachability for that pad, and
  the botlib's check for a pad used without a plan looks back only two think
  frames, which at `bot_thinktime 25` is about 50 units. The bot bounced on
  the pad for the rest of the match. A bot in the air with no reachability
  now also looks straight down for a pad, follows its reachability if it has
  one, and otherwise steers towards its goal to drift off. On q3dm17 with one
  team this took bots without strafe-jumping from 301 to 315 ups.
