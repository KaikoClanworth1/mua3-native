<p align="center">
  <img src="docs/images/game-logo.png" alt="Marvel Ultimate Alliance 3: The Black Order" width="505">
</p>

<h1 align="center">Marvel Ultimate Alliance 3 — PC Port</h1>

<p align="center">
  <i>The Black Order</i>, running natively on Windows. Not an emulator.<br>
  <b>By KaikoClanworth</b>
</p>

<p align="center">
  <a href="https://recomplauncher.com"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>
  &nbsp;
  <a href="../../releases/latest"><img alt="Latest release" src="https://img.shields.io/github/v/release/KaikoClanworth1/mua3-native?label=download&style=for-the-badge"></a>
</p>

<p align="center">
  <img src="docs/images/sentinel.jpg" alt="Wolverine on the shoulder of a Sentinel in front of the X-Mansion" width="100%">
</p>

> [!IMPORTANT]
> **There is no game in this repository or in the download.** You need your **own copy** of *Marvel Ultimate Alliance 3: The Black Order*, dumped from your own Switch. The setup builds the PC version from it, on your PC.

> [!TIP]
> **[Download the latest version](../../releases/latest)**, or install it from [RecompLauncher](https://recomplauncher.com). The port is still in development: if something goes wrong, please report it from the launcher.

---

## Pictures

<table>
  <tr>
    <td width="50%"><img src="docs/images/combat.jpg" alt="Fighting Sandman on the Raft"><br><sub><b>Sandman</b>, on the Raft</sub></td>
    <td width="50%"><img src="docs/images/x-mansion.jpg" alt="Sentinels attacking in front of the X-Mansion"><br><sub><b>Sentinels</b> at the X-Mansion</sub></td>
  </tr>
  <tr>
    <td><img src="docs/images/wakanda.jpg" alt="Star-Lord fighting in Wakanda's throne room"><br><sub><b>Wakanda's palace</b></sub></td>
    <td><img src="docs/images/avengers-tower.jpg" alt="The Guardians with Iron Man and Vision in Avengers Tower"><br><sub><b>Avengers Tower</b></sub></td>
  </tr>
  <tr>
    <td><img src="docs/images/main-menu.jpg" alt="The main menu with the Guardians of the Galaxy"><br><sub><b>The main menu</b>, with a new QUIT GAME</sub></td>
    <td><img src="docs/images/options.jpg" alt="The Graphics page in the game's options"><br><sub><b>Options → Graphics</b>, in the game's own menu</sub></td>
  </tr>
  <tr>
    <td><img src="docs/images/chapters.jpg" alt="Chapter select, showing Asgard"><br><sub><b>Chapter select</b></sub></td>
    <td><img src="docs/images/milano.jpg" alt="The Guardians of the Galaxy walking through the Kree ship"><br><sub><b>The Guardians</b>, at the start of the story</sub></td>
  </tr>
</table>

All pictures are of this port running.

---

## Install in 3 steps

1. **[Download](../../releases/latest) and unzip.** Take the `MUA3Native-…-Windows-x64.zip`.
2. **Open `MUA3Setup.exe`.** It looks for your game files and keys. You can also browse for them or drop them on the window.
3. **Press BUILD THE GAME, then PLAY.** The first build usually takes 15-30 minutes, and you can keep using your PC meanwhile.

<table>
  <tr>
    <td width="50%"><img src="docs/images/launcher-setup.png" alt="The setup: your game files, your keys, the build tools and where to install"></td>
    <td width="50%"><img src="docs/images/launcher-play.png" alt="The launcher after installing: PLAY, MODS, SETTINGS, REPORT A PROBLEM"></td>
  </tr>
</table>

Your dump is only read, never changed. To update, repair or uninstall, run `MUA3Setup.exe` again or use Windows Settings → Apps.

**You need**

- Your own dump of the **base game** (`.nsp` or `.xci`), the **4.0.1 update**, and any DLC you own.
- Your own console's `prod.keys`.
- Windows 10 or 11, 64-bit, and a graphics card with Direct3D 11.
- Microsoft's free **C++ build tools**. If they are missing, the setup offers to install them.
- About 25 GB of free space.

**Steam Deck:** build the game on a Windows PC, then copy the installed folder to the Deck. `READ ME FIRST.txt` in the download has the steps.

---

## What works today

- ✅ **The story**: every chapter has been loaded and played in test runs. DLC you own is installed with the game, or added later: drop its `.nsp` on the launcher's MODS page.
- ✅ **PC options in the game's own menu**: *Options → Graphics* and *PC Settings*, and *Quit Game* on the main menu.
- ✅ **Sharp picture**: up to 4K at your screen's real resolution, with render scale, anti-aliasing and AMD FSR.
- ✅ **60 fps**, or the original 30. 120 fps and more are there to try, and still experimental.
- ✅ **Couch co-op** for up to four players, each with their own controller.
- ✅ **LAN co-op** between PCs on the same network. Online co-op isn't supported.
- ✅ **Controllers**: Xbox, PlayStation, Switch Pro and others, with rumble. The button pictures in the game follow the device you use.
- ✅ **Keyboard and mouse**, with a mouse camera and keys you can change.
- ✅ **Mods** made for the Switch version, turned on and off in the launcher or in the game.
- ✅ **A launcher** that installs, repairs and updates the game, and keeps your saves, settings and mods.

**Updates.** When a newer version is out, the launcher shows **UPDATE NOW**. Your saves, settings and mods stay. After an update the game may prepare some shaders again, so effects can be missing for the first few minutes.

**Not tested enough yet.** Rumble has been tested only with simulated controllers, and AMD and Intel graphics cards only by players. Please say how it runs for you.

---

## Mods

Drop a mod's `.zip`, `.7z`, `.rar` or folder on the launcher's **MODS** page, or put its folder into `mods\` next to `mua3.exe`. Mods made for emulators or Atmosphere work as they are:

- **Retextures, data and menu mods** (`romfs`)
- **Code patches** (`exefs\*.ips`). The first start with a new set takes about a minute and a half longer.

Turn mods on and off, and change their order, on the same page or in the game under **Options → PC Settings → Mods**. Cheats are not supported. More in [docs/mods.md](docs/mods.md).

---

## Controls

Controllers work as on the Switch. Xbox and PlayStation controllers show their own buttons in the game. On the keyboard:

| Action | Switch button | Keyboard |
|---|---|---|
| **Move** | Left stick | W A S D |
| **Camera** | Right stick | Mouse, or Numpad 8 5 4 6 |
| **Light attack** | Y | J |
| **Heavy attack** | X | I |
| **Jump** | B | K |
| **Interact** | A | L |
| **Guard / dodge** | L | Q |
| **Ability** | R, with a face button | E |
| **Synergy link** | ZR, with a face button | 3 |
| **Emote** | ZL, with a face button | 1 |
| **Switch heroes** | D-pad | Arrow keys |
| **Menu** | + | Enter |

| Key | What it does |
|---|---|
| **F11** or **Alt+Enter** | Full screen / window |
| **F12** | Take a screenshot |

Every action can be moved to another key or a mouse button in **Options → PC Settings → Controls → Key Bindings**. The F keys are fixed.

---

## Something wrong?

1. Open the launcher, choose **REPORT A PROBLEM**, say what happened and press **Send**. The newest logs go along, and you can add pictures.
2. Look under **My reports** later: answers and questions appear there.

**Suggest something** works the same way. You don't need an account, and nothing is sent before you press Send. Your saves, keys and game files are never sent, and your Windows user name and PC name are taken out of the logs first.

Would you rather use GitHub? Open an [issue](../../issues/new) and attach `mua3.log` from the game's folder, with screenshots, your graphics card and your Windows version. Without the log we usually can't tell what went wrong.

---

## Support the project

If you enjoy the port: [Patreon](https://www.patreon.com/c/KaikoClanworth) · [Ko-fi](https://ko-fi.com/kaikoclanworth) · [PayPal](https://www.paypal.com/donate/?hosted_button_id=MS4C2WC38N3W2)

---

## For developers

How the port works and how to build it from source: [docs/building.md](docs/building.md).

## Credits

- **KaikoClanworth**: project lead, direction and testing.
- **[Claude Code](https://claude.com/claude-code)** (Anthropic's AI coding assistant) wrote most of the port's code, tools and docs.
- **ak2yny** made the controller icon set that the PlayStation and Xbox button prompts and controller screens are based on, used with permission. The controller drawings and the keyboard and mouse icons are our own.
- **The players** who send reports, logs and captures.
- **KOEI TECMO GAMES** (Team Ninja), **Nintendo** and **Marvel** made and published the original game.

<details>
<summary>Third-party code</summary>

[dynarmic](https://github.com/azahar-emu/dynarmic) (0BSD; its A64 decoder and IR are used by the recompiler),
[SDL3](https://github.com/libsdl-org/SDL) (zlib), [Dear ImGui](https://github.com/ocornut/imgui) (MIT),
[Boost](https://www.boost.org) (BSL-1.0), AMD [FidelityFX FSR 1](https://github.com/GPUOpen-Effects/FidelityFX-FSR) and
[FSR 3.1](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK) (MIT, `third_party/ffx_fsr1`, `third_party/ffx_fsr3`).
Font: [Exo 2](https://github.com/googlefonts/Exo-2.0) by Natanael Gama and The Exo 2 Project Authors (SIL Open Font
License 1.1, `third_party/fonts/exo2/`), used by the launcher.

NVIDIA DLSS: the optional DLSS upscaler (`mua3_dlss.dll`) uses NVIDIA's DLSS SDK, which is proprietary and not part of
this repository: builds include it only where the SDK is placed in `third_party/dlss`. NVIDIA, DLSS and the NVIDIA
logo are trademarks of NVIDIA Corporation. AMD FidelityFX and FSR are trademarks of Advanced Micro Devices, Inc.
</details>

## Legal

This is an unofficial fan project, not affiliated with or endorsed by Marvel, Nintendo or KOEI TECMO GAMES. *Marvel Ultimate Alliance 3: The Black Order* is © MARVEL, © Nintendo, and all related names, characters and trademarks belong to their owners.

No game code, game data or keys are in this repository or in the [releases](../../releases). Use the port only with a game you own, dumped from your own console. The logo and pictures above identify the game and show the port running; what they show belongs to the game's owners and is not licensed here.
