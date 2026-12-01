# MUA3 Tools for Blender

A Blender add-on for **Marvel Ultimate Alliance 3** modding. It reads the game's own files (Switch RomFS,
Koei Tecmo G1 formats) directly:

- **Characters**: import any model with its rig (skeleton), skin weights, materials and textures.
- **Animation**: play the game's motions (idle, attacks, any of a character's ~80 motions) on an imported rig.
- **Maps**: import a stage's models with collision, textures and object-group toggles (see *Maps* below).
- **Export**: write an edited character back as game files (`.ZL_`-compressed) into a mod folder the game loads.
- Everything is listed with **readable names** (character names from the game's own text, map names), not file
  names or hashes.

No game files are included. You need your own dump of the game's RomFS.

## Install

Blender 4.2 or newer (tested on 5.2).

1. Zip the `blender_mua3` folder, or use it as it is.
2. Blender > Edit > Preferences > Add-ons > the drop-down arrow > **Install from Disk...** and pick the zip.
   (Or copy the folder into your Blender `scripts/addons` folder.)
3. Turn on **MUA3 Tools**. In its preferences set **Game RomFS folder**: the folder that holds `ACTION`, `DATA`,
   `STAGE`, `UI`. You can also set the language the names are shown in and where decoded textures are cached.

## Use

Open the 3D view's sidebar (**N**) and the **MUA3** tab. It has four tabs:

| Tab | What it does |
| --- | --- |
| **Characters** | Pick a group (Heroes, Bosses, Enemies, DLC, Costumes, Other), search by name, **Import**. Options: textures, extra parts (alternate hands, faces, eyes), level of detail. |
| **Animation** | With an imported character selected: **Idle** and **Attack 1** buttons, or **List all motions** and play any of them. The rest-pose button stops playback. |
| **Maps** | Pick a map, choose what to load (geometry, collision, breakables, gadgets, other objects, textures), **Import**. Buttons below show or hide each group afterwards. |
| **Export** | With an imported (and edited) character selected: pick the game's `mods` folder and a mod name, **Export mod**. |

### What an import gives you

- One armature per character, bones named `bone_NNN` by the game's global bone id (the same ids the game's
  animations use). Meshes are one object per game sub-mesh, skinned to the armature, with the game's materials:
  the diffuse texture is wired to Base Color and the normal map to Normal; every other map the material uses
  (specular/mask, toon ramp, detail maps) is in the node tree as an image node labelled with its kind.
