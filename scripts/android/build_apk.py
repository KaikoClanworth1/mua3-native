"""Builds the Android app (build/android/apk/MUA3Native.apk) without Gradle.

  python scripts/android/build_apk.py [--debuggable] [--new-key] [--version-code N]

It packages the native library that scripts/android/build.ps1 built (build/android/libmain.so) with the Java side
(android/), using the Android SDK's own tools: aapt2, javac, d8, zipalign, apksigner. ANDROID_HOME and JAVA_HOME
override the default places (D:\\Android\\sdk, D:\\Android\\jdk17).

The APK holds the runtime and the launcher only: no game code and no game data.

The signing key (MUA3_ANDROID_KEYSTORE, default <main checkout>/keys/android/mua3.keystore, a git-ignored folder)
must stay the same for an update to install over the app, so a missing key stops the build; --new-key makes one,
once. Back it up.
"""

import argparse
import os
import re
import shutil
import subprocess
import sys
import zipfile
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
MAIN = REPO  # the main checkout (a worktree sits in <main>/.claude/worktrees/<name>)
m = re.match(r'^(.*)[\\/]\.claude[\\/]worktrees[\\/][^\\/]+$', str(REPO))
if m:
    MAIN = Path(m.group(1))
SDK = Path(os.environ.get('ANDROID_HOME', r'D:\Android\sdk'))
JAVA = Path(os.environ.get('JAVA_HOME', r'D:\Android\jdk17'))
NDK = SDK / 'ndk' / '30.0.16248370'
BUILD_TOOLS = SDK / 'build-tools' / '36.1.0'
PLATFORM_JAR = SDK / 'platforms' / 'android-36' / 'android.jar'
LLVM = NDK / 'toolchains' / 'llvm' / 'prebuilt' / 'windows-x86_64'
NATIVE = REPO / 'build' / 'android'
OUT = NATIVE / 'apk'
KEYSTORE = Path(os.environ.get('MUA3_ANDROID_KEYSTORE', MAIN / 'keys' / 'android' / 'mua3.keystore'))
KEY_ALIAS = 'mua3'
KEY_PASS = 'mua3native'  # (not a secret: the key file is what has to stay the same and private)
NO_WINDOW = 0x08000000  # CREATE_NO_WINDOW: no console window takes the focus


def run(*args, **kw):
    print('>', ' '.join(str(a) for a in args), flush=True)
    subprocess.run([str(a) for a in args], check=True, creationflags=NO_WINDOW, **kw)


