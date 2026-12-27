# RadBots for SiN

RadBots is a deathmatch bot mod for SiN 1.10. It is a replacement `gamex86.dll`
(`GAME_API_VERSION` 13). It runs on the server only. Players joining the game
do not need to install anything.

This is the v22 build, the current best RadBots build.

## What's in this package

| File | What it is |
|---|---|
| `gamex86.dll` | The built RadBots v22 game DLL. MD5 `2b7371b5a6c3b354ba4c5e919930bed9`. |
| `radbots.patch` | Patch against Ritual's SiN 1.10 game source that produces this build. |
| `src/bot.cpp`, `src/bot.h` | The new bot files. The patch adds the same two files. |
| `BUILDING.md` | How to apply the patch and build the DLL yourself. |
| `INSTALL.md` | How to install and run the DLL on a dedicated server. |
| `build.sh` | MinGW-w64 build script used by `BUILDING.md`. |

Ritual's SiN source is not included. To build from source you need your own
copy of the SiN 1.10 game source.

## Features in this build

- **Varied skins.** Bots pick from 20 looks across the Blade, Elexis, and JC
  player models, and try not to reuse a look another bot is already wearing.
- **Skill 2 by default.** `b_skill` goes from 0 (very easy) to 10 (brutal).
  The default is 2.
- **Personalities.** Each bot is a rusher, camper, cautious, or balanced bot.
  The roster cycles through rusher, camper, cautious, balanced, rusher, camper.
  - Rushers close in, keep pressing, react faster, and hunt a lost enemy longer.
  - Campers pick a spot, hold it, and fight from there with small sidesteps
    instead of chasing. They move to a new spot if the area goes quiet, if they
    hold it too long, if they get pushed off it, or if they are low on health.
  - Cautious bots keep their distance, react slower, and break off for health sooner.
  - Balanced bots sit in between.
  - `botlist` shows each bot's personality.
- **Trash talk.** Bots sometimes talk in public chat after a kill, after dying,
  and when idle. The lines mix early-internet and 90s gamer talk with short
  catchphrases from 1996-2004 movies, games, TV, music, and the web. Examples
  include "all your base are belong to us", "pwned like it's 1999",
  "lag! that was totally lag", "A/S/L? just kidding, just frag",
  "you shall not pass!", and "good news everyone, you're dead".
  There are 44 kill lines, 30 death lines, and 28 idle lines. A line is not
  reused while it is among the last 36 lines spoken, and bots wait at least
  5 seconds between lines from the group.
  Turn trash talk off with `b_chatter 0`, or change how often they talk with
  `b_chatter_chance`.
- **Navigation without route files.** Bots use the map's own path nodes when a
  map has them. Otherwise they build a waypoint graph when the map starts:
  they seed it from deathmatch spawns, items, and teleporters, then flood-fill
  outward in player-sized steps, including up stairs and off ledges, so
  corridors and rooms get waypoints too. Ladders, lifts, teleporters, and
  upward jump pads are linked as vertical routes, and bots can swim toward
  ladders, lifts, jump pads, and dry banks to get out of water. They path
  through that graph with A*. They still get stuck sometimes.
- **Leaving a room they have been circling.** If a bot keeps moving around
  inside one room, wing, or floor for about 12 seconds without seeing an enemy
  (about 24 seconds for a camper that is holding its spot and has seen someone
  recently), it picks a waypoint somewhere else and heads there. If that move
  stalls, it tries a different direction.
- **Roaming when fighting is quiet.** A healthy bot that has not seen an enemy
  for a while stops chasing minor pickups in an empty area and roams, sometimes
  toward recent combat if that area is not already crowded.
- **Map-specific fixes.** On railroad, bots avoid the outer edges of the train
  and make committed jumps across the gaps between cars. On gluttony, bots use
  the pool lifts to get out and avoid lingering on the pool edge.
- **Combat.** Skill-scaled aim, leading shots for projectile weapons, strafing,
  weapon choice by range, dodging when shot, occasional retreats, and hops.
  Bots avoid firing splash weapons at close range, and they avoid walking or
  jumping into lava, hurt triggers, and pits.

Bots are for standard deathmatch. There is no CTF flag AI.

## License note

The SiN 1.10 game source headers say:

> This source may not be distributed and/or modified without expressly written
> permission by Ritual Entertainment, Inc.

`gamex86.dll` is compiled from that game code plus the RadBots changes.
`radbots.patch` does not contain the full source, but its hunks include short
pieces of the original source: changed lines and a few lines of context, plus
the `CreatePath` template that the GCC port moves between two headers.
The counts are in `BUILDING.md`.
