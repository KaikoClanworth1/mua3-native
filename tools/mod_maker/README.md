# MUA3 Mod Maker

A desktop tool for making Marvel Ultimate Alliance 3 mods for the native PC port (game version 4.0.1). Plan and
roadmap: [docs/mod_maker_plan.md](../../docs/mod_maker_plan.md).

What it does today (milestones M1 and M2):

- **Icons**: every UI texture of the game (8161 in 3672 `.kslt` files), grouped by category:
  - categories: hero icons, ability icons, dialogue portraits, hero art, gallery, other icons, menus and HUD;
  - drop a picture on a texture (or use Replace): it is fitted, filled or stretched to the texture's size and
    encoded to the texture's own format (BC3 or RGBA8);
  - a texture that has a copy per language can be changed in every language at once;
  - "Save the game's picture as PNG" gives a template at the exact size.
- **Text**: every string of the game in all 9 languages, grouped by text file. You can search one group or all
  of them. Changed strings are shown in yellow. You can also add new strings, which get a new hash that abilities
  and heroes can refer to.
- **Mods**: Save as mod (`.mua3mod`), Install into game (writes `mods\<Mod name>` and turns it on in
  `mods\order.txt`), Test in game (installs, then starts `mua3.exe`). The Installed mods page turns mods on and
  off and installs `.mua3mod` files.
- **Mod doctor**: checks names, game version (the base files the edits were made on), changed or missing codes
  (`%s`, `^00~A_BTN~`, `#arg1#`, ...) and empty strings. Red problems block building; yellow ones are confirmed
  once.

## Running it

```
cd tools
python -m pip install -r mod_maker/requirements.txt
python -m mod_maker [project.mua3proj]
```

It finds the game folder on its own when it runs from the install, or from this repo (`GameFiles`). Otherwise it
asks for the folder that holds `mua3.exe`. The game's files are only read.

## Files

- **`.mua3proj`**: the project (JSON). It holds your changes, never copies of game files. Keep it to edit the
  mod later.
- **`mods\<Mod name>\`**: the built mod. `romfs\...` holds the changed game files and `modmaker.txt` is the
  manifest (id, name, version, author, made_with, base, target). It is an ordinary mod folder (see
  [docs/mods.md](../../docs/mods.md)), so a text mod also works on a Switch or an emulator.
- **`.mua3mod`**: a zip of that folder, for sharing. Unzipped into `mods\` by hand it works too.

## Code

- **`core/`** (no Qt): `game` (install, romfs), `textdb` (text by group), `icons` (UI textures by category),
  `texcodec` (BC3/RGBA8 to and from pictures), `project` (edits, `.mua3proj`; replaced pictures are stored in
  it as PNG), `build` (base + edits → files, mod doctor), `install` (mods folder, `order.txt`, `.mua3mod`).
- **`ui/`**: the PySide6 window (`app.py`) and its pages.
- **File formats**: shared with the Blender add-on in [`tools/mua3_formats`](../mua3_formats).
  Round-trip check of the text and UI formats (mes, hash_table, kslt) against a local dump:
  `cd tools && python -m mua3_formats.selftest_text <romfs>`.