- Alternate parts (e.g. Iron Man's open/closed faceplate, fists) come in sub-collections you can hide.
- Units: 1 game unit = 1 cm (Blender metres, Z up).

### Maps

A map (stage) is split into areas `STnnn_00` ... `STnnn_20`. Each area has a library of named models
(`.pg1m`), a texture bank (`.g1t`) and a placement file (`.pld`) that places the library's models, often many times
(lamps, crates, pillars). The importer builds each model once and places linked copies, sorted into groups:

| Group | What goes in it |
| --- | --- |
| Terrain | the ground: the stage's KTFK terrain mesh (finest level of detail), with its first ground layer and the path layer where the stage's surface map marks paths (an approximation of the game's 8-layer blend) |
| Geometry | rooms, floors, walls, props |
| Breakables | objects with destruction data or `BRK` in their name |
| Gadgets | interactive objects (`GADGET` in the name: doors, switches, containers, bridges) |
| Other objects | invisible helpers: camera boxes, invisible walls, dummies, `pln-` planes |
| Collision | the areas' collision (`*-HIT`), as green wireframe boxes and meshes |

Placement: each `.pld` record starts with the offset (from the record) to its model's name, the name the area's
library knows the model by; the importer places that model with the record's position, rotation and scale.
Library models that an area never places (spawned by events and gadgets) are skipped.
Zones: the game shows and hides parts of a map depending on where the player is. Each placement carries its
zone (room) number, so the importer files objects as **Map > Area NN > Zone K (room)**: hide a zone collection to
see the map the way the game streams it. Zone 0 holds pieces shared by several zones. The Geometry / Gadgets /
Breakables / Other objects buttons hide by object, so they work together with the zone collections.
Lights: each zone has its own light set in the stage's `.scene` (a key sun, a fill light, and two rim lights the
game uses on characters). The importer makes one rig per zone in the map's *Lighting* collection with the rim
lights switched off, and turns on one zone's rig at a time: pick it with **Lighting zone** in the Maps tab. The
world colour is a dim version of the fill light (an approximation: the game lights the rest with baked lightmaps
and environment maps).
Use **Areas** (e.g. `3,5-7`) to load part of a map; empty loads all of it.

### Exporting a mod

The exporter rebuilds the character's model file (`ACTION\MODEL\NNNN_NAME_mdl.bin.ZL_`) from the meshes under the
rig and writes it to `mods\<Mod name>\romfs\ACTION\MODEL\`. Edited textures go to
`mods\<Mod name>\romfs\ACTION\TEXTURE\NNNN_NAME_000.g1t.ZL_`. See the game's `docs/mods.md` for how mods load
(restart the game after adding one).

Rules that keep a model loadable:

- Keep the armature as imported (don't rename or delete bones). Add or edit meshes freely; weight them to the
  existing bones (at most 4 weights per vertex are kept).
- Each mesh needs one material that came from the import (the material decides the game shader and textures).
  A new mesh can use any imported material.
- To replace a different character than the one you imported, type its model id in **Replace**
  (e.g. `0001_IRON_MAN`): its skeleton must match (same character family).

## Formats

| File | Format |
| --- | --- |
| `*.ZL_` | u32 size, then zlib chunks of 0x8000 bytes, each with a u32 length; u32 0 at the end |
| `ACTION\MODEL\*_mdl.bin` | package: u32 count + offsets; MDLPKG header, RIGB, joint list, base skeleton G1M, then one G1M per part |
| G1M (0037) | Koei Tecmo model: G1MS skeleton, G1MM inverse binds (relative to the root joint), G1MG geometry. Vertices are stored relative to the root joint; joint indices are palette index x 3; palette joints are local indices into the base skeleton |
| `ACTION\TEXTURE\*.g1t` | G1T 0060, linear (not swizzled) BC1/BC3/BC4/BC6H/BC7/RGBA8 |
| `ACTION\MOTION\*_mot.bin` | package of G2A 0050 animations, one per motion slot (same slot = same move for every character) |
| G2A | per-bone cubic spline keys, quantised (20-bit, shared exponent); rotations are exponential maps |
| `STAGE\STnnn\*.pg1m` / `.pg1co` | `MDLRESPK` / `COLRESPK` resource packs of named G1M / G1CO objects |
| `STAGE\STnnn\*.pld` | `STPL` placement data; section 0 = the area's instances (96 bytes: offset to the model name, position, quaternion xyzw, scale, type, gadget code, instance number) |
| `STAGE\STnnn\STnnn.scene` | `SCEN` pack: after its textures and models, one group of 6 entries per zone: settings (3460 B), 4 light sets (704 B; set 0 in use: 4 x (colour, quaternion: light travels along rotated +Z, flags 2 = rim), ambient at byte 224), empty |
| `STAGE\STnnn\STnnn.pktf` | `TRRRESPK` pack; entry 0 = KTFK terrain: quadtree nodes, patches of 16-byte vertices (u16 grid x, int16 height, u16 grid z) and u16 triangle strips; y = quadrant node centre + height x node half-height / 32767 |
| G1CO | collision: boxes (stored Z up) and BVH triangle meshes (Y up); `*-HIT` area collision is in world space |

The format layouts were worked out from the game's files, with public notes on the KT G1 family (Joschuka's
Project-G1M and forks, GPL) as a reference for G2A spline decoding. All code here is original.

## Developer notes

- `formats/`: pure-Python readers/writers (numpy only), usable outside Blender.
- `catalog.py`: names. `import_character.py`, `import_anim.py`, `import_map.py`, `export_character.py`: Blender side.
- Bone axes: a Blender bone's Y axis is the game joint's X axis; mirrored joints (negative scale) get the mirror
  folded out of the bone, so the deformation matches the game exactly.
