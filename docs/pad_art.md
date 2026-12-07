# Pad art: PlayStation and Xbox prompts and controller screens

Based on CREDIT_NAME's hand-made controller icon set for the game (PlayStation and Xbox One versions of the button
icons and of the screens that picture a controller), used with permission. The controller drawings are our own.

## What the player sees

With a PlayStation or an Xbox pad in use (`hle::prompts`' device, see `docs/game_menus.md`):

| Where | Layout file | What changes |
| --- | --- | --- |
| every button prompt | `80_button_icon.ext.kslt` | face buttons, shoulders and triggers, SELECT / START or View / Menu, d-pad, the four-button diamond; swapped live when the pad or the BUTTONS layout changes |
| title screen | `10_title_menu_01_<lang>.kslt`, `10_title_menu_01.kslt` | the "PRESS (button)" line in all 9 languages, the player icon |
| OPTIONS > CONTROLS > BUTTON SETTINGS | `09_option_btn_config.kslt` | the diagram: our drawing of the pad, the set's lines and button icons |
| ADD CONTROLLERS / co-op join | `99_controller_join.ext.kslt` | the controller icons |
| hero select | `05_chara_select_A_list_parts_B.kslt` | the player's controller icon |
| the L + R prompt | `20_AX.kslt` | L1 + R1 (PlayStation only: the set has no Xbox version) |
| team bonus list | `01_team_bonus_list.kslt` | a button highlight (PlayStation only) |

The Switch set and the keyboard are untouched. Outside the button icon pack the change is not live: a layout shows
the pad that was in use when the game read it (`prompts::ConnectedPad()` covers a pad that is connected but has not
been touched yet, e.g. on the title screen).

## How it is stored: deltas only

Neither the set's rebuilt layout files nor whole edited textures are in this repository. `scripts/prompt_art/
pad_delta.py` reads the set and the game's own files (both stay on the developer's PC) and writes
`src/core/hle/pad_art_data.cpp`: for each texture the set changes, the game texture it is closest to (the same one,
or another of the same file: the set's Xbox "A" is the game's "B" icon) and only the 4 x 4 pixel blocks that differ
from it. Textures the set did not change, and copies of button icons in other layouts, produce nothing.

Left out of the set on purpose:

- the controller drawings in the button configuration diagram (third-party drawings in the set): drawn by the
  script instead (`draw_pad`), with the set's own lines, rings and button icons kept around them;
- the controller pictures of the join / player icons: the same drawing, small, in the prompt family's grey;
- the HOME icon (platform logos in the set): the game's own house icon stays.

## At run time (`hle::pad_art`)

- `Icon(pad, game icon name, layout, game_blocks)`: one icon of the pack for `prompts.cpp`'s pad sets, the delta
  applied onto the player's own icon. Layout 0 (by letter) maps the set, which is drawn for Switch positions, the
  other way round for PlayStation (the game's A is cross) and uses the game's own letters for Xbox. A held version
  the set lacks is its plain icon with the symbol turned orange. Where the game's own icon is right for the pad
  (sticks, the Xbox d-pad) that icon is returned, so one pad never mixes styles; the Xbox bumpers (the game's say
  L / R) and the lone + / - fall through to `hle::prompt_art`.
- `PatchRomfsRead(host, off, dst, n)`, called by the RomFS read next to `menu::PatchRomfsRead`: for the other
  layouts. The first read of such a file for a pad type reads the file as served (a mod's included), builds the
  changed textures (BC3 blocks re-encoded only where changed; RGBA8 written B G R A) and from then on copies the
  overlapping bytes into each read. A mod's texture of another size or format is left alone.

## Regenerating

```
python scripts/prompt_art/pad_delta.py --friend <the set's folder> --game <game romfs>\UI\screenlayout --preview out.png
```
