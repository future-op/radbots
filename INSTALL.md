# Installing RadBots

RadBots is server-side. Install it on the machine running the SiN dedicated
server. Clients do not need the DLL.

This package contains the v22 DLL, MD5 `2b7371b5a6c3b354ba4c5e919930bed9`.

## 1. Create a new mod folder

Put the DLL in a new `radbots` folder next to `base`. Do not put it in
`redemption`, and do not overwrite `redemption` or `base`.

Windows, from the SiN game directory (the folder that contains `base`):

```bat
mkdir radbots
copy gamex86.dll radbots\gamex86.dll
```

Linux:

```bash
mkdir -p /path/to/sin/game/radbots
cp gamex86.dll /path/to/sin/game/radbots/gamex86.dll
```

The file must be named `gamex86.dll` inside `radbots`.

## 2. Optional server config

Create `radbots/server.cfg`. This example sets no passwords:

```cfg
set hostname "SiN deathmatch - RadBots"
set timelimit 20
set fraglimit 30
set b_skill 2
set b_number 5
set b_chatter 1
set b_chatter_chance 35
```

`b_skill` already defaults to 2, so setting it is optional.

## 3. Start the dedicated server

```text
sin.exe +set dedicated 1 +set game radbots +set deathmatch 1 +set maxclients 8 +exec server.cfg +map sindm6
```

`+set game radbots` loads `radbots/gamex86.dll`. To go back to another mod,
start the server with that mod's name instead, for example `+set game redemption`.

## 4. Cvars

| Cvar | Default | Meaning |
|---|---|---|
| `b_number` | `0` | How many bots to keep in the game. The server adds or removes bots to match this number, but never more bots than `maxclients` minus the number of humans. |
| `b_skill` | `2` | Bot skill, 0 (very easy) to 10 (brutal). |
| `b_chatter` | `1` | `1` lets bots trash talk in public chat. `0` silences them. |
| `b_chatter_chance` | `35` | Percent chance, 0 to 100, that a kill triggers a line. Deaths use 80% of this, idle moments 50%. |
| `b_debug` | `0` | `1` logs waypoint and navigation messages to the server console. |

## 5. Bot commands

On a dedicated server console, prefix commands with `sv`. From a local game
console, use the command without `sv`.

| Dedicated server | Local console | Action |
|---|---|---|
| `sv bot` | `bot` | Add one bot. |
| `sv bot <name>` | `bot <name>` | Add one bot with that name. |
| `sv bot <name> <skill>` | `bot <name> <skill>` | Add one bot with its own skill, 0 to 10. |
| `sv botkill` | `botkill` | Remove one bot. |
| `sv botkill <name>` | `botkill <name>` | Remove the bot with that name. |
| `sv botkill all` | `botkill all` | Remove all bots and set `b_number 0`. |
| `sv botlist` | `botlist` | List bots with slot, name, skill, personality, score, health, and weapon. |
| `sv b_number <n>` | `set b_number <n>` | Set how many bots to keep. |
| `sv b_skill <0-10>` | `set b_skill <0-10>` | Set bot skill. |
| `sv b_chatter <0 or 1>` | `b_chatter <0 or 1>` | Turn trash talk off or on. |
| `sv b_chatter_chance <0-100>` | `b_chatter_chance <0-100>` | Set how often bots talk. |

With no argument, the `b_chatter` and `b_chatter_chance` commands print the
current value.
