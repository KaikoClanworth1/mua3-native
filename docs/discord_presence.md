# Optional Discord Rich Presence (Windows)

This is a proposed, opt-in feature of the native executable. It uses the local
Discord Desktop client's named-pipe RPC endpoint. There is no companion process,
Discord bot, token, HTTP service, SDK dependency or telemetry. Discord itself
handles activity sharing according to the user's Discord settings.

## Enable it

Build the port from source using [building.md](building.md). This contribution has been rebased against v0.4.19. Use your own lawful
game installation; a build without the locally recompiled game is not playable.
The release packaging script already collects the objects listed in the mua3
CMake target, so the two added C++ translation units are included automatically.

Create a Discord application in the [Developer Portal](https://discord.com/developers/applications).
Choose its display name, copy its public Application ID, and make sure activity
sharing is enabled in the desktop client. No client secret or bot token is needed.

Create `discord_presence.ini` in the game's working directory (normally the
folder containing mua3.exe):

```ini
enabled=0
application_id=
show_chapter=1
show_team=1
show_levels=0
show_checkpoint=1
spoiler_free=1
dynamic_assets=0
checkpoint_art=1
rotate_heroes=1
rotation_seconds=30
large_asset=
small_asset=
menu_asset=
```

Set `application_id` to your own application's numeric ID (17–20 digits),
then explicitly set `enabled=1`. Restart the game after changing the file. The
default without valid configuration is disabled; it does not attempt to open
a Discord pipe. Spoiler protection is **on by default**, even when presence is
enabled. To show chapter, checkpoint and team information, explicitly set
`spoiler_free=0`. Keep it enabled if you do not want those details shared. To turn the feature off, set `enabled=0` and restart the game.

## Optional artwork

Do not distribute extracted game textures or use artwork you lack permission to
publish. Upload artwork you are authorized to use to the same Discord application.
The integration does not upload, extract, fetch or distribute image files.
The public application ID and corresponding assets must match.

Declare the exact uploaded keys in `discord_presence_assets.txt` (one key per
line, with no file extensions; lines starting with # or ; are ignored). The
allowlist accepts up to 300 distinct lowercase keys using letters, digits,
underscores and hyphens. It is an offline declaration, not a server-side check.

For example, after uploading permitted artwork with those names:

```text
mua3
chapter_03
checkpoint_03_01_00
hero_0019
hero_0009
hero_0010
hero_0001
```

Then set `dynamic_assets=1`, `large_asset=mua3` and `menu_asset=mua3` if
you have uploaded a generic, non-spoiler logo under that key. Static artwork
can also be selected with `large_asset` while dynamic artwork is disabled.
Leave all artwork settings blank for text-only presence.

Key conventions:

| Key | Purpose |
| --- | --- |
| `mua3` | Generic non-spoiler image/fallback |
| `chapter_NN` | Chapter art |
| `checkpoint_CC_SS_PP` | Saved chapter, section and checkpoint (zero padded) |
| `hero_NNNN` | Confirmed base roster save ID (0–39, zero padded) |
| `stage_st081`, `stage_st091` | Optional known stage-specific alternatives |
| `menu_asset` | Configured key used on the title screen |

Location priority: matching saved checkpoint, recognized stage/chapter art,
then generic configured image. Missing portrait keys are skipped. A rejected
asset-bearing activity is retried once without assets and remains text-only for
that session if applicable; Discord may also silently omit invalid keys.
The presence is intentionally limited to two short English lines; hover text may
identify the saved checkpoint and portrait. Default portrait rotation is about
30 seconds (configurable to 15–300 seconds; updates are sampled every 15 seconds).

## Privacy and limitations

- Configuration and save reads, pipe connection, RPC messages, retries and waits all run on a separate worker (best-effort below-normal thread priority). No Discord call is made from the gameplay thread.
- Presence is disabled by default, and for headless, diagnostic/scripted and
  debug-stage launches recognized by the main entry point.
- The worker reads only the known-size 4.0.1 `save00` from the account folder;
  it never writes the save or accesses guest memory. Save validation is
  conservative: matching redundant copies, chapter, roster and level records.
  A timestamp check rejects a read when the filesystem reports a concurrent write.
- The chapter is inferred from upstream's stage signal, not the live player's
  position. The party/checkpoint come from a matching **saved** chapter.
  Unsaved roster changes are not tracked. Unknown stages fall back to generic
  presence. DLC/mode detection and unknown hero IDs are not resolved by guessing.
- Spoiler-free mode clears details, hero portraits and custom location art;
  only the conventionally named generic `mua3` image may remain. Ensure that
  key actually contains a non-spoiler image. Static portrait art is suppressed
  outside recognized gameplay.
- The worker connects to local `discord-ipc-0` through `discord-ipc-9` pipes,
  uses bounded overlapped I/O and reconnects when necessary. The port's
  existing TerminateProcess exit paths only signal shutdown; they do not
  wait for Discord or the worker. On orderly C++ scope exit, the worker is
  joined after cancellation; no final RPC reply is awaited. Discord observes
  local pipe closure and process exit. No user account credentials are collected.
- Uses Discord Desktop RPC protocol messages directly using Win32 named pipes
  and the C++ standard library, plus the port's existing logging/stage APIs.
  No new external library or SDK and no new third-party licence dependency.
  Maintainers may prefer a different integration interface.

## Test

Portable model tests (no game, network, artwork or Discord needed):

```sh
python tests/discord_presence/run.py
```

On Windows use an x64 Native Tools Command Prompt, with `--cxx cl` if needed.
On Linux use a C++20 compiler such as GCC or Clang. Fixtures are generated in
memory and do not contain real save data.

For a real Windows smoke test:

1. Verify no local IPC connection with the config absent, enabled=0, or an invalid ID.
2. Enable with your own app ID, leave spoiler_free=1, launch with Discord closed,
   then open Discord while playing. Verify no visible chapter, hero or checkpoint.
3. Close Discord while playing and reopen it. Check gameplay responsiveness
   and resumption of activity (compare frame times with presence disabled).
4. Explicitly set spoiler_free=0, restart, save in a recognized chapter, verify
   saved party, checkpoint image and four-portrait rotation.
5. Check missing keys, re-enable spoiler protection, verify reconnection and exit.
   Confirm that the presence disappears after the game process exits.
6. Verify headless/debug launch does not send presence and save files remain untouched.
7. For release builds, check both discord_presence object files are shipped in
   sdk/obj and linked by the setup, but no recompiled game is distributed.

The v0.3 behavior was exercised by a player on Windows with Discord Desktop.
The revised portable tests were run on Linux. Windows compilation, measured
frame times, release packaging, and a fresh Discord session on the revised
implementation remain to be tested.
