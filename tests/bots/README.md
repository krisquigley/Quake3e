# Bot tests

- [Movement](#bot-movement-tests-75): `run_bot_speed.py`, `bot_strafejump` (#75).
- [A fighting retreat](#a-fighting-retreat-373): `run_bot_fight.py`, `bot_fightretreat` (#373).
- [Perception](#perception-vision-hearing-and-memory-374): `run_bot_perception.py`, `bot_perception`, `bot_hearing` (#374).
- [Facing the way of travel](#facing-the-way-of-travel-381): `run_bot_facemove.py`, `bot_faceMove` (#381).

## Bot movement tests (#75)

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

### How it measures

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

### Results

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

### What the numbers say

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

### Fixed along the way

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

## A fighting retreat (#373)

`run_bot_fight.py` measures what `bot_fightretreat` does to a bot that is
low on health. It plays the same duels with the cvar off and on.

```
make release BUILD_CLIENT=0 && make qvm-pk3
tests/bots/run_bot_fight.py                          # q3tourney2, q3dm17 x 20 seeds: about 10 s
tests/bots/run_bot_fight.py --hurt hunter --opponent sarge --seeds 40
```

It needs retail `baseq3` and this repo's game code (`zz-quake3e-game.pk3`),
which it copies into each duel's home folder.

### What the cvar does

Without it a bot below 60 health (or 80 with under 40 armour) wants to
retreat whatever the situation: it leaves fights for the nearest item, and
won't take on an opponent who hasn't seen it. With `bot_fightretreat 1`
(`code/game/ai_dmq3.c`, `ai_dmnet.c`):

- **It fights when running can't work:** the enemy is in sight and either
  close (400 units) and facing it, or there is no health or armour item
  within 3 seconds' run (1.5 seconds when the enemy has just hit it and
  faces it). A retreating bot turns back to fight when that becomes true,
  or when the enemy looks weaker (below), and for nothing else.
- **It finishes a weaker enemy:** it counts the damage it deals its enemy,
  and the damage it sees the enemy take, over the last 10 seconds, and
  fights and chases while that leaves the enemy less than its own health
  and armour. It can't see the enemy's armour, so it plans for 100 health
  and 100 armour. Counting only 100 health made hurt bots chase enemies
  that still had armour: in these duels they died 7% (sarge) and 17%
  (hunter) more and killed no more.
- **The thresholds follow its character:** the "very low" health is
  `60 + 40 × (self-preservation − aggression)`, between 20 and 90, "low" is
  20 more, and the armour that makes "low" bearable is
  `20 + 40 × self-preservation`. A bot with both at 0.5 keeps 60, 80 and 40.
- **It commits:** once it decides to fight, it fights that enemy until it
  loses sight of it.
- **It shoots while retreating:** every bot aims at an enemy in sight while
  retreating; before, only those with attack skill above 0.3 did.
- **It doesn't ignore a close enemy:** an opponent who hasn't seen it is
  left alone only beyond 500 units. That choice is made as before, from the
  bot's own health and weapons: the questions above are about the enemy it
  already has, so they aren't asked about a new one.

### How it measures

- **Duels.** Two skill 5 bots, sarge and hunter by default, `sv_fps 40`,
  `bot_thinktime 25`, in deterministic mode (`com_deterministic 1`) as
  above; `timescale` is never used. The bot in client slot 0 spawns with 40
  health every life (`bot_testhealth`, which works only with cheats on, so
  the map is started with `devmap`); its opponent spawns with the usual 125. Both play with the
  same `bot_fightretreat`.
- **`bot_fightstats N`** makes every bot print its totals every N game
  seconds: seconds with an opponent alive, in sight and within 500 units
  ("close"), and of those not in the fight node ("unengaged": retreating,
  collecting an item, or ignoring the opponent); fights dropped for a
  retreat, an item or a chat with the opponent alive, in sight and within
  500 units; seconds retreating; shots fired retreating and in fights;
  kills and deaths.
- A run passes when the hurt bot is unengaged for a smaller share of its
  close time, drops fewer fights per minute of close time, and doesn't
  kill significantly less (paired t of kills per seed above −2).

### Results

Linux x86-64, 40 seeds × 5 game minutes per map; the hurt bot's totals.

| Hurt bot | Map | Cvar | Close | Unengaged | Drops per close minute | Retreating | Shots retreating | Kills | Deaths |
|---|---|---|---|---|---|---|---|---|---|
| sarge | q3tourney2 | 0 | 598 s | 88% | 10.0 | 1454 s | 4147 | 65 | 648 |
| sarge | q3tourney2 | 1 | 620 s | 31% | 1.6 | 535 s | 1749 | 112 | 682 |
| sarge | q3dm17 | 0 | 901 s | 92% | 1.5 | 4970 s | 21035 | 244 | 1277 |
| sarge | q3dm17 | 1 | 934 s | 33% | 0.4 | 1974 s | 9030 | 251 | 1373 |
| hunter | q3tourney2 | 0 | 722 s | 68% | 11.8 | 1231 s | 5855 | 496 | 265 |
| hunter | q3tourney2 | 1 | 730 s | 22% | 0.7 | 572 s | 1662 | 477 | 313 |
| hunter | q3dm17 | 0 | 951 s | 87% | 3.5 | 4991 s | 12415 | 694 | 697 |
| hunter | q3dm17 | 1 | 989 s | 30% | 0.3 | 2148 s | 6558 | 697 | 833 |

- The hurt bot stays in the fight: unengaged for 32% of its close time
  instead of 90% (sarge), 27% instead of 79% (hunter), and it drops a fight
  with the enemy close and in sight about once a minute (sarge) or every
  two minutes (hunter) of close time, instead of five and seven times a
  minute.
- It retreats about 40% as long. While it does, it fires about as often as
  before (sarge 4.3 shots a second against 3.9, hunter 3.0 against 2.9):
  skill 5 bots already aimed while retreating, so the change there only
  reaches bots with attack skill 0.3 or less.
- Sarge, aggressive and careless, kills 17% more (363 against 309, paired
  t +2.1) and dies 7% more (2055 against 1925). Hunter, as careful as he
  is aggressive, kills as often (1174 against 1190) and dies 19% more
  (1146 against 962): a bot at 40 health that stands and fights a
  full-health one loses more of those fights than it would by running.
- With the cvar at 0 the game code plays exactly as before: deterministic
  four-bot matches on q3dm17, q3tourney2 and q3dm6, and CTF on q3ctf1, seeds
  1–5, give the same
  first 150 kills with this game code and with main's.

## Perception: vision, hearing and memory (#374)

`run_bot_perception.py` measures what `bot_perception` and `bot_hearing`
do: whether bots still find enemies through walls or behind them, how long
they take to react to someone who comes into view, and what they do about
what they hear. It plays the same matches three ways: off, vision
(`bot_perception 1`) and vision plus hearing (`bot_perception 1`,
`bot_hearing 1`).

```
make release BUILD_CLIENT=0 && make qvm-pk3
tests/bots/run_bot_perception.py                     # q3dm6, q3dm17, q3tourney2 x 10 seeds: about 7 s
tests/bots/run_bot_perception.py --maps q3dm17 --seeds 3 --verbose
```

It needs retail `baseq3` and this repo's game code (`zz-quake3e-game.pk3`).

### What `bot_perception` does

Without it a bot takes on any enemy in line of sight within a field of view
of 90 to 171 degrees, by distance, and in any direction (360 degrees) when
it has just been hurt or the enemy is shooting; once it has an enemy it
knows where that enemy is whenever there is line of sight, in any direction.
With `bot_perception 1` (`code/game/ai_dmq3.c`, `ai_dmnet.c`) the bot
perceives through the engine's `trap_PerceptionBatch_KQ`
(`code/qcommon/perc_batch.h`, [game.md](../../docs/game-api/game.md#ai-perception-trap_perceptionbatch_kq)):

- **A view cone.** It takes on only an enemy it has spotted in its 120
  degree view cone, whatever happens to it. Spotting takes time: 0.15 to
  0.45 seconds at the centre of view within 512 units, by the bot's
  alertness, longer towards the edge of the cone and further away, shorter
  for a moving enemy. Line of sight is `BotEntityVisible`'s traces, as
  before.
- **Tracking.** It keeps track of the enemy it fights within 180 degrees
  while it has line of sight; outside that, or behind a wall, the enemy is
  out of sight and it chases as before.
- **When hit**, unless it has the attacker in sight, it learns only roughly
  where the hit came from: within 48 units plus 30% of the distance.
- **It looks where an enemy was.** Walking with no enemy in sight, it looks
  at where it last saw an enemy, or roughly where a hit came from, while it
  still remembers (confidence above 0.25: about 3 seconds); an enemy out of
  sight is aimed at where the bot remembers it.
- **It loses track.** Memory fades over 4 seconds; a chase also ends when the bot
  has no idea any more where its enemy is (before, only after 10 seconds or at
  the last seen spot), and it stops aiming at an enemy it has forgotten.
- **Team modes too.** An enemy flag or cube carrier counts as visible, and
  an enemy counts in the team AI's tally of visible players, only once the
  bot has spotted it. Team mates are still seen in every direction.

`bot_perceptionstats N` prints each bot's totals every N game seconds, with
the cvars on or off; `run_bot_perception.py` explains the fields.

### What `bot_hearing` adds

With `bot_hearing 1` as well as `bot_perception 1` the bot also hears, through
the engine's `PE_HEAR` (`trap_PerceptionBatch_KQ` version 2):

- **Sounds.** The game queues every sound a player makes as it happens
  (`BotSoundEvent` and `BotPlayerSoundEvents` in `ai_dmq3.c`, called from
  `G_AddEvent` and `ClientThink_real`): footsteps (heard to 400 units in the
  open), jumps and jump pads (600), landings (700), shots (1300; the
  gauntlet 500), item pickups (600), pain (800) and taunts (1000), and
  explosions (1600) and bouncing grenades (500) where they happen. A bot
  puts an explosion down to its owner only if it heard or saw that owner
  in the last 2 seconds, so it learns nothing of where the owner is. Id's
  code ignored all of these
  (`BotCheckEvents`, the `FIXME` on `EV_FIRE_WEAPON`).
- **What it hears.** Each think the bot sends the engine the sounds its
  opponents made since its last one. The engine halves the range through a
  wall (a straight line through the map's solid brushes) and cuts it to 30%
  out of the potentially visible set or behind a closed door; the
  loudness at the ear is `1 - distance / range`. A heard sound goes into the
  same memory as a hit, roughly where it came from: off by up to 32 units
  plus 10% to 20% of the distance by loudness, half as much again when
  muffled (a wall, a closed door, out of the visible set), with confidence
  0.4 to 0.8. A faint sound doesn't overwrite a louder one heard a moment
  before, nor an older sound a newer notice.
- **It turns toward a sound.** Walking with no enemy in sight, it looks
  where it last heard someone, as it looks where it last saw someone.
- **It goes to see.** When it heard an opponent in the last second, within
  1500 units, and wants to chase (`BotWantsToChase`: aggressive enough, not
  carrying a flag), it chases toward the sound (Battle Chase), and follows
  newer sounds from it, until it spots it, reaches the spot or forgets it,
  and for 15 seconds at most. The goal is the area a player would stand in
  under the heard point, or the first area on the way back to the bot,
  that has reachabilities and a route from the bot; with none, it doesn't
  go. It looks at each sound once: a chase that ends at once doesn't start
  again for the same sound.

### Results

Linux x86-64, four skill 5 bots (sarge, doom, xaero, hunter) in a free for
all, 10 seeds × 5 game minutes per map, deterministic mode; totals over the
bots.

| Map | Cvar | Reactions | Reaction time | Enemies taken on | Unseen | No line of sight | Turns to an unseen enemy | Without memory of it | Kills | Deaths |
|---|---|---|---|---|---|---|---|---|---|---|
| q3dm6 | 0 | 972 | 0.125 s | 2250 | 880 | 0 | 1006 | 1006 | 681 | 703 |
| q3dm6 | 1 | 1547 | 0.199 s | 1834 | 0 | 0 | 173 | 1 | 688 | 720 |
| q3dm17 | 0 | 710 | 0.083 s | 7495 | 2505 | 0 | 1412 | 1412 | 1219 | 1388 |
| q3dm17 | 1 | 2235 | 0.180 s | 5729 | 0 | 0 | 36 | 0 | 1075 | 1244 |
| q3tourney2 | 0 | 1266 | 0.111 s | 3277 | 1166 | 0 | 1200 | 1200 | 928 | 955 |
| q3tourney2 | 1 | 1929 | 0.195 s | 2518 | 0 | 0 | 182 | 4 | 871 | 891 |
| all | 0 | 2948 | 0.109 s | 13022 | 4551 | 0 | 3618 | 3618 | 2828 | 3046 |
| all | 1 | 5711 | 0.190 s | 10081 | 0 | 0 | 391 | 5 | 2634 | 2855 |

- **No enemy is taken on unseen.** Without the cvar, 35% of the enemies bots
  took on (4551 of 13022) were outside the 120 degree cone where they were
  looking. None was taken on without line of sight, with the cvar or
  without: id's code always needed it, but not in front of the bot.
- **Reactions take longer:** 0.190 seconds on average from an opponent
  coming into view to taking it on, against 0.109. A bot reacts more often
  (5711 against 2948) because it has no enemy more often: it doesn't pick
  fights with someone behind it.
- **Turns to unseen enemies:** without the cvar, a bot turned to an enemy
  that hadn't been in view for 2 seconds 3618 times, every time without
  having seen it. With it, 391 times, all but 5 to where it remembered the
  enemy, last seen or roughly where a hit came from. The 5 are chance: a
  bot that has forgotten its enemy keeps looking where it last aimed, and
  the enemy walked into that line. Turns to any unseen opponent, the view
  passing over someone behind a wall while the bot walks, fall from 17428
  to 13867.
- **Play still works:** 7% fewer kills (2634 against 2828), and 6% fewer
  deaths, in the same time.
- **With the cvar at 0 the game code plays exactly as before:** deterministic
  four-bot matches on q3dm17, q3tourney2 and q3dm6, and CTF on q3ctf1, seeds
  1–5, give the same first 150 kills with this game code and with main's,
  and also with `bot_perceptionstats 60`, which only reads.

#### With hearing

The same runs with `bot_hearing 1` too (the "vision" rows are the ones
above). `bot_perceptionstats` adds:

- **Unseen fire:** an opponent within 1000 units fired while not in view
  (heard or not; often behind a wall); reacted: the bot had the shooter in
  view within 3 seconds. **Behind:** those of them in line of sight but
  outside the view, where the bot only had to turn.
- **Ambushes:** an opponent started hurting the bot (its first hit in 5
  seconds) while not in view; heard first: the bot had heard it in the 3
  seconds before.
- **Sound turns:** turns toward where an opponent was heard; found: the bot
  spotted it within 2 seconds. **Investigations:** chases toward a sound.

| Map | Cvars | Reaction time | Unseen fire reacted | Behind reacted | Behind, time | Ambushes | Heard first | Sound turns | Found | Investigations | Kills | Deaths |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| q3dm6 | off | 0.125 s | 1385 of 2785 | 391 of 522 | 0.431 s | 472 | — | — | — | — | 681 | 703 |
| q3dm6 | vision | 0.199 s | 1263 of 2594 | 373 of 648 | 0.622 s | 587 | 0 | — | — | — | 688 | 720 |
| q3dm6 | hearing | 0.177 s | 1187 of 2439 | 339 of 528 | 0.459 s | 445 | 271 | 956 | 588 | 267 | 684 | 715 |
| q3dm17 | off | 0.083 s | 3327 of 5089 | 1386 of 1980 | 0.606 s | 1109 | — | — | — | — | 1219 | 1388 |
| q3dm17 | vision | 0.180 s | 2818 of 4549 | 1334 of 2101 | 0.714 s | 1176 | 0 | — | — | — | 1075 | 1244 |
| q3dm17 | hearing | 0.170 s | 2925 of 4656 | 1313 of 2061 | 0.610 s | 1187 | 793 | 2077 | 1317 | 181 | 1151 | 1316 |
| q3tourney2 | off | 0.111 s | 1915 of 3718 | 503 of 740 | 0.492 s | 575 | — | — | — | — | 928 | 955 |
| q3tourney2 | vision | 0.195 s | 1602 of 3103 | 455 of 760 | 0.599 s | 649 | 0 | — | — | — | 871 | 891 |
| q3tourney2 | hearing | 0.172 s | 1700 of 3256 | 399 of 677 | 0.559 s | 555 | 383 | 1230 | 814 | 156 | 903 | 929 |
| all | off | 0.109 s | 6627 of 11592 (57.2%) | 2280 of 3242 (70.3%) | 0.551 s | 2156 | — | — | — | — | 2828 | 3046 |
| all | vision | 0.190 s | 5683 of 10246 (55.5%) | 2162 of 3509 (61.6%) | 0.674 s | 2412 | 0 | — | — | — | 2634 | 2855 |
| all | hearing | 0.173 s | 5812 of 10351 (56.1%) | 2051 of 3266 (62.8%) | 0.575 s | 2187 | 1447 (66.2%) | 4263 | 2719 | 604 | 2738 | 2960 |

- **Ambushes are heard first:** two in three of the fights an opponent
  started out of the bot's view (1447 of 2187), the bot had heard the
  opponent in the 3 seconds before; with vision alone, none. There are
  fewer such ambushes (2187 against 2412): a bot that hears someone coming
  turns, and sees them first.
- **Shots from behind:** the bot turned to see the shooter within 3
  seconds of 62.8% of them, against 61.6% with vision alone, and sooner:
  0.58 against 0.67 seconds. Without perception it was 70.3% in 0.55
  seconds, by knowing where everyone was. Of all unseen fire nearby, mostly
  behind walls, the share that gets a reaction hardly changes (56.1%
  against 55.5%; 57.2% off): a shot behind a wall has to be walked to.
- **Turns toward sounds:** 4263, and 64% of them (2719) found the
  opponent within 2 seconds. 604 chases toward a sound.
- **Reaction time** to someone coming into view is shorter than with vision
  alone (0.173 against 0.190 seconds): bots that hear someone coming look
  that way. It is still longer than without perception (0.109 s).
- **No enemy is taken on unseen**, as with vision alone; a bot that goes
  after a sound counts it as an investigation, not as an enemy taken on.
  Turns to an unseen enemy without any memory of it: 5, as with vision
  alone, against 3618 off.
- **Play:** kills and deaths come back up to within 3% of off (2738
  against 2828, 2960 against 3046), from 7% below with vision alone.
- **No AI node loops** in any configuration (the script counts a bot
  switching nodes more than 50 times in a think, and fails on more with
  hearing than without).
- **With `bot_hearing` at 0 the game code plays exactly as before:** the
  same first 150 kills as main's game code on q3dm17, q3tourney2, q3dm6 and
  CTF on q3ctf1, seeds 1–5, with `bot_perception` 0 and with 1 (and both
  with `bot_perceptionstats 60`). `bot_hearing 1` without `bot_perception`
  does nothing. With both on, a seed plays the same match every time. In
  CTF on q3ctf1 with both on, bots capture and fight as usual.

## Facing the way of travel (#381)

`bot_faceMove 1` (default 0, experimental) turns a bot's view towards the
way it travels while its game AI isn't fighting, so it doesn't backpedal or
strafe along its route. It is engine code (`code/botlib/be_ea.c`), so it
works under any game code that uses id's bot AI: baseq3, CPMA at skill 1 to
5, or the melee game.

```
make release BUILD_CLIENT=0
tests/bots/run_bot_facemove.py                                   # baseq3, q3dm6 + q3dm17 x 10 seeds: about 15 s
tests/bots/run_bot_facemove.py --skill 3 --challenge 1 --seeds 20
tests/bots/run_bot_facemove.py --mod cpma --bots arQon,rat       # CPMA at skill 5: id's AI
```

### What it does

- **Where.** Every bot's view and movement go through the botlib's
  elementary actions: the game asks for a view with `EA_View` and a
  world-space move direction with `EA_Move`, then reads both back with
  `EA_GetInput` and turns the direction into forward and side input relative
  to the view (`BotInputToUserCommand` in id's game code). So the view handed
  back can change without changing the route. Only the copy the game reads
  changes; the game's own request is kept.
- **Not fighting** is judged from what the game does, as the botlib can't
  see the game's state. The game is fighting when
  - it attacked (`EA_Attack`) in the last 1.5 s, or
  - in the last second its view aimed within 30° of a player in sight
    (head, chest or feet, within 3000 units), or turned towards one faster
    than 90° a second.

  While the game fights, its view goes out unchanged: the moment it aims or
  fires it has the view back, so its aim and reactions are its own.
  Teammates count as players: the teams are the game's, which the botlib
  can't see, so in team games a bot looking at a teammate in sight keeps the
  game's view. The eye height (26), the player entity type (1) and the dead
  flag (1) are baseq3's, which CPMA shares; the melee game has to keep them.
  The tracking, and its traces, run only for bots it is on for, or while
  `bot_speedstats` reports it; with both off the botlib does no more work
  than before. Within 0.5 s of an attack the traces are skipped, as the
  attack alone keeps the bot fighting longer than an aim would.
- **The game also keeps the view** when movement depends on it: when
  `BotMoveToGoal` says the movement uses the view (ladders, water jumps, the
  grapple, rocket and BFG jumps), when the game presses forward, back or a
  strafe key itself, for a second after either, when the move has a vertical
  part (swimming, where the pitch steers), and the frame a bot spawns or
  teleports.
- **Otherwise** the view turns towards the travel direction: the direction
  along the route from `BotMoveToGoal` (not the air-strafe direction while
  strafe-jumping), else the move direction, its angle smoothed over 0.15 s
  (a reversal turns as fast as a small change). When the
  game's own view is already within 45° of it (id's bots look ahead along
  their route), or the bot stands still, the view eases back to the game's.
  The pitch levels out. It turns by 8 times the remaining angle a second, at
  most 360° a second: a fast but human turn, never a snap, except back to
  the game's view when it fights.
- **A slot starts afresh** when its bot leaves (`BotFreeMoveState`), when a
  bot first plays in it, after a pause of over half a second, and on a spawn
  or teleport.
- **`bot_faceMoveClients`** (default 0, every bot) is a bit mask of the
  client slots 0–23 it applies to, for comparing bots with it on and off in
  one match. (The botlib keeps it as a float, exact to 24 bits.)
- **`bot_speedstats`** prints a second line, whatever `bot_faceMove` is: of
  the time bots travel (above 100 ups), the share they aren't fighting, and
  of that the share their view is within 45° of their velocity.

### How it measures

- Deterministic matches as above (`com_deterministic 1`, never
  `timescale`), `sv_fps 40`, `bot_thinktime 25`, 5 × 60 game seconds.
- "All": every bot off, then every bot on, from the same seed: the facing
  share and the speed.
- "Half": half the bots on (`bot_faceMoveClients`) against half off, twice
  with the halves swapped: kills and deaths. With every bot on or every bot
  off, kills can't show bots fighting worse.
- A map passes when the facing share rises to at least 70%, the bots aren't
  significantly more than 5% slower (a loss over 5% with a paired t below
  −2: free-for-all speed also depends on how others fight a bot, below), and
  in "half" matches the bots with it on don't kill significantly less or die
  more (t above −2). Over 30 map and setting combinations one "half" result
  lands past −2 now and then (q3dm17, skill 3, challenge 1: kills t −2.7,
  while pooled over every setting the difference is under 1%): chance at
  that many tests.

### Results

Linux x86-64, 20 seeds per map. Facing: the share of the travel time not
fighting with the view within 45° of the direction of travel, off → on.

| Bots | Skill | `bot_challenge` | q3dm6 facing | q3dm17 facing | Speed q3dm6 / q3dm17 |
|---|---|---|---|---|---|
| baseq3: sarge, doom, xaero, hunter | 1 | 0 | 69% → 84% | 62% → 78% | +0.3% / −0.4% |
| | 1 | 1 | 72% → 84% | 64% → 80% | −2.1% / −0.8% |
| | 2 | 0 | 67% → 83% | 61% → 74% | −1.4% / −1.2% |
| | 2 | 1 | 69% → 83% | 62% → 78% | +1.1% / −0.4% |
| | 3 | 0 | 69% → 84% | 59% → 79% | +1.4% / 0.0% |
| | 3 | 1 | 71% → 83% | 61% → 79% | −0.1% / −0.4% |
| | 4 | 0 | 70% → 84% | 62% → 78% | +0.8% / +1.0% |
| | 4 | 1 | 72% → 83% | 63% → 80% | +0.7% / −0.6% |
| | 5 | 0 | 72% → 83% | 72% → 83% | −3.0% / −0.6% |
| | 5 | 1 | 75% → 83% | 72% → 85% | +2.2% / −1.1% |
| baseq3, `bot_strafejump 1` | 5 | 0 | 67% → 80% | 68% → 80% | −0.8% / +0.5% |
| CPMA: arQon, rat | 5 | 0 | 33% → 83% | 27% → 80% | +1.4% / +0.2% |
| | 5 | 1 | 34% → 83% | 26% → 80% | +0.8% / −0.7% |
| CPMA: sarge, hunter | 5 | 0 | 31% → 82% | 27% → 78% | +3.7% / +0.3% |
| | 5 | 1 | 31% → 82% | 26% → 78% | +1.5% / −0.5% |

- **Skill and `bot_challenge` barely matter.** With it off, baseq3's bots
  face their way 59–75% of the time at every skill; CPMA's, running the id
  AI in CPMA's game code, 26–34%. baseq3's id AI looks ahead along its
  route when roaming (`code/game/ai_dmnet.c`); CPMA's copy mostly doesn't.
  (CPMA's own bots don't load at skill 1 or 3.)
- **On:** about 80% for every setting. The rest is the turn after a bend,
  knockback, and easing back to the game's view.
- **Speed:** unchanged overall: over baseq3's skills 1–5 and both maps,
  266.6 ups off and 266.0 on. Single maps move by up to 3% either way.
  Strafe-jumping isn't slowed: the view follows the route, not the
  air-strafe direction, and in the air it only matters on frames with jump
  held.
- **Fighting:** in "half" matches over every baseq3 setting the bots with it
  on made 22,202 kills and died 26,180 times; those with it off, 22,402 and
  25,969 (q3dm17's deaths include falls). CPMA at skill 5: 2,043 kills and
  2,533 deaths on, 2,035 and 2,546 off.
- **Off is unchanged:** deterministic four-bot matches on q3dm6 and q3dm17,
  seeds 1–3, and a CPMA duel give the same first 150 kills with this build
  and with main's.
- **Cost:** with it off and `bot_speedstats` 0 the botlib does what main
  does (16 bots on q3dm13, deterministic, 400 kills: 2.50 and 2.51 s of
  CPU against main's 2.50 and 2.51). Tracking for `bot_speedstats` adds
  about 10% and `bot_faceMove 1` about 20% there, an open map where many
  players are in sight; the second figure includes the different play.

### Found along the way

- **Fight starts the signal misses.** About 10% of baseq3's fights, and
  about half of the CPMA id AI's, start with a shot the frame an enemy comes
  into sight, or at one behind cover, with no aim seen before it. The view
  goes back to the game's on that frame, a jump of about 50° on average, and
  the shot is the game's own. Tracing to the chest alone missed more:
  partly hidden targets are common, so the check traces to the head, chest
  and feet.
- **Movement that uses the view.** Without the checks above, facing the
  route would turn a rocket-jumping bot's aim away from the floor and a
  climbing bot off its ladder.
- **Others see where a bot looks.** id's AI reads other players' view angles
  (is that enemy facing me?), so a bot facing its route changes how others
  fight it. In free for alls on q3dm6 at skill 5 the bots are 1–3% slower
  with it on and stand still more (8.8% → 10.7% below 50 ups in one 30-seed
  run), while in a team game on the same map, travelling only, they were 5%
  faster. Keeping the game's view when it already looks within 45° of the
  way of travel halved the loss in one 30-seed run (to 1.4%); the 20-seed
  run above shows 3.0% (t −2.7).
