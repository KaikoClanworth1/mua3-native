#!/usr/bin/env python3
"""The full release check: plays every story chapter by itself and looks for what players report.

    python scripts/release_check.py run [--quick] [--exe <mua3.exe>] [--setup <MUA3Setup.exe>] [--only 9,2:0:1]
    python scripts/release_check.py plan [--quick]          what a run would do, and about how long
    python scripts/release_check.py accept <run folder>     make that run the baseline later runs are compared with
    python scripts/release_check.py fixed <id> --cause "..." --fix "..." [--commit <hash>] [--version vX]
    python scripts/release_check.py add --title "..." [--issue 12] [--cause ...] [--fix ...] [--commit ...] [--version ...]
    python scripts/release_check.py log                     write docs/release_findings.md again from the .json

Run it now and then (before a release, after big renderer / audio / timing changes), not for every build: the full
check takes hours. It needs a test instance (build/testinst/inst1) with the game data; it never opens a player's save.

Each chapter gets a cutscene run (its start, movies not skipped) and fight runs at autosave points (those sit right
before fights and bosses), at 4K with VSync, 1080p without, and 1080p drawn at 2x with VSync. A run fails on: a crash,
a stop on code that was never recompiled, no frames, ERROR lines, failed shaders, draws skipped for a missing shader,
frame drops, sound running at the wrong speed, many copies of whole render targets, and memory that keeps growing.
Screenshots are looked at for black or single-colour boxes and black screens ("look" findings: a person decides).
The setup's C++ tools step runs with a normal, a very long and a quoted PATH.

What it finds goes to docs/release_findings.json and .md (what was found, the cause, the fix), so it can be looked up.
"""
import argparse
import ctypes
import datetime
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import time
import uuid

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, 'build', 'release_check')
INST = os.path.join(ROOT, 'build', 'testinst', 'inst1')
SEED = os.path.join(ROOT, 'build', 'testinst', 'baseline_save')
LOCK = os.path.join(ROOT, 'build', 'locks', 'test')
FINDINGS = os.path.join(ROOT, 'docs', 'release_findings.json')
FINDINGS_MD = os.path.join(ROOT, 'docs', 'release_findings.md')
BASELINE = os.path.join(OUT, 'baseline.json')
KEEP_RUNS = 3
INI_KEPT = os.path.join(INST, 'mua3.ini.before_release_check')
MIN_FREE_GB = 10
HIDDEN = 0x08000000  # CREATE_NO_WINDOW

CONFIGS = {
    '4k-vsync': dict(width=3840, height=2160, resolution_scale=0, vsync=1, fps_target=60, fps_limit=0),
    '1080p-free': dict(width=1920, height=1080, resolution_scale=1, vsync=0, fps_target=60, fps_limit=0),
    '1080p2x-vsync': dict(width=1920, height=1080, resolution_scale=2, vsync=1, fps_target=60, fps_limit=0),
    '4k-120': dict(width=3840, height=2160, resolution_scale=0, vsync=0, fps_target=120, fps_limit=0),
}
FIGHT_CONFIGS = ['4k-vsync', '1080p-free', '1080p2x-vsync']
CUTSCENE_CONFIGS = ['4k-120', '1080p2x-vsync']  # (in turn, chapter by chapter)
COMMON_INI = dict(fullscreen=0, borderless=1, upscaler=0, anti_aliasing=1, swap_interval=0, show_fps=0,
                  show_debug_overlay=0, audio_backend=0, volume=0)

# What counts as a problem. (A cutscene's own frame rate is not judged: movies are 30 fps.)
LATE_PCT = 8.0        # % of a fight's frames shown over 20 ms after the last one
BAD_WINDOW_PCT = 15   # the same in one 5 s stretch (one long stop of the hidden test window is not a drop: the game
BAD_GAME_FPS = 54     # itself goes on), or the game's own frame rate in one
AUDIO_LOW, AUDIO_HIGH = 190, 210  # sound updates per second (200 is right)
COPIES = 8.0          # copies of whole render targets per frame
MEM_MB = 1500          # more memory at the end of a fight than at its start (it swings by 500 as areas load)
WORSE_THAN_BASELINE = 1.5
TWICE = ('frame-drops', 'stuck', 'memory-growth')  # only counts when it happens again in a second run

FIGHT = ['press Y 200|press Y 200|press Y 200', 'press R+A 300', 'stick 0 32767 900', 'press X 200|press Y 200',
         'press R+X 300', 'rstick 32767 0 500', 'press A 200|press Y 200|press X 200', 'press R+Y 300',
         'stick 23000 23000 900', 'press A 200|press Y 200', 'press R+B 300', 'stick -23000 23000 700']


def now():
    return datetime.datetime.now()


def say(text, f=[None]):
    line = now().strftime('[%H:%M:%S] ') + text
    print(line, flush=True)
    if say.file:
        with open(say.file, 'a', encoding='utf-8') as h:
            h.write(line + '\n')


say.file = None


# ---- the plan
def checkpoints():
    """{chapter: [(section, point, is_save_point)]} from the game's own table."""
    d = open(os.path.join(ROOT, 'game', 'romfs', 'DATA', 'DataSavePoint.bin'), 'rb').read()
    out = {}
    for at in range(8, len(d) - 43, 44):
        ch, sec = struct.unpack_from('<II', d, at + 4)
        point, = struct.unpack_from('<I', d, at + 0x10)
        if 1 <= ch <= 12:
            out.setdefault(ch, []).append((sec, point, bool(d[at + 0x19])))
    return out


