# Achievements (Recomp Achievements, RecompLauncher)

MUA3 Native reports achievement events to [RecompLauncher](https://recomplauncher.com) through its
[Recomp Achievements](https://github.com/elripalda/RecompAchievements) library. The game has no achievements of
its own on Switch, so these are events the port fires. The list that turns events into achievements (names,
points, pictures) is not in this repository: it is made with RecompLauncher's List Builder and checked by their
team.

Started without RecompLauncher, none of this runs.

## Events

All of them are read from `save\account\save00` after the game writes it (at checkpoints and autosaves), so an
event fires a moment after the save, not at the exact frame.

| Event | Fired when |
| --- | --- |
| `reach_chapter_2` ... `reach_chapter_11` | The save's story chapter goes up to that chapter (chapter N is reached by finishing chapter N-1). Chapter 1 is the opening on the Kree ship, 2 the Raft, 3 Shadowland, and so on. |
| `checkpoint_<chapter>_<section>_<point>` | The save reaches that story checkpoint: a S.H.I.E.L.D. save point or an autosave point, numbered as in the game's `DATA/DataSavePoint.bin` (159 in the story). `checkpoint_2_1_5`, for example, is the autosave before the fight with Venom. |
| `hero_<name>` | That hero joins the team. Names: `captain_america`, `iron_man`, `hawkeye`, `wasp`, `vision`, `black_widow`, `falcon`, `black_panther`, `storm`, `deadpool`, `hulk`, `thor`, `loki`, `valkyrie`, `captain_marvel`, `star_lord`, `gamora`, `drax`, `rocket_and_groot`, `spider_man`, `spider_gwen`, `miles_morales`, `venom`, `daredevil`, `luke_cage`, `iron_fist`, `elektra`, `wolverine`, `psylocke`, `nightcrawler`, `magneto`, `black_bolt`, `medusa`, `crystal`, `ms_marvel`, `doctor_strange`, `scarlet_witch`, `elsa_bloodstone`, `ghost_rider`, `thanos`. |

**Boss fights** have no events of their own: the save does not record them. A boss achievement is the
checkpoint that follows the fight, so the list maps, say, "Beat Venom" to the first checkpoint after
`checkpoint_2_1_5`. Which checkpoint follows which boss still has to be written down by someone who plays through.

Heroes added by updates and the Expansion Pass (Cyclops, Colossus, Punisher and the others) have no events
yet: their records sit among those of enemies and other characters, and which is which is not known.

**How a hero counts as joined:** the save has no roster flag the port knows. A hero's record gets a level above 1
when they join, or its use counter goes up. That matched the roster in saves at three points of the story. The
four Guardians start at level 1, so their events fire with their first level-up or use. Deadpool's record is at
level 21 from the start, so only the use counter counts for him.

What a save already has when the game starts (or after NEW GAME replaces it) is reported as earned earlier, which
RecompLauncher keeps but does not count as ranked.

Not known yet: what the chapter field holds after the ending, so there is no "finished the story" event so far.
The port accepts chapters up to 20.

The "now playing" line is `Chapter <N>`.

## Sessions that count as casual

- **Mods on**: at least one mod in `mods\` is enabled (`casual: mods`).
- **Debug and test starts**: `--chapter`, `--stage`, `--diagnostics`, an input script, or `MUA3_DEBUG_STAGE`
  (`casual: debug`).

## Building

`scripts/fetch-deps.sh` clones the library to `external/RecompAchievements` (v1.2.0). When that folder is there,
its sources are compiled into `nxcore`; without it the game builds the same, without achievements
(`MUA3_WITH_ACHIEVEMENTS`).

## Testing without RecompLauncher

The library has a test mode: set `RL_ACH_TEST=<list.json>` (and `RL_ACH_TEST_LOG=<file>`) before starting the
game. The game then logs `[Achievements]` lines, and the library writes what it would have sent to the log file.
