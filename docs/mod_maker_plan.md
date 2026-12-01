# MUA3: Mod Maker — plan

Status (2026-12-01): plan reviewed by the user, decisions in §8. **M0 + M1 done:** `tools/mua3_formats` (shared with the Blender add-on; text formats round-trip on all 1314 + 147 files) and the Mod Maker app with its text editor (`tools/mod_maker`); a text mod built with it showed in game (hero name in the dialogue box). **M2 done:** the icon editor (`tools/mua3_formats/kslt.py`: all 3672 .kslt files / 8161 textures round-trip; BC3 and RGBA8); hero icons and a dialogue portrait replaced with it showed in game. Owner: the Mod Maker chat.

The Mod Maker is a desktop tool that lets players make Marvel Ultimate Alliance 3 mods without hex editors:
new heroes on the roster, new and edited abilities, icons and portraits, and text in every language. It writes
ordinary mod folders that the port already loads from `mods\` (see [mods.md](mods.md)).

This plan has four parts:

1. What to borrow from the SVR11 Mod Maker.
2. What the game's files look like. This comes from a read-only survey of `GameFiles\game\romfs` and the
   decompressed main program.
3. One section per feature: files touched, what is known, what the port must add, UI, output, risks and
   milestones.
4. Tech stack, shared code, how the Mod Maker depends on the Mods chat's loader, the test plan, and one
   milestone order for everything.

---

## 1. What we learned from the SVR11 Mod Maker

"SVR11 Mod Maker" is the Mod Maker built into the native PC port of WWE SmackDown vs. Raw 2011
(github.com/KaikoClanworth1/wwe-svr2011-pc). It is our own sister project, not an old community tool. Web
searches (SmackTalks, Smackdown Hotel, GitHub, blogs) found no older standalone tool by that name. What the
old SvR scene had was a chain of separate tools: PAC Editor, X-Packer, SvR Importer, and UMDGen to rebuild
ISOs. The Mod Maker replaced all of them.

### What it does

- **Mod types.** It makes new superstars in new roster slots (137 free ids, kept beside the game's own 150),
  attires, move packs, entrances, arenas, crowd signs, menu backgrounds, media packs and titles. It also has
  converters for wrestlers from other games in the series.
- **Workflow.** Each mod type is a page in a side rail (MAKE / SAVES / LOOK / HELP).
  - The superstar page is a wizard with Simple and Full modes. A template such as a fighting style fills in
    sensible defaults.
  - Every page ends with **Save as mod / Install into game / Test in game**.
  - Projects (`.svrproj`) stay editable. Mods (`.svrmod`) are what players share.
- **Mod doctor.** It lists problems in plain English with Fix buttons. Red problems block saving and yellow
  ones need one confirmation. It checks known crash causes before export: vertex limits, memory pages, size
  budgets. "Report a problem" packs logs and the project into one zip.
- **Packaging.**
  - A mod is a plain zip with a `manifest.txt` of key=value lines: `type`, `id`, `author`, `version`,
    `needs` (the oldest game version that can play it).
  - Readers reject `..` paths, absolute paths, zip64 and encrypted entries.
  - One-click install into `Mods\<Type>\<id>`. A tick box turns a mod on or off.
- **No game file is ever written.** Mods are laid over the game at start. There is a "Start without mods"
  option. `slots.txt` keeps each superstar's id stable even while its mod is off, so saves don't break.
- **Conflict rules are written down** and predictable instead of silent.

### Its limits, and lessons for us

- Fixed slot counts and per-model budgets (vertices, memory pages).
- Characters with special gear can only be replaced, not extended.
- Arenas must fit the base file's size.
- Converters need Python, numpy, Pillow and ffmpeg installed separately.
- The game must be closed to install.
- On the old consoles, characters added by hand showed up with no model or froze the game because of index
  order. These are the same failure modes we will meet when adding heroes.

### What we borrow

1. One zip per mod plus a key=value manifest (id, version, `needs=` port version, `made_with=`), with safe
   path rules.
2. Never write game files. Everything goes through `mods\` and `order.txt`, and "Start without mods" already
   exists (`MUA3_MODS=0`).
3. **Stable slot assignment** in a `slots.txt`, so a hero mod keeps its slot when it is turned off or
   reinstalled.
4. Wizard pages built from templates. For MUA3 the template is "clone an existing hero": a fighting style
   does not exist here, but a whole hero does.
5. **Save / Install / Test in game** on every page. Test in game launches the port with only this mod on.
6. A mod doctor that knows MUA3's crash causes (§4.6), plus a one-click bug-report zip.
7. A Blender round trip for models and rigs. The Blender add-on chat already owns that.
8. Projects stay editable and separate from baked mods. A project stores *edits*, not copies of game files
   (this matters for §4.7 merging and for not redistributing game data).

---

## 2. Survey: what the game's files look like

Everything here was read from `GameFiles\game\romfs` and `GameFiles\game\exefs_dec\main.bin`. Nothing was
written.

### 2.1 Character ids and slots

- `ACTION\ACTDATA` holds **315 character ids**, each a 4-digit number plus a name (`0000_AMERICA`,
  `0407_DLC_07`, `0300_KREE_00`...). `ACTION\ActionDataParam.bin` has exactly 315 records (160 bytes each),
  one per id.
- **Id ranges:**

  | Ids | What they are |
  | --- | --- |
  | 0000–0039 | base heroes |
  | 0100–0114 | unlockable and support heroes |
  | 0200–0230 | bosses |
  | 0300–0315 | minion families, 5 variants each |
  | 0400–0449 | DLC heroes |
  | 0500–0549 | `LD_OTHER` |
  | 0600–0649 | `ACT_OTHER` |

  There are also two leftover `0106_Blank1` and `0217_Blank2` slots, which have data and models.
- **File names are fixed in the program.** `main.bin` contains every path as a literal string, for example
  `ACTION/ACTDATA/0449_DLC_49_act.bin.ZL_`, `ACTION/MODEL/0449_DLC_49_mdl.bin.ZL_` and
  `AI/0449_DLC_49_SetAct.bin`. No data table holds them. **So the roster cannot grow past these ids with data
  files alone.**
- **But the base game ships empty slots whose paths already exist.** Their `act` table holds 51 stub records
  (a 314-byte compressed file):
  - **20 hero-shaped DLC slots:** 0416–0419, 0424–0429, 0437, 0438, 0441–0445, 0447–0449. Each has 19
    paths: 12 ACTDATA tables including `SkillGrowthParam`, plus model, motion, texture `_000`, `SetAct`,
    `SetPlan`, and `Effect\ACTION\<id>_ae.bin.ZL_`.
  - **37 `LD_OTHER` and 39 `ACT_OTHER` slots:** 17 paths each, with no `SkillGrowthParam` and one effect
    path. They are probably meant for NPCs and objects.
- **Paths that empty slots don't have:**
  - Sound banks. `SOUND\<id>_<Name>.ktsl2asbin` exists for 124 ids, with names like `0407_Gambit`; empty
    slots have none.
  - Voice text: `UI\string\mes_CV_<code>_<lang>.bin`, 114 sets.
  - Per-hero UI files, which are named by the hero's name, not the slot:
    - `80_skill_icon\SKILL_GAMBIT_A_01..04.kslt`
    - `80_chara_msg_icon\0407_GAMBIT[_COS1]_msg.kslt`
    - `81_AX_chara_still\AX_0407_GAMBIT.kslt`
    - `81_chara_still_Cos\still_0407_GAMBIT_A..D.kslt`
    - wide stills, gallery art
  - These are hard-coded strings too. An empty slot has no hero name, so it has no portrait or skill-icon
    file path.

### 2.2 Common table format ("param tables")

Almost every data table checked shares one layout: **u32 record count, 12 zero bytes, then fixed-size
records**. `.ZL_` is the Koei Tecmo zlib wrapper: u32 size, then [u32 length + zlib chunk of 0x8000] until a
u32 0. `tools/blender_mua3/formats/zl.py` already reads and writes it.

| File | Records (Captain America) | Bytes per record | Notes |
| --- | --- | --- | --- |
| `<id>_act.bin.ZL_` | 414 | 560 | actions: moves, abilities, states |
| `<id>_bullet.bin` | 88 | 368 | projectiles and hitboxes |
| `<id>_bullet_control.bin` | 56 | 256 | how projectiles spawn and move |
| `<id>_link.bin` | 157 | 144 | action links: combos, cancels, input → action |
| `<id>_SkillGrowthParam.bin` | 16 | 80 | per-ability growth by rank |
| `<id>_AttachEffect.bin` | 95 | 112 | effects attached to bones per action |
| `<id>_AttachSE.bin` | 381 | 32 | sound effects per action frame (sound hash at +4) |
| `<id>_HitSE.bin` | 414 | 4 | one u32 per act record |
| `<id>_trs.bin` / `_collision.bin` | 32 / 30 | 96 / 32 | transforms and collision |
| `AI\<id>_SetAct.bin` / `_SetPlan.bin` | 29 / 1 | 128 / 96 | AI action choices and plan |
| `ActionSkillParam.bin.ZL_` | 1784 | 672 | all abilities of all heroes |
| `ActionSkillGrowthParam.bin.ZL_` | 932 | 80 | |
| `ActionSkillText.bin.ZL_` | 224 | 16 | string hashes for ability names and descriptions |
| `ActionDataParam.bin.ZL_` | 315 | 160 | one per character id |
| `ModelParam` / `PartsParam` | 765 | 624 / 352 | per model and costume |
| `MotionPackParam` | 1000 | 630 | |
| `ActionVoiceRef` | 128 | 912 | voice lines per hero |
| `ActionDLCParam` | 256 | 16 | which ids belong to which DLC pack |
| `SkillSynergyMatrix` | 32 | 32 | synergy pairs |

- **Records carry no names.** Fields are ints, floats (`0x3f800000` = 1.0 appears everywhere), `0xffff` /
  `0xffffffff` for "none", and 32-bit hashes that point to strings or sounds.
- **A released mod shows that tables can grow.** The test mod *Abilities Reloaded* (studied only, never
  copied) adds abilities by **appending records**:
  - Captain America's `bullet` table goes 88 → 92 records, `link` 157 → 161, `SkillGrowthParam` 16 → 24,
    `bullet_control` 56 → 59.
  - It edits 5 existing `act` records at about 30 field offsets.
  - It also replaces `ActionSkillParam`, `ActionSkillText`, `ActionSkillBonusText`, `DataAdvancement`,
    `EffectTrans`, some `MOTION\*_mot.bin` (new animations), `Effect\*.pefc` (effects), a few `SOUND` banks,
    `mes_Skill_*` in all 9 languages and `hash_table_Skill.bin`.
  - It also replaces some gallery-art `.kslt` files. Those textures become the new ability icons, which
    suggests icons are looked up through a table rather than by file name.
  - It ships an `exefs\*.ips` for build id `E853C44F…` (game 4.0.1). We don't yet know what that patch does.
- **`DATA\*.bin` tables** (`DataCharacter`, `DataPlayer`, `DataCharaSet`, `DataUnlock`, `DataCostumeName`,
  `LoadSetCharacter`, `DataHeroVoice`...) mostly use other layouts: no count header, or several sections.
  **Their record layouts are unknown.** They control the roster, the character select grid, unlocks,
  costumes and what gets loaded per character.

### 2.3 Text

- **Files.** There are 1315 files in `UI\string`: `mes_<group>_<lang>.bin` for 9 languages (`chn eng esp fra
  ger ita jpn kor smp`), plus `hash_table\hash_table_<group>.bin`.
- **`mes` layout.**
  - u32 section count (9), u32 offset (0x30), then the section offsets.
  - At 0x30 is a section: u32 string count (133 in `mes_Advancement_eng`), then u32 offsets relative to the
    section.
  - The strings are UTF-16LE, null-terminated, with printf-style codes (`%s%%`).
  - This is mostly understood. What the other sections hold (probably per-string attributes or colours)
    still has to be worked out.
- **`hash_table` layout.** Records of (u32 index, u32 hash, u32 short hash). Data tables refer to strings by
  hash: `ActionSkillText` holds hashes such as `1faa401e`, which appear in `hash_table_Skill`. **Adding a
  string means adding a hash-table row and a `mes` entry in all 9 languages.** We don't know the hash
  function yet. We can work it out by trying candidates (FNV, CRC32, KT's usual hashes) against known
  label/hash pairs. If that fails, any unused 32-bit value works, as long as no other string has it.
- **Fonts.** The `FONT` folder has glyph atlases. Characters a font lacks will not draw, which matters for
  CJK text and accents.

### 2.4 UI textures (KSLT)

- **KSLT files.** `UI\screenlayout\<layout>\` holds `.kslt` (header `TLSK3100`), `.kscl`, `_anime.bin`,
  `_pane_name.bin` and `_texture_name.bin`. There are 3672 `.kslt` in 252 layouts, many with one copy per
  language (`_eng.kslt`).
- **Texture layout.** `src/core/hle/menu_mods.cpp` already reads the texture list:
  - Texture count at 0x08, parameter size at 0x10.
  - An offset table at `0x40 + params` with 0x14 bytes per texture, then the texture names.
  - Each texture has a 0x48-byte header: width at +4, height at +6, data size at +0x1c. Pixels follow.
  - The port already writes pixels into these (the GRAPHICS / QUIT labels).
- **Icon packs:**
  - `80_chara_icon\80_chara_icon.ext.kslt` is 10 MB and holds 181 textures named by costume, for example
    `0000_AMERICA`, `0000_AMERICA_COS1`, `0447_BEAST_LABCOAT`, `0900_GROOT_ONLY`.
  - `80_abilities_icon.ext.kslt` holds 12 textures (`ABILITIES_icon_01..12`).
  - `80_skill_icon\` holds 209 single-texture files, one per ability icon.
  - `80_chara_msg_icon\` holds 183 dialogue portraits.
  - The `81_*still*` folders hold full-size character art.
- **Pixel formats.** BC1/BC3/BC7/RGBA8 work in the port. ASTC is not decoded yet, so a Mod Maker must
  re-encode new art to the format each texture already uses.

### 2.5 Models, textures, motions, sound

- **Models.** `ACTION\MODEL\<id>_mdl.bin.ZL_` is a package: an MDLPKG header, a RIGB, a joint list, then one
  G1M per part. The Blender add-on chat owns this (`tools/blender_mua3/formats/pkg.py` and `g1m.py`). The
  reader keeps raw chunks, so a writer can rebuild a file changing only what the modder changed.
- **Textures.** `ACTION\TEXTURE\<id>_<costume>.g1t.ZL_` (`GT1G0600`): `_000` is the base costume, and
  `_001` and so on are costumes.
- **Motions.** `ACTION\MOTION\<id>_mot.bin.ZL_` uses the same package format, with one G2A per motion slot;
  offset 0 means an empty slot.
- **Sound.** `SOUND\<id>_<Name>.ktsl2asbin` holds per-hero banks: voice lines and SE. They are referenced
  through `BankDivision`, `ActionVoiceRef`, `AttachSE` and `HitSE` hashes. **The format is unknown to us**;
  KTSL2 has community tools from other KT games.
- **Effects.** `Effect\*.pefc` plus `effect_control_action.bin`. The format is unknown.

---

## 3. Port support we need (summary)

The port runs the game as recompiled native code. Some features need things only the port can do; each
feature section says which. They are collected here so the main chat and the Mods chat can see them in one
place.

| # | Port feature | Needed for | Owner (proposal) |
| --- | --- | --- | --- |
| P1 | **Path aliases.** A mod's `mod.ini` maps a path the game asks for to a file in the mod, for example `SOUND/0416_DLC_16.ktsl2asbin` or `80_skill_icon/SKILL_DLC16_A_01.kslt`. Needed when the game opens a path the base RomFS doesn't have. | voices and icons for empty slots, if the game builds those names | Mods chat (fs layer) |
| P2 | **Data patches.** A mod-supplied list of writes to the program's *data*: string pointers and fixed tables in `.rodata` / `.data`. They are applied at boot to guest memory. They work in the recompiled port because they don't touch code. | pointing an empty slot at a hero name; raising table caps that are plain data | Mods chat (with the IPS work) |
| P3 | **Hooks in recompiled functions.** A native function replaces or wraps one game function by address. This is the only way to change *code* behaviour, such as loop bounds and the 650-id range. | roster past the fixed ids, more abilities per hero (if capped in code) | main chat / recompiler owner |
| P4 | **Mod-only test launch.** Starting with `--mods-only=<name>` (or env `MUA3_MODS_ONLY`) enables just one mod, with a throwaway save folder. | "Test in game" | Mods chat |
| P5 | **Table merge at load.** A mod ships record-level edits (`*.tblpatch`) instead of whole tables, and the loader merges every enabled mod's edits over the base table. | several ability/character mods editing the same shared tables | Mods chat, later phase |
| P6 | **Read tracer (debug only).** Logs which fields of a loaded table the game reads, and from which function. | working out unknown table fields | main chat (debug tooling) |
| P7 | **DLC ownership.** All DLC is reported owned (the HLE aoc service). Check that empty DLC slots are not gated by an entitlement test that fails. | heroes in DLC slots | already the case? verify |

**About IPS.** Switch IPS patches change ARM code, which this port no longer runs. The Mods chat is adding
toggleable ExeFS support. Whatever form it takes (patches applied before recompiling, translated to P2/P3, or
a curated list), the Mod Maker will **only emit patches that the loader marks as supported** and will warn
when a feature needs the port. §5.3 covers this.

**Value of the recompiled code for reverse engineering.** Every table's file name is a string in
`main.bin`. The function that loads it references that string's address, and the recompiler's output for
that function shows field offsets and types directly. That is a big shortcut for working out unknown tables.

---

## 4. Features

### 4.1 Custom text (names, ability descriptions, dialogue — all languages)

**Files**
- `UI\string\mes_<group>_<lang>.bin`: 9 languages. Groups include `Skill`, `Advancement`, `BGM`, `CV_*`
  (voice and dialogue subtitles) and character names. The name group is to be found in the survey.
- `UI\string\hash_table\hash_table_<group>.bin`.
- Tables that hold string hashes: `ActionSkillText`, `ActionSkillBonusText`, `DataCostumeName`, and probably
  `DataCharacter`.

**Known / unknown**
- Known: the string section layout and UTF-16LE.
- Unknown:
  - the other `mes` sections;
  - the hash function;
  - the format-code set (`%s`, colour and button codes);
  - which group holds hero names and roster bios.

**Port support.** None. These are plain RomFS files, so text mods also work on Switch and emulators.

**UI.** A spreadsheet-style editor.
- **Layout.** One row per string: hash, key, then one column per language. A group picker sits on the left,
  with search across all groups and languages.
- **Language fallback.** "Copy English to empty languages" fills any language left blank, so a new string
  never shows up blank in German.
- **Display.** Format codes (`%s`, button icons) appear as chips that can't be broken. A preview draws the
  text with the game's font atlas and shows missing glyphs in red.
- **New strings** get a generated hash, checked against every group, and their own hash-table row.

**Output.** A mod folder holding only the changed `mes_*` and `hash_table_*` files, rebuilt from base plus
edits. The project stores the edits, so the mod can be rebuilt against a newer base or another mod's text.

**Risks**
- Two text mods both replace the whole `mes_Skill_*` and the later one wins. Until P5 exists, the Mod Maker
  offers "Merge text from installed mods" (§4.7).
- Glyphs missing in CJK fonts.
- Hash collisions.
- A mod made for game version ≠ 4.0.1 has different string counts. The `needs=` manifest key and a check of
  base file hashes catch that.

**Milestones**
1. T1: read and write `mes` + `hash_table` with byte-identical round trips on all 1315 files.
2. T2: edit existing strings in all languages and export a mod.
3. T3: add new strings (hash rule found or collision-free generation).
4. T4: font preview and glyph check.
5. T5: merge text edits from several projects.

### 4.2 Icon modding (portraits, ability icons, other UI textures)

**Files**
- Character icons: `80_chara_icon\80_chara_icon.ext.kslt`, a pack of 181 textures named by costume.
- Ability icons: `80_skill_icon\SKILL_<HERO>_A_0n.kslt` (209 files, 4 per hero) and
  `80_abilities_icon.ext.kslt`.
- Dialogue portraits: `80_chara_msg_icon\<id>_<HERO>[_COS1]_msg.kslt`.
- Character art: `81_AX_chara_still`, `81_chara_still_Cos` (A–D per costume), `81_chara_still_wide[_Cos]`,
  `81_Important_msg_still`, `81_gallery_art_fullscreen_img`.
- Character select: `05_chara_select_A_*`.

**Known / unknown**
- Known: KSLT texture list, sizes and pixel offset (from `menu_mods.cpp`).
- Unknown:
  - the full 0x48-byte texture header (format code, mip count, swizzle);
  - whether Switch block-linear swizzling is used here. Check one texture by decoding it;
  - how a `.kslt` names its parent layout;
  - how the game picks an ability's icon. Abilities Reloaded reused gallery-art files, which suggests an
    icon id in `ActionSkillParam` that points into a list of known icon textures.

**Port support**
- Replacing an existing icon needs none.
- Icons for **new** abilities or **new** heroes need one of two things:
  - an icon id in a table that can point at an *existing but unused* texture (data only, as Abilities
    Reloaded did); or
  - P1 aliases / P2 data patches, so the game finds a new file name.

**UI**
- An icon browser: every icon texture in the game, grouped (Heroes, Abilities, Portraits, Art), shown as
  thumbnails decoded from the real files.
- Drag a PNG onto an icon to replace it. The tool:
  - fits the image to the texture's size (crop / fit / fill, with a safe-area overlay for round icons);
  - encodes to the texture's own format (BC7/BC3/BC1/RGBA8) and builds mips if the original has them.
- Before/after and "show in context" previews: the icon composited on a screenshot of the matching menu.
- Templates: export the original as a PNG with its frame and alpha mask, so artists can paint over it.

**Output.** Changed `.kslt` files only. A pack such as `80_chara_icon.ext.kslt` is rebuilt with only the
replaced textures changed. If two mods replace different icons in the same pack, the merge step (§4.7)
combines them at the texture level.

**Risks**
- A wrong format or size gives a grey or garbled icon, or a crash if the header and size disagree. The mod
  doctor checks this.
- Swizzling.
- The 10 MB pack is shared by every hero mod, so conflicts are very likely without merging.
- ASTC textures (if any are found) can't be shown in the port yet.

**Milestones**
1. I1: decode every KSLT texture to PNG; byte-identical repack.
2. I2: replace textures in single-texture files (ability icons, portraits, art).
3. I3: replace textures inside packs (`80_chara_icon`), with texture-level merging.
4. I4: menu-context preview.
5. I5: icons for new abilities and heroes (with §4.3/§4.4 and P1/P2).

### 4.3 Ability making and editing

**Files**
- Per hero (`ACTION\ACTDATA\<id>_*`):
  - `act.bin.ZL_`, `bullet.bin`, `bullet_control.bin`, `bullet_shift.bin`, `link.bin`
  - `SkillGrowthParam.bin`, `AttachEffect.bin`, `AttachSE.bin`, `HitSE.bin`
- AI: `AI\<id>_SetAct.bin` and `_SetPlan.bin`.
- Shared:
  - `ActionSkillParam.bin.ZL_` (1784 abilities), `ActionSkillGrowthParam`
  - `ActionSkillText`, `ActionSkillBonusText`, `SkillSynergyMatrix`
  - `DataAdvancement.bin` (unlock levels / AP), `EffectTrans`
- Animations and effects:
  - `ACTION\MOTION\<id>_mot.bin.ZL_` (G2A slots)
  - `Effect\*.pefc`, `effect_control_action.bin`, `effect_resource_battle.bin`
- Sound: `SOUND\<id>_<Name>.ktsl2asbin`.
- Text and icons: §4.1 and §4.2.

**Known / unknown**
- Known:
  - the container layout of every table (count + fixed records) and the record sizes;
  - that appending records works (Abilities Reloaded);
  - which `act` fields a real ability edit changes.
- Unknown: **what most fields mean**. Plan to work them out:
  1. **Statistics across all 315 ids.** For each table and each 4-byte offset, sort the field into float,
     small enum, index into another table (its values stay below that table's count), hash (matches a
     hash-table entry or AttachSE sound hash) or flag bits. This gives a typed skeleton of every table in a
     day.
  2. **Real mods as labelled diffs.** Abilities Reloaded and Projectiles Plus edit known things, such as
     "faster projectile" and "new ability at level 10". Studied locally, never copied.
  3. **Recompiled loader code.** Find the function that reads the table (via the path string) and read the
     offsets it uses and what it does with them.
  4. **In-game A/B tests** through the autotest runner: change one field, replay a scripted ability, and
     compare damage numbers, timing and screenshots. P6 (read tracer) makes this much faster.
- The result is a **schema file per table** (YAML: field name, offset, type, enum values, references to
  other tables, confidence). The schema files are shared with the Blender add-on (§5.2) and live in the
  repo. They are our own research and contain no game data.

**Port support**
- None, as long as abilities stay within what the tables allow (data only, works on Switch too).
- New animations use the Blender add-on's G2A writer.
- If the number of ability slots per hero (4 + an ultimate?) or the synergy count is fixed in code, raising
  it needs P3.
- New sound effects need a KTSL2 writer, or P1 aliases to a whole replaced bank.

**UI.** An **Ability Studio** page.
- Pick a hero to get their abilities as cards: icon, name, type, level unlocked.
- **Edit view** (an ability = an `ActionSkillParam` row + its `act` records + bullets + links +
  growth):
  - Friendly fields first: damage, cost, cooldown, range, projectile speed and count, element/status, stun,
    level unlocked, growth per rank. Each field shows "known / likely / raw" confidence.
  - A **raw grid** under an "Advanced" fold, holding every field with its schema name and type.
- **New ability** = "Clone from…" any ability of any hero. The tool copies the records, appends them to this
  hero's tables, re-links all indexes (act → bullet → bullet_control → link → growth), assigns new string
  hashes and opens the icon and text editors.
- **AI**: a simple "AI may use this ability: often / rarely / never" control, which edits `SetAct`.
- Preview: a frame timeline of the act record (startup, active, recovery bars from the timing fields once
  known). For now "Test in game" goes straight to a training room with this hero (debug-chapter hook, if the
  port has one).

**Output.** Changed per-hero ACTDATA files, the shared tables, text and icons, all in one mod folder. The
project stores ability-level edits ("hero 0000: ability 3 damage ×1.2", "added ability cloned from
0407:2"), so the same project can be rebuilt over other mods.

**Risks**
- **Index chains.** Appending a record without fixing every cross-reference crashes or plays the wrong move.
  The cloner must find every reference using the schema. The doctor checks that no index is out of range
  and that every hash resolves.
- **Shared tables conflict.** `ActionSkillParam` and `DataAdvancement` are touched by every ability mod. This
  is the main reason to plan §4.7 and P5.
- **Save data.** Ability levels and AP live in saves. Removing a mod that added abilities may leave save
  entries pointing at missing rows. Back up `save\` before the first launch, and never wipe user saves.
- **Online / co-op** desync, if used.
- **Unknown IPS.** Abilities Reloaded ships an IPS. If it raises a code limit (for example abilities per
  hero), the same edit needs P3 in the port. We need to find out what it patches. See §5.3.

**Milestones**
1. A1: read and write all ACTDATA/AI tables byte-identically; build the field-statistics tool.
2. A2: schema v0 from statistics and mod diffs; edit numbers of existing abilities (damage, cost, cooldown,
   projectile speed) and export. **First big player-facing win.**
3. A3: Ability Studio UI with known/likely/raw fields; AI usage control.
4. A4: clone an ability within the same hero (new record chain, text, icon via §4.2).
5. A5: clone an ability **from another hero**. Needs motions (Blender G2A copy between rigs), effects and
   sound references carried across. Hard part: rig and effect compatibility.
6. A6: new animations from Blender; new effects (only once `.pefc` is understood).

### 4.4 Character making (new heroes on the roster)

**Goal.** Add heroes **next to** the existing ones: a new slot on the select screen, with model, textures,
moveset and abilities, stats, icons, name, voice and SE. Replacing an existing hero ("reskin / reimagine")
comes first, because it needs nothing new.

**Files per hero**
- `ACTION\MODEL\<id>_mdl.bin.ZL_`, `ACTION\TEXTURE\<id>_000.g1t.ZL_` (+ costumes),
  `ACTION\MOTION\<id>_mot.bin.ZL_`.
- All `ACTION\ACTDATA\<id>_*` and `AI\<id>_*`.
- `Effect\ACTION\<id>_ae.bin.ZL_`, `SOUND\<id>_<Name>.ktsl2asbin`.
- Rows in shared tables:
  - `ActionDataParam`, `ModelParam`, `PartsParam`, `MotionPackParam`, `ActionSkillParam`, `ActionVoiceRef`,
    `ActionDLCParam`, `BoneParam`, `EVModelParam`;
  - `DATA\DataCharacter`, `DataPlayer`, `DataCharaSet`, `DataCharacterSelectStillFormation`, `DataUnlock`,
    `DataCostumeName`, `DataHeroVoice*`, `LoadSetCharacter`, `TeamUpgrade`;
  - `SkillSynergyMatrix`.
- UI: §4.2 (icon, portraits, stills, select-screen art). Text: §4.1 (name, bio, ability text, voice
  subtitles).

**Roster approach, in three tiers**

1. **Tier 1: replace a hero** (data only, works everywhere). Swap a model, textures, moves, stats, name and
   icons onto an existing id. This is what people do today, but by hand.
2. **Tier 2: fill an empty slot** (data only, if the select screen allows it). The 20 empty hero-shaped DLC
   slots already have every per-character path in the program, so a new hero can live in `0416_DLC_16` and
   friends without code changes. Unknowns to settle first:
   - **Which tables put a hero on the select grid** (`DataPlayer` / `DataCharaSet` /
     `DataCharacterSelectStillFormation` / `ActionDLCParam`), and **whether the grid size is fixed**. The
     base game plus DLC already fills it. MUA3's grid scrolls; is there room?
   - **UI files named by hero, not slot** (`SKILL_<HERO>_A_0n`, `still_<id>_<HERO>_*`, `<id>_<HERO>_msg`).
     For an empty slot no such name exists in the program. Options:
     - find the table/code that builds or chooses those names, and point the slot at an existing name
       (a data patch, P2);
     - alias new file names (P1);
     - for character icons, add a texture to `80_chara_icon.ext.kslt` under the name the code looks up.
   - **Sound bank:** no `SOUND` path exists for empty slots. Either the voice table can point the slot at an
     existing bank id (reuse a hero's voice), or P1/P2 is needed to give it its own bank.
   - **DLC entitlement:** empty DLC ids may be gated by pack ownership (P7). The port controls that.
   - **Saves:** heroes are saved by id (levels, costumes, team). A slot used by a mod that is then turned
     off leaves save data for an "empty" hero. We take `slots.txt` from SVR11: the Mod Maker keeps one
     assignment per hero mod (`mods\slots.txt`: `0416_DLC_16 = Nova Prime (author)`), never reuses a slot
     while a save refers to it, and warns before turning off a hero mod that has save progress.
   - **Max 20 new heroes** (plus maybe some `LD_OTHER` slots if they turn out playable).
3. **Tier 3: more slots than the program has** (port only, P3). Raise the id range by hooking the loops and
   tables that enumerate ids, and generate path strings for new ids at boot. This mod would only work in this
   port, never on Switch or emulators; the manifest says `needs_port_feature=extra_slots`. Plan it only after
   Tier 2 shows exactly which code walks the id list.

**Building the hero itself (the wizard)**, modelled on SVR11's superstar wizard. The template is "start from
a hero":

1. **Basics:** name (all languages: §4.1), slot (Tier 1: which hero to replace; Tier 2: which free slot,
   from `slots.txt`), template hero ("moves like…").
2. **Look:**
   - The model is the template's, or one imported from Blender (`.blend` / FBX with the MUA3 rig, through
     the Blender add-on's G1M writer).
   - Textures: drag PNGs per material, encoded to G1T.
   - Costumes: up to the template's costume count, each with its own textures.
3. **Moves and abilities:** the template's moveset is copied whole, retargeted to the new slot. All
   record chains are copied and ids renamed. Abilities can then be swapped one by one from any hero
   (§4.3 clone) and tuned.
4. **Stats:** health, strength, durability, energy, mastery and growth (the friendly fields of
   `DataCharacter` / `ActionDataParam`, once the schema is known); team bonuses and synergies.
5. **Icons and art:** select icon, portrait, dialogue icon, stills (A–D), skill icons. There is a "make from
   the 3D model" option: render a posed model in a turntable view (from the Blender add-on or a small
   built-in viewer), plus your own PNGs.
6. **Voice and SE:** pick an existing hero's voice bank and SE set (Tier 1/2 data). Importing your own WAVs
   needs a KTSL2 writer (later), and mod authors must have rights to any audio they use.
7. **Summary:** the mod doctor's results, then Save / Install / Test in game (test = start the port with
   only this mod, on a throwaway save, straight into a stage or the select screen).

**Port support.** Tier 1 needs none. Tier 2 probably needs P1/P2 for UI names and voice, plus P7. Tier 3
needs P3.

**Output.** One mod folder with every file the hero needs, plus a `slots.txt` entry written by the installer
(not inside the mod). The manifest records `slot=0416_DLC_16` (the id it was made for), and the installer can
**move a hero to another free slot** by renaming files and rewriting ids, because the project knows every id
reference.

**Risks**
- **Unknown roster tables.** Tier 2 might not be possible if the select grid is code-fixed. Tier 1 then
  remains the deliverable, and Tier 2 waits for P2/P3.
- **Rig compatibility.** Models must use a skeleton that the template's motions drive. The Blender add-on
  must export to that rig, and the doctor checks bone names and counts against the template.
- **Memory and loading budgets.** A big custom model may run out of the game's per-character memory. That is
  a doctor check once limits are measured (SVR11 met exactly this).
- **Effects** tied to the template's bones.
- **Save corruption** (see slots.txt above; never wipe saves).
- **Legal:** players may port models from other games. The Mod Maker ships no assets, the repo stays
  source-only, and the docs ask authors to respect rights.

**Milestones**
1. C1: hero **reskin** (textures, costumes, name, icons) on an existing id. Uses §4.1, §4.2 and a G1T
   writer. High value, low risk.
2. C2: **replace a hero** with a Blender model on the same rig (Blender chat's writer), plus stats once the
   schema allows.
3. C3: **clone a hero into an empty DLC slot**, copied whole (e.g. "Captain America 2" in `0416`), as a
   research build. This answers the roster, UI-name, voice and save questions and decides how much P1/P2 we
   need.
4. C4: the new-hero wizard on Tier 2, with `slots.txt`, slot moving and the doctor.
5. C5: own voice and SE (KTSL2 writer).
6. C6: Tier 3 extra slots (P3), only if players run out of the 20.

### 4.5 Shared parts every feature uses

- **Format library:** zl, pkg, kslt, mes / hash_table, param tables + schemas, g1t, g1m / g2a (Blender
  chat), ktsl2 (later).
- **Base index:** a hash of every base file (game 4.0.1). The Mod Maker refuses to build against a different
  base, and the manifest records `base=4.0.1`.
- **Project store:** edits as structured operations (JSON), never copies of game files. Building runs base +
  edits → files.

### 4.6 The mod doctor (validation inside the tool)

Red problems block export and yellow ones need one confirmation. Each has a plain-English message and, where
possible, a Fix button.

- **File names.** A file name the game reads (`.ZL_` vs. plain), a path the game knows, case; a reminder that
  `X.g1t` is never read where the game wants `X.g1t.ZL_`.
- **Tables.** Record count vs. size; every index inside the target table's range; every hash resolves to a
  string or sound; act/HitSE counts equal.
- **Text.** Every new string in all 9 languages; glyphs in the font; format codes balanced.
- **Textures.** Texture size and format match the header; pack offsets consistent.
- **Models.** Bone set matches the template rig; vertex and memory budgets (measured); a material for every
  texture.
- **Slots.** Free in `slots.txt`; not used by a save (warning).
- **Port features.** A mod that needs P1–P3 is marked "PC port only" and won't load on Switch.
- **Report a problem:** one zip with the project, mod manifest, `mods.log`, `mua3.log` tail and doctor output.
  No game files, no saves.

### 4.7 Mods that edit the same files (merging)

- **The problem.** `ActionSkillParam`, `mes_Skill_*`, `80_chara_icon.ext.kslt`, `DataCharacter` and similar
  are shared. With whole-file replacement only the last mod in `order.txt` wins, so two ability mods break
  each other.
- **Phase 1, in the Mod Maker.** "Build merged mod": take every enabled Mod Maker project (and, best effort,
  plain mods by diffing them against base) and apply their edits in order onto the base. The result goes
  into one generated mod, `mods\_Merged (Mod Maker)`, placed last in `order.txt`. It is rebuilt whenever the
  mod list changes. This is like a "bashed patch" from other modding scenes.
- **Phase 2, in the port (P5).** The loader merges record patches itself, so players never run a merge step.
  This needs the Mods chat to agree on a patch format. The Mod Maker can write both forms.

---

## 5. Tech stack and how it fits with the other chats

### 5.1 Tech stack

**Decided (user, 2026-12-01): a standalone desktop app in Python with PySide6 (Qt), in `tools/mod_maker/`, released as a
single exe (PyInstaller) next to `mua3.exe`. The setup app / launcher's Mods page gets an "Open Mod Maker"
button.**

Why:
- **The format code is already Python.** The Blender add-on is Python, so one library can serve both.
- **Iteration speed.** Most of the work is format research and editors; Python with numpy is much faster to
  change than C++ inside the port.
- **Qt** gives tables, a node/tree browser, drag and drop, and an OpenGL view for model/icon previews.
- **Texture encoding:** BC7 through a small native helper. Use an existing permissive encoder such as
  bc7enc / `texconv`-style, or the port's own encoder code if it has one.

Alternatives considered:
- **Inside the game** (an in-game Mods menu by the In-Game Menus chat). Good for turning mods on and off,
  bad for editing tables and art. Keep the in-game part to "list / enable / order".
- **A tab in the RecompLauncher hub.** That launcher is generic and not ours to extend deeply. Add a link to
  the tool there; don't embed it.
- **C++ in the port.** Shares the port's KSLT code, but makes UI work slow and doubles the format code we
  already have in Python.

Process rules:
- The app is a GUI exe (no console).
- Every child process starts hidden. That covers the game for "Test in game", Blender headless for previews,
  and encoders.
- Scratch files go under `build\modmaker\` during development; in releases, under the user's mods folder in
  a `_modmaker_cache`.
- Storage stays within the 25–50 GB rule. Caches are capped and cleaned.

### 5.2 Sharing format code with the Blender add-on chat

- **Move the format modules to one shared package**, `tools/mua3_formats/` (zl, pkg, g1m, g2a, g1t, kslt,
  mes, param tables + schemas). Both `tools/blender_mua3/` and `tools/mod_maker/` import it. Blender gets a
  vendored copy at add-on build time, because Blender add-ons must be self-contained.
- **Ownership:**
  - The Blender chat keeps g1m / g2a / rig code.
  - The Mod Maker chat owns zl / pkg changes it needs plus kslt / mes / param / schema code.
  - Changes to another owner's module go through that chat.
- **Contract for the hero wizard:** the Blender add-on exports `<id>_mdl.bin` (+ G1T) for a given template
  rig, and the Mod Maker calls Blender headless (`blender -b --python …`, hidden) for "import FBX → MUA3
  model" and "render icon from model". Before the move, agree the module layout with the Blender chat
  (session `local_9a280304…`).
- **Round-trip tests live with each module.** Read every file of that type in the base RomFS, write it
  back, compare bytes. They run locally against `GameFiles`; no game data goes into the repo or CI.

### 5.3 Relying on the Mods chat's loader

The Mod Maker writes what the loader reads. It does not add its own loading.

- **Output format.** `mods\<Mod name>\romfs\…` plus `mods\<Mod name>\modmaker.txt` (the manifest: id,
  version, author, `made_with`, `base=4.0.1`, `needs_port=<version>`, `needs_port_feature=…`, slot). A line
  goes in `mods\order.txt` (new mods at the bottom, on). The sharable file is `<id>.mua3mod`, a zip of that
  folder that the Mod Maker's installer unpacks. The plain folder also works when unzipped by hand, so
  sharing needs no Mod Maker.
- **ExeFS / IPS.** The Mods chat is adding toggleable ExeFS (IPS) support. The Mod Maker:
  - emits `exefs\` content only in the form the loader documents as supported (and only for features that
    need it, P2/P3);
  - reads the loader's list of supported patch types from `docs/mods.md`, or a machine-readable list if the
    Mods chat provides one;
  - first asks the Mods chat what the Abilities Reloaded / SoloMode IPS (`E853C44F…`) patches. If it raises
    a code limit that ability mods depend on, that limit needs a port-native fix (P3) that the Mod Maker can
    then rely on.
- **Asks for the Mods chat**, to be agreed, none blocking M1–M3:
  - P1 path aliases;
  - P4 mod-only test launch;
  - P5 table merge (later);
  - a `mods.log` line per mod that the Mod Maker can parse for its status page;
  - keeping the `hle::mods::Scan` fields stable.
- **Status in the Mod Maker.** After a game run the Mod Maker reads `mods\mods.log`: what loaded,
  conflicts, unsupported parts. It shows that per mod with "fix" links (for example "two mods replace
  `mes_Skill_eng` → build merged mod").

### 5.4 Repo and release rules

- **What goes in the repo:** the tool's source, schemas (our field names and offsets) and docs only. Never
  game files, extracted assets, mods made with the tool, or anything from `F:\Downloads\MUA3Mods`.
- **Test fixtures** are generated at test time from the local `GameFiles` dump.
- **Releases:** the Mod Maker exe ships with the port release (release process in memory /
  `make_release`). The user decides when.

---

## 6. Validation and test plan

1. **Format round trips** (per module, local): every `.ZL_`, pkg, kslt, mes/hash_table, param table and g1t
   in `GameFiles\game\romfs` read → write → byte-identical. Run with `python -m mua3_formats.selftest`.
   Must pass before any editor ships.
2. **Schema checks:** for each table schema, every index field is in range and every hash resolves across
   all 315 ids. A schema change that breaks this on base files is wrong.
3. **Edit tests:** one small scripted edit per feature (rename a hero, swap one icon, damage ×2 on one
   ability, clone one ability, clone a hero into `0416`). Build the mod, then reload with the format
   library and check the edit, and only the edit, is there (diff against base).
4. **In-game tests** through the existing autotest runner (`autotest/`), on CPUs 8–15 at below-normal
   priority, on a separate test install with its own save folder, **never a played install's saves**:
   - boot with the test mod alone (P4 or `order.txt`), check `mods.log` for loaded / no conflicts;
   - scripted path to the screen the edit affects (select screen, ability menu, a fight), take screenshots,
     compare with a baseline (text visible, icon changed, ability damage number in range);
   - hero clone: select the hero in the empty slot, start a stage, use each ability, no crash for N minutes;
     save and reload;
   - mod off again: game boots, save still loads (save-safety test for slots).
5. **Switch / emulator compatibility (optional):** romfs-only mods (text, icons, ability numbers, Tier 1
   heroes) should also work on an emulator. Spot-check one per feature if the user wants that claim made.
6. **Doctor tests:** a set of deliberately broken mods (wrong texture size, out-of-range index, missing
   language, `.g1t` without `.ZL_`), each of which must be caught with the right message.
7. **Screenshots for the user** at each visible milestone (renamed hero, new icon, new ability, new hero on
   the select screen).

---

## 7. Milestones (ordered by value against effort)

| # | Milestone | Player value | Effort | Needs |
| --- | --- | --- | --- | --- |
| M0 | Shared `mua3_formats` (zl, pkg, kslt, mes, param), round-trip tests, project store, install/export, app shell | — (foundation) | M | Blender chat agreement on layout |
| M1 | **Text editor**: edit any string in all 9 languages, export a mod | high | S | — |
| M2 | **Icon editor**: replace ability icons, portraits, art; then pack icons with texture merging | high | M | KSLT header/swizzle research |
| M3 | **Ability tuning**: friendly fields for existing abilities, raw grid, AI usage | very high | M | field statistics + schema v0 |
| M4 | **Hero reskin / replace** (textures, costumes, name, icons; Blender model on the same rig) | very high | M | G1T writer; Blender chat's G1M writer |
| M5 | **Build merged mod** (text, icons, tables) | high (stops mod fights) | M | M1–M3 |
| M6 | **New abilities** (clone within a hero, then across heroes) with icon and text | very high | L | M2, M3; motions from Blender |
| M7 | **Research build: hero clone into empty DLC slot** | decides M8 | M | P7 check; maybe P1/P2 |
| M8 | **New-hero wizard** on free slots, `slots.txt`, slot moving, doctor rules | very high | L | M4, M6, M7; P1/P2 if needed; P4 |
| M9 | Own voice / SE (KTSL2), new effects (pefc) | medium | L | format research |
| M10 | Extra slots beyond the program's ids (port only) | medium | XL | P3 |

S = days, M = 1–2 weeks, L = several weeks, XL = open-ended. These are rough figures to order the work, not
promises.

**First steps after approval:**

1. Agree the shared format package with the Blender chat.
2. Build M0 + M1 (the text editor is the smallest end-to-end slice: read → edit → mod folder → game shows
   it).
3. Run the field-statistics pass over all ACTDATA tables in parallel, because M3, M6 and M8 all depend on
   it.

## 8. Open questions for the user

1. ~~**Stack**~~ **Decided 2026-12-01:** standalone Python/Qt (PySide6) app, opened from the launcher's
   Mods page.
2. ~~**Scope of the first release**~~ **Decided 2026-12-01:** the first release ships text + icons + ability
   tuning (M0–M3); hero reskins (M4) follow in a later release.
3. ~~**Port-only features**~~ **Decided 2026-12-01: both.** The Mod Maker makes Switch-compatible mods and
   port-only mods. Each project has a target setting: "Switch-compatible", which hides or blocks features
   that need P1–P3, or "PC port". The doctor and the manifest (`needs_port_feature=`) label every port-only
   mod "PC port only". Where a feature can be done either way, the Switch-compatible way is used.
4. ~~**Shared format package**~~ **Decided 2026-12-01: yes.** `tools/blender_mua3/formats` moves into a
   shared `tools/mua3_formats/`, done together with the Blender chat (layout and timing agreed with it
   first).