def plan(quick=False, only=None):
    names = FIGHT_CONFIGS
    runs = []
    for ch, cps in sorted(checkpoints().items()):
        fights = [c for c in cps if not c[2]] or cps
        want = 1 if quick else 3
        # spread over the chapter: early, middle, late
        picked = [fights[min(len(fights) - 1, (2 * k + 1) * len(fights) // (2 * want))] for k in range(want)]
        picked = list(dict.fromkeys(picked))
        if not quick or ch in (1, 5, 9):
            runs.append(dict(kind='cutscene', chapter=ch, checkpoint='0:0', config=CUTSCENE_CONFIGS[(ch + 1) % 2]))
        for k, c in enumerate(picked):
            runs.append(dict(kind='fight', chapter=ch, checkpoint=f'{c[0]}:{c[1]}', config=names[(k if not quick else ch) % 3]))
    # a sound device that takes the sound at half speed must not slow the game down (#40)
    runs.append(dict(kind='slowsound', chapter=9, checkpoint='0:0', config='1080p2x-vsync'))
    for r in runs:
        r['id'] = f"c{r['chapter']:02}-{r['checkpoint'].replace(':', '.')}-{r['kind']}-{r['config']}"
    if only:
        keep = []
        for o in only.split(','):
            p = o.split(':')
            if len(p) == 5:  # exactly this one: chapter:section:point:kind:settings
                keep.append(dict(kind=p[3], chapter=int(p[0]), checkpoint=f'{p[1]}:{p[2]}', config=p[4],
                                 id=f'c{int(p[0]):02}-{p[1]}.{p[2]}-{p[3]}-{p[4]}'))
                continue
            hit = [r for r in runs if str(r['chapter']) == p[0] and (len(p) < 3 or r['checkpoint'] == f'{p[1]}:{p[2]}')]
            if not hit and len(p) == 3:  # a checkpoint the plan does not have: a fight at 4K
                hit = [dict(kind='fight', chapter=int(p[0]), checkpoint=f'{p[1]}:{p[2]}', config='4k-vsync',
                            id=f'c{int(p[0]):02}-{p[1]}.{p[2]}-fight-4k-vsync')]
            keep += hit
        runs = keep
    return runs


# ---- one game at a time, shared with the other test scripts
def left_over():
    """An earlier check that was killed: its lock goes, and inst1 gets its own settings back."""
    owner = os.path.join(LOCK, 'owner.txt')
    try:
        m = re.match(r'release check pid (\d+) ', open(owner).read())
    except OSError:
        m = None
    if m:
        h = ctypes.windll.kernel32.OpenProcess(0x1000, False, int(m[1]))
        code = ctypes.c_ulong(0)
        running = h and ctypes.windll.kernel32.GetExitCodeProcess(h, ctypes.byref(code)) and code.value == 259
        if h:
            ctypes.windll.kernel32.CloseHandle(h)
        if running:
            return
        os.remove(owner)
        os.rmdir(LOCK)
    if not os.path.exists(LOCK) and os.path.exists(INI_KEPT):
        os.replace(INI_KEPT, os.path.join(INST, 'mua3.ini'))


class TestLock:
    def __enter__(self):
        self.token = f'release check pid {os.getpid()} {uuid.uuid4()}'
        left_over()
        waited = False
        while True:
            try:
                os.mkdir(LOCK)
                break
            except FileExistsError:
                if not waited:
                    say('waiting: another test has the test lock')
                waited = True
                time.sleep(30)
        with open(os.path.join(LOCK, 'owner.txt'), 'w') as f:
            f.write(self.token)
        return self

    def __exit__(self, *a):
        owner = os.path.join(LOCK, 'owner.txt')
        try:
            if open(owner).read().strip() == self.token:
                os.remove(owner)
                os.rmdir(LOCK)
        except OSError:
            pass


def set_ini(config):
    """inst1's mua3.ini with this run's picture settings (the caller puts the old file back)."""
    want = dict(COMMON_INI, **CONFIGS[config])
    path = os.path.join(INST, 'mua3.ini')
    lines = []
    for line in open(path, encoding='utf-8-sig').read().splitlines():
        key = line.split('=')[0].strip()
        if '=' in line and key in want:
            line = f'{key}={want.pop(key)}'
        lines.append(line)
    if want:
        lines += ['[video]'] + [f'{k}={v}' for k, v in want.items()]
    with open(path, 'w', encoding='utf-8') as f:
        f.write('\n'.join(lines) + '\n')


class Game:
    STAGE = re.compile(r'open STAGE/(ST\d+)/ST\d+_\d+\.pld')

    def __init__(self, exe, chapter, checkpoint, extra=None):
        self.lines, self.pos, self.part = [], 0, b''
        self.log = os.path.join(INST, 'err.log')
        for name in ('mua3_cmd.txt', 'err.log', 'run.log'):
            p = os.path.join(INST, name)
            if os.path.exists(p):
                os.remove(p)
        shutil.rmtree(os.path.join(INST, 'debug_save'), ignore_errors=True)
        env = {k: v for k, v in os.environ.items() if not k.startswith('MUA3_')}
        # heroes near the chapter's level (the test save's are level 1 and lose every later fight at once)
        env.update(MUA3_HEADLESS='1', MUA3_DEBUG_STAGE='1', MUA3_DEBUG_HEROLEVEL=str(10 + 6 * chapter))
        env.update(extra or {})
        self.out = open(os.path.join(INST, 'run.log'), 'wb')
        self.err = open(self.log, 'wb')
        self.p = subprocess.Popen([exe, '--chapter', str(chapter), '--checkpoint', checkpoint, '--save-template', SEED],
                                  cwd=INST, env=env, stdin=subprocess.DEVNULL, stdout=self.out, stderr=self.err,
                                  creationflags=HIDDEN)
        with open(os.path.join(INST, 'pid'), 'w') as f:
            f.write(str(self.p.pid))

    def alive(self):
        return self.p.poll() is None

    def stop(self):
        if self.alive():
            self.p.kill()
        try:
            self.p.wait(20)
        except subprocess.TimeoutExpired:
            pass
        self.out.close()
        self.err.close()

    def pump(self):
        with open(self.log, 'rb') as f:
            f.seek(self.pos)
            data = f.read()
            self.pos = f.tell()
        parts = (self.part + data).split(b'\n')
        self.part = parts.pop()
        self.lines += [p.decode('utf-8', 'replace').rstrip('\r') for p in parts]

    def find(self, pattern, start=0):
        self.pump()
        for i in range(start, len(self.lines)):
            if re.search(pattern, self.lines[i]):
                return i
        return -1

    def wait(self, pattern, seconds, start=0):
        end = time.time() + seconds
        while time.time() < end:
            i = self.find(pattern, start)
            if i >= 0 or not self.alive():
                return i
            time.sleep(0.4)
        return -1

    def cmd(self, text, pause=0.5):
        path = os.path.join(INST, 'mua3_cmd.txt')
        for _ in range(30):
            try:
                with open(path, 'w') as f:
                    f.write(text.replace('|', '\n'))
                break
            except OSError:
                time.sleep(0.1)
        holds = sum(int(n) + 250 for n in re.findall(r' (\d+)(?:\||$)', text))
        time.sleep(pause + holds / 1000)

    def shot(self, folder, name):
        from PIL import Image
        bmp = os.path.join(INST, 'screenshots', 'live', f'rc_{name}.bmp')
        os.makedirs(os.path.dirname(bmp), exist_ok=True)
        if os.path.exists(bmp):
            os.remove(bmp)
        self.cmd(f'shot screenshots/live/rc_{name}.bmp', 0.3)
        for _ in range(40):
            if os.path.exists(bmp) or not self.alive():
                break
            time.sleep(0.2)
        time.sleep(0.6)
        for _ in range(5):
            try:
                with Image.open(bmp) as im:
                    small = im.convert('RGB').resize((1280, 720), Image.NEAREST)  # (no blending: flat areas stay flat)
                png = os.path.join(folder, name + '.png')
                small.save(png)
                os.remove(bmp)
                return png
            except (OSError, SyntaxError):
                time.sleep(0.5)
        return None

    def playing(self, start):
        """Stage frames are drawn (menus, movies and loading screens draw far less)."""
        self.pump()
        draws = percent = None
        for line in reversed(self.lines[start:]):
            if draws is None and (m := re.search(r'recorded stream, per submit: \d+ commands, (\d+) draws', line)):
                draws = int(m[1])
            if percent is None and (m := re.search(r'Presenting:.*\(draw (\d+)%\)', line)):
                percent = int(m[1])
            if draws is not None and percent is not None:
                break
        return (draws or 0) >= 150 or (percent or 0) >= 30


# ---- reading a run's log
def stamp(line):
    m = re.match(r'\[\s*([\d.]+)\]', line)
    return float(m[1]) if m else None


def measure(lines, start, end):
    """The numbers of one run. `start`..`end`: the part that was played (line numbers); the sound counts everywhere."""
    r = {}
    part = lines[start:end]
    win = []  # (frames, average ms, worst ms, over 20 ms)
    shot = False
    for line in part:
        shot = shot or 'command: shot' in line
        if m := re.search(r'display: (\d+) frames, avg ([\d.]+) ms, worst ([\d.]+) ms, (\d+) over 20 ms', line):
            if not shot:  # (the check's own screenshots stop the game for a moment)
                win.append((int(m[1]), float(m[2]), float(m[3]), int(m[4])))
            shot = False
    win = win[1:]  # (the first one still has loading in it)
    frames = sum(w[0] for w in win)
    if frames:
        r['fps'] = round(1000 * frames / sum(w[0] * w[1] for w in win), 1)
        r['worst_5s_fps'] = round(min(1000 / w[1] for w in win if w[1]), 1)
        r['late_pct'] = round(100 * sum(w[3] for w in win) / frames, 2)
        r['worst_ms'] = max(w[2] for w in win)
        r['worst_5s_late_pct'] = round(max(100 * w[3] / w[0] for w in win if w[0] > 100), 1) if any(w[0] > 100 for w in win) else 0
    shot, game = False, []  # the game's own frame rate, without the stretches with a screenshot in them
    for line in part:
        shot = shot or 'command: shot' in line
        if m := re.search(r'Presenting: ([\d.]+) fps', line):
            if not shot:
                game.append(float(m[1]))
            shot = False
    r['game_fps_min'] = min(game[1:], default=0)
    copies = [float(m[1]) for line in part if (m := re.search(r'copies a frame: ([\d.]+) sampled-while-bound', line))]
    waits = [float(m[1]) for line in part if (m := re.search(r'frame throttle: ([\d.]+) ms', line))]
    r['copies_max'] = max(copies, default=0.0)
    r['gpu_wait_ms'] = max(waits, default=0.0)
    mem = [(stamp(line), int(m[1])) for line in part if (m := re.search(r'memory: process (\d+) MB private', line))]
    if mem and mem[-1][0] - mem[0][0] > 90:  # its low points: it moves by hundreds of MB as areas load and unload
        t0, t1 = mem[0][0] + 30, mem[-1][0]
        third = (t1 - t0) / 3
        early = min(m for t, m in mem if t0 <= t <= t0 + third)
        late_low = min(m for t, m in mem if t >= t1 - third)
        r['mem_mb'] = late_low - early
    # sound: game updates per second, over each stretch between two reports (10 s); the boot is left out
    rate, prev = [], None
    for line in lines:
        if m := re.search(r'\] \[audren[^]]*\] (\d+) updates \(', line):
            t, n = stamp(line), int(m[1])
            if prev and t > prev[0] and prev[0] > 20:
                rate.append(round((n - prev[1]) / (t - prev[0]), 1))
            prev = (t, n)
    if rate:
        r['audio_rate_min'], r['audio_rate_max'] = min(rate), max(rate)
        r['audio_bad_s'] = sum(10 for x in rate if not AUDIO_LOW <= x <= AUDIO_HIGH)
    # draws skipped for a shader: normal for a few seconds while a shader is compiled the first time it is met (the log
    # then has Shader lines or new programs in a Hitch line), a problem when it goes on without any
    total = compiled = None
    late = 0
    for line in part:
        if re.search(r'\[Shader[:\]].*(\d+ bytes, |variant )|new programs [1-9]|compiles pending [1-9]', line):
            compiled = stamp(line)
        if m := re.search(r'skipped \d+ \[shader (\d+)', line):
            n, t = int(m[1]), stamp(line)
            if total is not None and n > total and (compiled is None or t - compiled > 15):
                late += n - total
            total = n
    r['skipped_for_shader'] = late
    r['errors'] = [re.sub(r'^\[[^]]*\]\s*', '', line)[:200] for line in lines if '[ERROR]' in line or '[FATAL' in line][:20]
    r['uncovered'] = [line[-200:] for line in lines if 'no recompiled version' in line][:3]
    r['shader_failed'] = sum(1 for line in lines if re.search(r'\([1-9]\d* failed\)|\[Shader.*failed to compile', line))
    r['movies'] = sorted({m[1] for line in lines if (m := re.search(r'open MOVIE/(\S+?)\.mp4', line))})
    return r


def look(png):
    """Flat boxes and black screens in a screenshot (1280x720): solid 16x16 blocks that make up a filled rectangle."""
    import numpy as np
    from PIL import Image
    a = np.asarray(Image.open(png).convert('RGB')).astype(np.int16)
    out = {'brightness': round(float(a.mean()), 1), 'boxes': []}
    b = a[:720, :1280].reshape(45, 16, 80, 16, 3)
    flat = (b.max(axis=(1, 3)) - b.min(axis=(1, 3))).max(axis=2) <= 1
    colour = b.mean(axis=(1, 3))
    seen = np.zeros_like(flat)
    for y in range(45):
        for x in range(80):
            if not flat[y, x] or seen[y, x]:
                continue
            stack, cells = [(y, x)], []
            seen[y, x] = True
            while stack:
                cy, cx = stack.pop()
                cells.append((cy, cx))
                for ny, nx in ((cy + 1, cx), (cy - 1, cx), (cy, cx + 1), (cy, cx - 1)):
                    if 0 <= ny < 45 and 0 <= nx < 80 and flat[ny, nx] and not seen[ny, nx] and abs(colour[ny, nx] - colour[cy, cx]).max() <= 2:
                        seen[ny, nx] = True
                        stack.append((ny, nx))
            ys, xs = [c[0] for c in cells], [c[1] for c in cells]
            h, w = max(ys) - min(ys) + 1, max(xs) - min(xs) + 1
            # a filled rectangle that does not touch the picture's edge (letterbox bars, skies and night do)
            if min(h, w) >= 3 and len(cells) >= 0.9 * h * w and min(ys) > 0 and min(xs) > 0 and max(ys) < 44 and max(xs) < 79:
                out['boxes'].append(dict(x=min(xs) * 16, y=min(ys) * 16, w=w * 16, h=h * 16,
                                         rgb=[int(v) for v in colour[y, x]]))
    return out


# ---- what is wrong with a run
def judge(run, r, base):
    """[(check, level, text)]: level 'fail' or 'look'."""
    f = []
    if r.get('crash'):
        f.append(('crash', 'fail', r['crash']))
    if r.get('stuck'):
        f.append(('stuck', 'fail', r['stuck']))
    if r.get('uncovered'):
        f.append(('uncovered-code', 'fail', r['uncovered'][0]))
    if r.get('shader_failed'):
        f.append(('shader-failed', 'fail', f"{r['shader_failed']} shader failures in the log"))
    if r.get('skipped_for_shader', 0) > 0:
        f.append(('draws-skipped', 'fail', f"{r['skipped_for_shader']} draws skipped for a missing shader"))
    if r.get('errors'):
        f.append(('error-lines', 'fail', f"{len(r['errors'])} ERROR lines, first: {r['errors'][0]}"))
    if r.get('audio_bad_s', 0) >= 20:
        f.append(('audio-speed', 'fail', f"sound updates at {r['audio_rate_min']}-{r['audio_rate_max']} a second for "
                                         f"{r['audio_bad_s']} s (200 is right): slow motion in cutscenes, broken-up sound"))
    if run['kind'] == 'fight' and 'fps' in r:
        if r['late_pct'] > LATE_PCT or r['worst_5s_late_pct'] > BAD_WINDOW_PCT or 0 < r['game_fps_min'] < BAD_GAME_FPS:
            f.append(('frame-drops', 'fail', f"{r['fps']} fps on average, {r['worst_5s_fps']} in the worst 5 s, "
                                             f"{r['late_pct']} % of frames over 20 ms ({r['worst_5s_late_pct']} % in the worst 5 s), "
                                             f"the game itself at least {r['game_fps_min']} fps"))
        if r.get('mem_mb', 0) > MEM_MB:
            f.append(('memory-growth', 'fail', f"memory grew by {r['mem_mb']} MB in the fight"))
    if r.get('copies_max', 0) >= COPIES:
        f.append(('target-copies', 'fail', f"up to {r['copies_max']} copies of whole render targets a frame "
                                           f"(GPU wait up to {r['gpu_wait_ms']} ms): drops on weaker cards and at 4K"))
    for name, s in r.get('shots', {}).items():
        if s['brightness'] < 4 and run['kind'] == 'fight':
            f.append(('black-screen', 'look', f'{name}.png is almost black'))
        if s['boxes']:
            b = max(s['boxes'], key=lambda b: b['w'] * b['h'])
            f.append(('flat-boxes', 'look', f"{name}.png: {len(s['boxes'])} single-colour boxes, the largest {b['w']}x{b['h']} at "
                                            f"{b['x']},{b['y']} colour {b['rgb']}"))
    if base:  # slower than the accepted run of the same checkpoint, though still inside the limits
        for key, floor, text in (('copies_max', 3, 'render target copies'), ('gpu_wait_ms', 2, 'GPU wait')):
            if r.get(key, 0) > max(floor, WORSE_THAN_BASELINE * base.get(key, 0)) and not any(x[0] == 'target-copies' for x in f):
                f.append((f'worse-{key}', 'look', f'{text}: {r[key]}, was {base.get(key, 0)} in the baseline'))
    return f


# ---- playing
def play(run, exe, folder, seconds):
    os.makedirs(folder, exist_ok=True)
    r = {'shots': {}}
    crashes = os.path.join(INST, 'crashes')
    before = set(os.listdir(crashes)) if os.path.isdir(crashes) else set()
    set_ini(run['config'])
    g = Game(exe, run['chapter'], run['checkpoint'], dict(MUA3_TEST_AUDIO_RATE='0.5') if run['kind'] == 'slowsound' else None)
    start = end = 0
    try:
        if g.wait('99_game_start_logo_anime', 300) < 0:
            r['stuck'] = 'the title screen did not come up in 5 minutes'
            return r
        time.sleep(12)
        chapter = f"open SCENARIO/ChapterSCDATA/CHAPTER_{run['chapter']:03}"
        at = -1
        for _ in range(10):  # the title menu, CONTINUE first
            g.cmd('press PLUS 300', 3.2)
            g.cmd('press A 300')
            at = g.wait(chapter, 8)
            if at >= 0 or not g.alive():
                break
        if at < 0:
            r['stuck'] = 'CONTINUE did not load the chapter'
            return r
        if run['kind'] != 'fight':
            # movies play to their end: wait until a stage has been drawn for a while (at most 12 minutes)
            t0, steady, presses = time.time(), None, 0
            while time.time() - t0 < 720 and g.alive():
                if g.playing(at) and g.find(Game.STAGE.pattern, at) >= 0:
                    steady = steady or time.time()
                    if time.time() - steady > 45:
                        break
                else:
                    steady = None
                    if time.time() - t0 > 60 * (presses + 1) and not any('open MOVIE/' in x for x in g.lines[at:]):
                        g.cmd('press A 300')  # (a dialogue waits for a button; a movie ignores A)
                        presses += 1
                time.sleep(2)
            if steady is None and g.alive():
                r['stuck'] = 'no gameplay 12 minutes after the chapter started'
            start = at
            if png := g.shot(folder, 'after'):
                r['shots']['after'] = look(png)
        else:
            t0, skips = time.time(), 0
            while time.time() - t0 < 240 and g.alive() and not g.playing(at):
                if time.time() - t0 > 25 * (skips + 1) and skips < 4:
                    g.cmd('press PLUS 300', 3)  # skip a movie: PLUS, then X
                    g.cmd('press X 300')
                    skips += 1
                time.sleep(1)
            if not g.playing(at) and g.alive():
                r['stuck'] = 'no gameplay 4 minutes after the chapter loaded'
                if png := g.shot(folder, 'stuck'):
                    r['shots']['stuck'] = look(png)
            elif g.alive():
                g.cmd('press B 300', 3)
                start = len(g.lines)
                t0, k, shots, quiet, last = time.time(), 0, 0, time.time(), 0
                while time.time() - t0 < seconds and g.alive():
                    g.cmd(FIGHT[k % len(FIGHT)], 0.4)
                    k += 1
                    g.pump()
                    n = sum('Presenting:' in x for x in g.lines[start:])
                    if n > last:
                        last, quiet = n, time.time()
                    elif time.time() - quiet > 40:
                        r['stuck'] = 'no new frames for 40 s'
                        break
                    if (time.time() - t0) > seconds * (shots + 1) / 5 and shots < 4:  # (a shot hitches a frame: not more)
                        shots += 1
                        if png := g.shot(folder, f'fight{shots}'):
                            r['shots'][f'fight{shots}'] = look(png)
                            if r['shots'][f'fight{shots}']['brightness'] < 4:  # a fade (RETRY after a game over)? look again
                                time.sleep(5)
                                if png := g.shot(folder, f'fight{shots}'):
                                    r['shots'][f'fight{shots}'] = look(png)
        g.pump()
        end = len(g.lines)
        if not g.alive():
            r['crash'] = f'the game closed by itself (exit code {g.p.returncode & 0xffffffff:#x})'
    finally:
        g.stop()
        g.pump()
        new = sorted(set(os.listdir(crashes)) - before) if os.path.isdir(crashes) else []
        for name in new:
            if name.endswith('.txt'):
                shutil.copy(os.path.join(crashes, name), folder)
        shutil.copy(g.log, os.path.join(folder, 'log.txt'))
        if m := next((Game.STAGE.search(x) for x in reversed(g.lines) if Game.STAGE.search(x)), None):
            r['stage'] = m[1]
        r['version'] = next((x.split('MUA3 Native ')[1].strip() for x in g.lines[:5] if 'MUA3 Native ' in x), '')
        r.update(measure(g.lines, start, end or len(g.lines)))
    return r


def setup_checks(setup, folder):
    """The setup's C++ tools step, with the PATHs players have had (#41)."""
    out = []
    path = os.environ['PATH']
    long = path
    while len(long) < 7600:
        long += r';C:\some program\with a folder'
    for name, p in (('normal PATH', path), (f'long PATH ({len(long)} characters)', long),
                    ('PATH with quotes', path + ';"C:\\Program Files (x86)\\x"')):
        env = {k: v for k, v in os.environ.items() if not k.startswith('MUA3_')}
        env.update(PATH=p, MUA3_HEADLESS='1', MUA3_SETUP_SANDBOX=os.path.join(folder, 'setup_sandbox'))
        try:
            x = subprocess.run([setup, '--check-tools'], env=env, cwd=folder, capture_output=True, timeout=120, creationflags=HIDDEN)
            text = x.stdout.decode('utf-8', 'replace').strip()
            ok = x.returncode == 0 and text.startswith('ok')
        except subprocess.TimeoutExpired:
            ok, text = False, 'no answer in 2 minutes (a setup without --check-tools?)'
        out.append(dict(name=name, ok=ok, text=text[-400:]))
        say(f"setup, {name}: {'ok' if ok else 'FAILED'} {text[:120]}")
    shutil.rmtree(os.path.join(folder, 'setup_sandbox'), ignore_errors=True)
    return out


# ---- the findings file
def load_findings():
    if os.path.exists(FINDINGS):
        return json.load(open(FINDINGS, encoding='utf-8'))
    return []


def save_findings(items):
    with open(FINDINGS, 'w', encoding='utf-8', newline='\n') as f:
        json.dump(items, f, indent=1, ensure_ascii=False)
        f.write('\n')
    t = ['# Problems found, and how they were fixed', '',
         'Written by `scripts/release_check.py` from `release_findings.json`: don\'t edit this file by hand. The automatic',
         'check adds what it finds; `release_check.py fixed` and `add` record causes, fixes and what players reported.', '']
    for title, states in (('Open', ('open',)), ('Needs a look (a person decides if it is a problem)', ('look',)),
                          ('Fixed', ('fixed',)), ('Not a problem', ('dismissed',))):
        part = [x for x in items if x['state'] in states]
        t += [f'## {title}', '']
        if not part:
            t += ['Nothing.', '']
        for x in reversed(part):
            t.append(f"### {x['id']}: {x['title']}")
            t.append('')
            t.append(f"- **Found:** {x['found']} by {x['by']}" + (f", in {x['version']}" if x.get('version') else ''))
            if x.get('issue'):
                t.append(f"- **Issue:** [{x['issue']}](https://github.com/KaikoClanworth1/mua3-native/issues/{x['issue'].lstrip('#')})")
            if x.get('detail'):
                t.append(f"- **What:** {x['detail']}")
            if x.get('where'):
                t.append(f"- **Where:** {', '.join(x['where'])}")
            t.append(f"- **Cause:** {x.get('cause') or 'not known yet'}")
            t.append(f"- **Fix:** {x.get('fix') or 'none yet'}" + (f" ({x['commit']})" if x.get('commit') else '') +
                     (f", released in {x['fixed_in']}" if x.get('fixed_in') else ', not released yet' if x['state'] == 'fixed' else ''))
            if x.get('last_seen') and x['last_seen'] != x['found']:
                t.append(f"- **Last seen:** {x['last_seen']}")
            if x.get('note'):
                t.append(f"- **Note:** {x['note']}")
            t.append('')
    with open(FINDINGS_MD, 'w', encoding='utf-8', newline='\n') as f:
        f.write('\n'.join(t).rstrip() + '\n')


def next_id(items):
    return f"F{max([int(x['id'][1:]) for x in items], default=0) + 1:03}"


def record(found, ran, version):
    """Puts this run's findings in the file: one entry per check, with every place it happened."""
    items = load_findings()
    today = now().strftime('%Y-%m-%d')
    by_check = {}
    for check, level, text, where in found:
        by_check.setdefault(check, []).append((level, text, where))
    changes = []
    for check, hits in by_check.items():
        places = [h[2] for h in hits]
        known = next((x for x in items if x.get('check') == check and x['state'] in ('open', 'look')), None)
        if known:
            known['last_seen'] = today
            known['where'] = sorted(set(known.get('where', [])) - set(ran) | set(places))
            known['detail'] = f'{hits[0][1]} ({hits[0][2]})'
            changes.append(f"{known['id']} {check}: seen again")
            continue
        back = next((x for x in reversed(items) if x.get('check') == check and x['state'] == 'fixed'), None)
        x = dict(id=next_id(items), check=check, title=f"{check.replace('-', ' ')} in {len(places)} of {len(ran)} runs",
                 state='open' if hits[0][0] == 'fail' else 'look', found=today, by='the automatic check', version=version,
                 detail=f'{hits[0][1]} ({hits[0][2]})', where=sorted(set(places)))
        if back:
            x['note'] = f"{back['id']} was the same kind of problem and is marked fixed: look there first"
        items.append(x)
        changes.append(f"{x['id']} {check}: new")
    for x in items:  # an open one whose every place ran again without it
        if x['state'] in ('open', 'look') and x.get('check') and x['check'] not in by_check and x.get('where') and set(x['where']) <= set(ran):
            x['note'] = f'not seen on {today} ({version}) in the same places: check, then mark it fixed'
            changes.append(f"{x['id']} {x['check']}: not seen this time")
    save_findings(items)
    return changes


# ---- a whole run
def newest(pattern_dirs, name):
    c = [os.path.join(d, name) for d in pattern_dirs if os.path.exists(os.path.join(d, name))]
    return max(c, key=os.path.getmtime) if c else None


def report(folder, state):
    t = [f"# Release check {state['name']}: {'PASS' if not state['failed'] else 'PROBLEMS FOUND'}", '',
         f"- Game: {state['version']} ({state['exe']})", f"- Runs: {len(state['runs'])} of {state['planned']}, {state['minutes']} minutes", '']
    if state['stopped']:
        t += [f"**Stopped early:** {state['stopped']}", '']
    t += ['## Setup', '', '| Check | Result |', '|---|---|']
    t += [f"| {s['name']} | {'ok' if s['ok'] else 'FAILED: ' + s['text'].splitlines()[0] if s['text'] else 'FAILED'} |" for s in state['setup']]
    t += ['', '## Problems', '']
    bad = [(r, f) for r in state['runs'] for f in r['findings']]
    t += [f"- **{f[0]}** ({f[1]}) `{r['id']}`: {f[2]}" for r, f in sorted(bad, key=lambda x: x[1][1])] or ['None.']
    t += ['', '## Every run', '', '| Run | Stage | fps | worst 5 s | late % | copies | GPU wait | sound /s | result |', '|---|---|---|---|---|---|---|---|---|']
    for r in state['runs']:
        m = r['measured']
        t.append(f"| {r['id']} | {m.get('stage', '')} | {m.get('fps', '')} | {m.get('worst_5s_fps', '')} | {m.get('late_pct', '')} | "
                 f"{m.get('copies_max', '')} | {m.get('gpu_wait_ms', '')} | {m.get('audio_rate_min', '')}-{m.get('audio_rate_max', '')} | "
                 f"{'ok' if not r['findings'] else ', '.join(sorted({f[0] for f in r['findings']}))} |")
    with open(os.path.join(folder, 'report.md'), 'w', encoding='utf-8') as f:
        f.write('\n'.join(t) + '\n')
    with open(os.path.join(folder, 'result.json'), 'w', encoding='utf-8') as f:
        json.dump(state, f, indent=1)


def cmd_run(a):
    os.makedirs(OUT, exist_ok=True)
    ctypes.windll.kernel32.SetProcessAffinityMask(ctypes.c_void_p(-1), ctypes.c_size_t(0xFF00))  # (the game inherits it: CPUs 8-15)
    exes = os.path.join(ROOT, 'build', 'autotest', 'exe')
    exe = a.exe or newest([os.path.join(ROOT, 'build', 'bin', 'RelWithDebInfo')] + [os.path.join(exes, d) for d in os.listdir(exes)], 'mua3.exe')
    setup = a.setup or os.path.join(ROOT, 'build', 'bin', 'RelWithDebInfo', 'MUA3Setup.exe')
    runs = plan(a.quick, a.only)
    name = now().strftime('%Y-%m-%d_%H%M') + ('_quick' if a.quick else '')
    folder = os.path.join(OUT, name)
    os.makedirs(folder)
    say.file = os.path.join(folder, 'progress.log')
    say(f'release check {name}: {len(runs)} runs, {exe}')
    base = json.load(open(BASELINE)) if os.path.exists(BASELINE) else {}
    state = dict(name=name, exe=exe, version='', planned=len(runs), runs=[], setup=[], failed=False, stopped='', minutes=0)
    t0 = time.time()
    ini = os.path.join(INST, 'mua3.ini')
    found = []
    if not a.no_setup:
        state['setup'] = setup_checks(setup, folder)
        found += [('setup-tools', 'fail', f"{s['name']}: {s['text']}", 'setup') for s in state['setup'] if not s['ok']]
    with TestLock():
        shutil.copy2(ini, INI_KEPT)
        bindir = os.path.join(INST, 'bin')
        try:
            for f in ('mua3.exe', 'mua3.pdb', 'mua3_dlss.dll', 'nvngx_dlss.dll'):
                src = os.path.join(os.path.dirname(exe), f)
                if os.path.exists(src):
                    shutil.copy2(src, os.path.join(bindir, f))
            for i, run in enumerate(runs):
                if shutil.disk_usage(ROOT).free < MIN_FREE_GB << 30:
                    state['stopped'] = f'less than {MIN_FREE_GB} GB free on the drive'
                    break
                r, f = {}, []
                for attempt in range(2):  # (TWICE)
                    again = play(run, os.path.join(bindir, 'mua3.exe'), os.path.join(folder, run['id']), a.seconds)
                    g = judge(run, again, base.get(run['id']))
                    if attempt and not any(x[0] in TWICE for x in g):
                        say(f"{run['id']}: not the second time")
                        again['first_try'] = [x[2] for x in f if x[0] in TWICE]
                        g += [x for x in f if x[0] not in [y[0] for y in g] + list(TWICE)]
                    r, f = again, g
                    if not any(x[0] in TWICE for x in f):
                        break
                    if attempt == 0:
                        say(f"{run['id']}: {next(x[2] for x in f if x[0] in TWICE)}; once more")
                state['version'] = state['version'] or r.get('version', '')
                found += [(x[0], x[1], x[2], run['id']) for x in f]
                state['runs'].append(dict(run, measured=r, findings=f))
                state['failed'] = any(x[1] == 'fail' for x in found)
                state['minutes'] = round((time.time() - t0) / 60)
                report(folder, state)  # (after every run: a stopped check still has its results)
                say(f"{i + 1}/{len(runs)} {run['id']} {r.get('stage', '')}: " + ('ok' if not f else '; '.join(f'{x[0]}: {x[2]}' for x in f))[:300])
        except KeyboardInterrupt:
            state['stopped'] = 'stopped by hand'
        finally:
            os.replace(INI_KEPT, ini)
    state['failed'] = any(x[1] == 'fail' for x in found)
    state['minutes'] = round((time.time() - t0) / 60)
    report(folder, state)
    if not a.no_record:
        ran = [r['id'] for r in state['runs']] + (['setup'] if state['setup'] else [])
        for c in record(found, ran, state['version']):
            say('findings: ' + c)
    # old runs: only the newest few keep their pictures and logs
    old = sorted(d for d in os.listdir(OUT) if os.path.isdir(os.path.join(OUT, d)))[:-KEEP_RUNS]
    for d in old:
        for sub in os.listdir(os.path.join(OUT, d)):
            if os.path.isdir(os.path.join(OUT, d, sub)):
                shutil.rmtree(os.path.join(OUT, d, sub), ignore_errors=True)
    say(f"done in {state['minutes']} minutes: {'PASS' if not state['failed'] else 'PROBLEMS FOUND'}, {os.path.join(folder, 'report.md')}")
    return 1 if state['failed'] or state['stopped'] else 0


def cmd_accept(a):
    s = json.load(open(os.path.join(a.folder, 'result.json'), encoding='utf-8'))
    base = json.load(open(BASELINE)) if os.path.exists(BASELINE) else {}
    for r in s['runs']:
        if not any(f[1] == 'fail' for f in r['findings']):
            base[r['id']] = {k: r['measured'].get(k, 0) for k in ('copies_max', 'gpu_wait_ms', 'fps', 'late_pct')}
    json.dump(base, open(BASELINE, 'w'), indent=1)
    print(f'baseline: {len(base)} runs')


def cmd_fixed(a):
    items = load_findings()
    x = next((x for x in items if x['id'] == a.id), None)
    if not x:
        sys.exit(f'no {a.id}')
    x.update(state='dismissed' if a.not_a_problem else 'fixed', cause=a.cause, fix=a.fix)
    for key, v in (('commit', a.commit), ('fixed_in', a.version)):
        if v:
            x[key] = v
    x.pop('note', None)
    save_findings(items)


def cmd_add(a):
    items = load_findings()
    x = dict(id=next_id(items), title=a.title, state='fixed' if a.fix else 'open', found=a.found or now().strftime('%Y-%m-%d'), by=a.by)
    for key, v in (('check', a.check), ('issue', a.issue), ('detail', a.detail), ('cause', a.cause), ('fix', a.fix), ('commit', a.commit),
                   ('fixed_in', a.version)):
        if v:
            x[key] = v
    items.append(x)
    save_findings(items)
    print(x['id'])


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    s = p.add_subparsers(dest='op', required=True)
    for name in ('run', 'plan'):
        q = s.add_parser(name)
        q.add_argument('--quick', action='store_true', help='one fight per chapter and three cutscenes')
        q.add_argument('--only', help='chapters or checkpoints, with commas: 9 or 2:0:1 or 9:0:0:cutscene:4k-120')
        q.add_argument('--seconds', type=int, default=120, help='how long each fight is played')
    q = s.choices['run']
    q.add_argument('--exe')
    q.add_argument('--setup')
    q.add_argument('--no-setup', action='store_true')
    q.add_argument('--no-record', action='store_true', help="don't write to the findings file")
    q = s.add_parser('accept')
    q.add_argument('folder')
    q = s.add_parser('fixed')
    q.add_argument('id')
    q.add_argument('--cause', required=True)
    q.add_argument('--fix', required=True)
    q.add_argument('--not-a-problem', action='store_true')
    q.add_argument('--commit')
    q.add_argument('--version')
    q = s.add_parser('add')
    q.add_argument('--title', required=True)
    for k in ('issue', 'check', 'detail', 'cause', 'fix', 'commit', 'version', 'found'):
        q.add_argument('--' + k)
    q.add_argument('--by', default='a player')
    s.add_parser('log')
    a = p.parse_args()
    if a.op == 'run':
        return cmd_run(a)
    if a.op == 'plan':
        runs = plan(a.quick, a.only)
        for r in runs:
            print(r['id'])
        fights = sum(r['kind'] == 'fight' for r in runs)
        print(f'{len(runs)} runs, about {round((fights * (a.seconds + 110) + (len(runs) - fights) * 300) / 60)} minutes')
        return 0
    return {'accept': cmd_accept, 'fixed': cmd_fixed, 'add': cmd_add, 'log': lambda a: save_findings(load_findings())}[a.op](a) or 0


if __name__ == '__main__':
    sys.exit(main())