def version(name=None):
    """(name, code) from git describe: v0.4.13-7-gabc -> 0.4.13-7-gabc, 413007 (commits since the tag last).
    `name`: a release's version in place of git describe (0.4.14 -> 414000, the code of a build at tag v0.4.14)."""
    d = name or subprocess.run(['git', 'describe', '--tags', '--always', '--dirty'], cwd=REPO, capture_output=True, text=True,
                               creationflags=NO_WINDOW).stdout.strip() or 'dev'
    g = re.match(r'v?(\d+)\.(\d+)\.(\d+)(?:-(\d+))?', d)
    if not g:
        return d, 1
    major, minor, patch, extra = int(g[1]), int(g[2]), int(g[3]), int(g[4] or 0)
    return d.lstrip('v'), ((major * 100 + minor) * 100 + patch) * 1000 + min(extra, 999)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--debuggable', action='store_true', help='test builds: adb run-as can reach the app')
    ap.add_argument('--new-key', action='store_true', help='make the signing key (once)')
    ap.add_argument('--version-code', type=int, default=0)
    ap.add_argument('--version-name', help='a release build made off its tag: 0.4.14 (the code follows from it)')
    args = ap.parse_args()

    lib = NATIVE / 'libmain.so'
    if not lib.exists():
        sys.exit(f'{lib} is missing: run scripts\\android\\build.ps1 first')
    env = dict(os.environ, JAVA_HOME=str(JAVA))
    if not KEYSTORE.exists():
        if not args.new_key:
            sys.exit(f'The signing key {KEYSTORE} is missing. An app signed with another key cannot update an '
                     f'installed one: restore the key from its backup, or pass --new-key to make a new one.')
        KEYSTORE.parent.mkdir(parents=True, exist_ok=True)
        run(JAVA / 'bin' / 'keytool.exe', '-genkeypair', '-keystore', KEYSTORE, '-alias', KEY_ALIAS, '-keyalg', 'RSA',
            '-keysize', '2048', '-validity', '36500', '-storepass', KEY_PASS, '-keypass', KEY_PASS,
            '-dname', 'CN=MUA3 Native')
        print(f'New signing key: {KEYSTORE}. Back it up.')

    version_name, version_code = version(args.version_name)
    if args.version_code:
        version_code = args.version_code
    if OUT.exists():
        shutil.rmtree(OUT)
    (OUT / 'classes').mkdir(parents=True)

    # Resources and manifest
    link = [BUILD_TOOLS / 'aapt2.exe', 'link', '-o', OUT / 'base.apk', '-I', PLATFORM_JAR,
            '--manifest', REPO / 'android' / 'AndroidManifest.xml', '--version-name', version_name,
            '--version-code', str(version_code), '--min-sdk-version', '29', '--target-sdk-version', '36']
    if args.debuggable:
        link.append('--debug-mode')
    res = REPO / 'android' / 'res'
    if res.exists() and any(p.is_file() for p in res.rglob('*')):
        run(BUILD_TOOLS / 'aapt2.exe', 'compile', '--dir', res, '-o', OUT / 'res.zip')
        link.append(OUT / 'res.zip')
    # The app's icon, made here from the README's logo (docs/images/game-logo.png): an adaptive icon, the logo
    # whole inside the part every launcher shape keeps (a circle of 66 of 108 dp), on the launcher's dark blue.
    from PIL import Image
    gen = OUT / 'res_icon'
    for d in ('mipmap-xxxhdpi', 'mipmap-anydpi-v26', 'values'):
        (gen / d).mkdir(parents=True)
    with Image.open(REPO / 'docs' / 'images' / 'game-logo.png') as logo:
        logo = logo.convert('RGBA')
        w = 236  # (432 px = 108 dp; a 2:1 picture this wide has its corners on the 264 px circle)
        logo = logo.resize((w, round(w * logo.height / logo.width)), Image.LANCZOS)
        fore = Image.new('RGBA', (432, 432), (0, 0, 0, 0))
        fore.paste(logo, ((432 - logo.width) // 2, (432 - logo.height) // 2), logo)
        fore.save(gen / 'mipmap-xxxhdpi' / 'ic_launcher_foreground.png')
    (gen / 'mipmap-anydpi-v26' / 'ic_launcher.xml').write_text(
        '<?xml version="1.0" encoding="utf-8"?>\n<adaptive-icon xmlns:android="http://schemas.android.com/apk/res/android">\n'
        '    <background android:drawable="@color/ic_launcher_background" />\n'
        '    <foreground android:drawable="@mipmap/ic_launcher_foreground" />\n</adaptive-icon>\n', encoding='utf-8')
    (gen / 'values' / 'ic_launcher.xml').write_text(
        '<?xml version="1.0" encoding="utf-8"?>\n<resources>\n    <color name="ic_launcher_background">#0A0D14</color>\n</resources>\n',
        encoding='utf-8')
    run(BUILD_TOOLS / 'aapt2.exe', 'compile', '--dir', gen, '-o', OUT / 'res_icon.zip')
    link.append(OUT / 'res_icon.zip')
    run(*link)

    # Java
    sources = list((REPO / 'android' / 'java').rglob('*.java'))
    # SDL's own activity classes, from the SDL the native side is built from
    sources += list((MAIN / 'external' / 'SDL' / 'android-project' / 'app' / 'src' / 'main' / 'java').rglob('*.java'))
    (OUT / 'sources.txt').write_text('\n'.join(f'"{s.as_posix()}"' for s in sources))
    run(JAVA / 'bin' / 'javac.exe', '-nowarn', '-Xlint:-options', '-source', '8', '-target', '8', '-encoding', 'UTF-8',
        '-bootclasspath', PLATFORM_JAR, '-classpath', BUILD_TOOLS / 'core-lambda-stubs.jar', '-d', OUT / 'classes',
        f"@{OUT / 'sources.txt'}")
    with zipfile.ZipFile(OUT / 'classes.jar', 'w') as jar:
        for c in (OUT / 'classes').rglob('*.class'):
            jar.write(c, c.relative_to(OUT / 'classes').as_posix())
    run(BUILD_TOOLS / 'd8.bat', '--release', '--min-api', '29', '--lib', PLATFORM_JAR, '--output', OUT,
        OUT / 'classes.jar', env=env)

    # Native libraries without their debug info (the unstripped ones stay in build/android for crash symbols)
    libs = {
        'libmain.so': lib,
        # (the custom graphics driver loader and its hooks, when external/libadrenotools was there at build time)
        **{n: NATIVE / n for n in ('libmua3_driver.so', 'libhook_impl.so', 'libmain_hook.so') if (NATIVE / n).exists()},
        'libSDL3.so': NATIVE / 'SDL' / 'libSDL3.so',
        'libc++_shared.so': LLVM / 'sysroot' / 'usr' / 'lib' / 'aarch64-linux-android' / 'libc++_shared.so',
    }
    (OUT / 'lib').mkdir()
    for name, src in libs.items():
        run(LLVM / 'bin' / 'llvm-strip.exe', '--strip-debug', '-o', OUT / 'lib' / name, src)

    with zipfile.ZipFile(OUT / 'base.apk', 'a', zipfile.ZIP_DEFLATED) as apk:
        apk.write(OUT / 'classes.dex', 'classes.dex')
        # The font of the on-screen controls and the launcher (Exo 2, SIL OFL 1.1), with its licence
        for f in sorted((REPO / 'third_party' / 'fonts' / 'exo2').iterdir()):
            apk.write(f, f'assets/fonts/{f.name}')
        logo = REPO / 'docs' / 'images' / 'game-logo.png'  # the launcher's first page (the README's logo)
        if logo.exists():
            apk.write(logo, 'assets/logo/game-logo.png')
        if 'libmua3_driver.so' in libs: # (libadrenotools, BSD-2-Clause: its licence goes with it)
            apk.write(MAIN / 'external' / 'libadrenotools' / 'LICENSE', 'assets/licenses/libadrenotools-LICENSE.txt')
        for name in libs:
            apk.write(OUT / 'lib' / name, f'lib/arm64-v8a/{name}')
    run(BUILD_TOOLS / 'zipalign.exe', '-f', '-P', '16', '4', OUT / 'base.apk', OUT / 'aligned.apk')
    apk = OUT / 'MUA3Native.apk'
    run(BUILD_TOOLS / 'apksigner.bat', 'sign', '--ks', KEYSTORE, '--ks-pass', f'pass:{KEY_PASS}', '--out', apk,
        OUT / 'aligned.apk', env=env)
    for tmp in ('base.apk', 'aligned.apk', 'res.zip', 'res_icon.zip', 'sources.txt', 'classes.jar', 'classes.dex'):
        (OUT / tmp).unlink(missing_ok=True)
    shutil.rmtree(OUT / 'classes', ignore_errors=True)
    print(f'{apk} ({apk.stat().st_size / 1e6:.1f} MB, version {version_name} / {version_code})')


if __name__ == '__main__':
    main()
