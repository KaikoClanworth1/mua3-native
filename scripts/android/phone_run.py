"""One measured fight on the phone: teleports to a checkpoint, plays by itself, records what the phone did.

    python scripts/android/phone_run.py --chapter 2 --checkpoint 1:5 [--warm 600] [--measure 120] [--name tag]
                                        [--env MUA3_X=1 ...] [--keep-cache]

How it runs (docs/stage_sweep.md has the PC side of the same start):
- the game starts through the launcher with MUA3_CHAPTER / MUA3_CHECKPOINT as intent extras and plays from its own
  debug_save (copied fresh from the PC's baseline test save each run); the player's save folder is never opened;
- the title screen's CONTINUE and the fight are played by the game's own command script (src/android/commands.cpp), so
  nothing runs on the phone beside the game except one small sample every 10 s;
- the result is the log's "Presenting" lines of the measured part, the Vulkan renderer's per-frame lines, and samples of
  GPU load and clock, temperatures, thermal status and per-thread CPU time.

Results: build/android/perf/<name>/ (log.txt, samples.json, result.json, shots) and one line in
build/android/perf/results.jsonl. Phone rules: only this app and its files; the game is muted; the run waits when
Android reports severe heat and stops under 25 % battery without a charger.
"""
import argparse
import json
import os
import re
import statistics
import subprocess
import sys
import threading
import time

ADB = r'D:\Android\sdk\platform-tools\adb.exe'
PKG = 'io.github.kaikoclanworth1.mua3'
FILES = f'/sdcard/Android/data/{PKG}/files'
REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))
MAIN = REPO.split(os.sep + '.claude' + os.sep)[0]
TEMPLATE = os.path.join(MAIN, 'build', 'testinst', 'baseline_save')
OUT = os.path.join(REPO, 'build', 'android', 'perf')
NO_WINDOW = 0x08000000


def adb(*args, timeout=60, data=None):
    try:
        r = subprocess.run([ADB, *args], capture_output=True, timeout=timeout, input=data, creationflags=NO_WINDOW)
        return r.stdout.decode('utf-8', 'replace')
    except subprocess.TimeoutExpired:
        return ''


def sh(cmd, timeout=60):
    return adb('shell', cmd, timeout=timeout)


def as_app(cmd, timeout=60):
    """Runs as the app's own user: files made this way are seen by the game at once."""
    return adb('shell', f"run-as {PKG} sh -c '{cmd}'", timeout=timeout)


def say(text):
    print(time.strftime('[%H:%M:%S] ') + text, flush=True)


def connected():
    return '\tdevice' in adb('devices')


def phone_state():
    out = sh("dumpsys thermalservice | grep -m1 'Thermal Status'; dumpsys thermalservice | sed -n '/Current temperatures from HAL/,/Current cooling/p' | grep -m1 'mName=SKIN,'; dumpsys battery | grep -E '^  (level|status|AC powered|USB powered|Wireless powered):'")
    st = {'thermal': -1, 'battery': -1, 'charging': False}
    if m := re.search(r'Thermal Status: (\d+)', out):
        st['thermal'] = int(m[1])
    if m := re.search(r'level: (\d+)', out):
        st['battery'] = int(m[1])
    st['charging'] = 'powered: true' in out
    if m := re.search(r'mValue=([\d.]+)', out):
        st['skin'] = float(m[1])
    return st


def wait_until_fit(max_thermal=1, minutes=40, max_skin=99.0):
    """Cool enough to start a run (and enough battery)."""
    t0 = time.time()
    while True:
        st = phone_state()
        if 0 <= st['battery'] < 25 and not st['charging']:
            say(f"battery {st['battery']} % and no charger: stopping")
            sys.exit(3)
        if (st['thermal'] <= max_thermal and st.get('skin', 0) <= max_skin) or time.time() - t0 > minutes * 60:
            return st
        say(f"thermal status {st['thermal']}, skin {st.get('skin')} C: cooling")
        time.sleep(60)


class Game:
    def __init__(self):
        self.lines = []
        self.bytes = 0

    def pid(self):
        return sh(f'pidof {PKG}:game').strip()

    def pump(self):
        """Reads what the log gained."""
        out = adb('exec-out', f'tail -c +{self.bytes + 1} {FILES}/mua3.log', timeout=60)
        if out:
            self.bytes += len(out.encode('utf-8', 'replace'))
            self.lines += out.splitlines()

    def find(self, pattern, start=0):
        rx = re.compile(pattern)
        for i in range(start, len(self.lines)):
            if rx.search(self.lines[i]):
                return i
        return -1

    def wait(self, pattern, seconds, start=0):
        t0 = time.time()
        while time.time() - t0 < seconds:
            self.pump()
            at = self.find(pattern, start)
            if at >= 0:
                return at
            if not self.pid():
                return -1
            time.sleep(1.5)
        return -1

    def cmd(self, text, pause=0.5):
        body = text.replace('|', '\n') + '\n'
        adb('shell', f"run-as {PKG} sh -c 'cat > {FILES}/mua3_cmd.tmp && mv {FILES}/mua3_cmd.tmp {FILES}/mua3_cmd.txt'",
            data=body.encode())
        holds = sum(int(n) + 250 for n in re.findall(r'(?:press|stick) \S+(?: -?\d+)? (\d+)', text))
        time.sleep(pause + holds / 1000)

    def playing(self, start):
        """Stage frames are drawn (menus, movies and loading screens draw far less)."""
        self.pump()
        for line in reversed(self.lines[start:]):
            if m := re.search(r'recorded stream, per submit: \d+ commands, (\d+) draws', line):
                return int(m[1]) >= 150
        return False


def stamp(line):
    m = re.match(r'\[\s*([\d.]+)\]', line)
    return float(m[1]) if m else None


def thread_cpu(pid):
    """{tid: (name, ticks)} of the game's threads."""
    out = as_app(f'cat /proc/{pid}/task/*/stat 2>/dev/null', timeout=20)
    r = {}
    for line in out.splitlines():
        m = re.match(r'(\d+) \((.*)\) \S (.*)', line)
        if m:
            f = m[3].split()
            r[m[1]] = (m[2], int(f[10]) + int(f[11]), int(f[35]))  # utime + stime, the core it last ran on
    return r


def sample(pid):
    out = sh("cat /sys/class/kgsl/kgsl-3d0/gpu_busy_percentage /sys/class/kgsl/kgsl-3d0/clock_mhz; "
             "dumpsys thermalservice | grep -m1 'Thermal Status'; dumpsys thermalservice | sed -n '/Current temperatures from HAL/,/Current cooling/p' | grep -E 'mName=(SKIN|AP|BAT),'; "
             "dumpsys battery | grep -E '^  (current now|voltage|status|AC powered|USB powered|Wireless powered):'", timeout=20)
    s = {'t': time.time()}
    if m := re.search(r'(\d+) %', out):
        s['gpu_busy'] = int(m[1])
    if m := re.search(r'^(\d+)\s*$', out, re.M):
        s['gpu_mhz'] = int(m[1])
    if m := re.search(r'Thermal Status: (\d+)', out):
        s['thermal'] = int(m[1])
    for name, value in re.findall(r'mValue=([\d.]+).*?mName=(\w+)', out):
        s.setdefault('temp_' + value.lower(), float(name))
    if m := re.search(r'current now: (-?\d+)', out):
        s['battery_ma'] = int(m[1]) / 1000.0  # (this phone reports microamps; near 0 while a charger feeds it)
    if m := re.search(r'voltage: (\d+)', out):
        s['battery_mv'] = int(m[1])
    s['charger'] = 'powered: true' in out
    s['threads'] = thread_cpu(pid)
    return s


def measure(lines, samples, t_start, t_end):
    r = {}
    fps, p50, p99, worst, late, busy, draw = [], [], [], [], [], [], []
    gpu_thread, last_gpu_line = [], None
    draws, skipped = 999, 0  # only the fight counts: a game-over fade or a menu draws far less and runs fast
    for line in lines:
        if m := re.search(r'recorded stream, per submit: \d+ commands, (\d+) draws', line):
            draws = int(m[1])
        t = stamp(line)
        if t is None or t < t_start or t > t_end:
            continue
        if draws < 150:
            skipped += 'Presenting: ' in line
            continue
        if m := re.search(r'Presenting: ([\d.]+) fps.*gpu busy (\d+)% \(draw (\d+)%\).*p50 ([\d.]+) p99 ([\d.]+) max ([\d.]+)(?: late ([\d.]+)%)?', line):
            fps.append(float(m[1])), busy.append(int(m[2])), draw.append(int(m[3]))
            p50.append(float(m[4])), p99.append(float(m[5])), worst.append(float(m[6]))
            if m[7]:
                late.append(float(m[7]))
        if m := re.search(r'GPU thread per frame: draws ([\d.]+) ms, dispatches ([\d.]+) ms, present ([\d.]+) ms', line):
            gpu_thread.append((float(m[1]), float(m[2]), float(m[3])))
            last_gpu_line = line
    if not fps:
        return {'error': 'no frames in the measured part'}
    r['seconds'] = round(t_end - t_start)
    r['fight_pct'] = round(100.0 * len(fps) / (len(fps) + skipped))
    r['fps_avg'] = round(statistics.mean(fps), 1)
    r['fps_worst_5s'] = min(fps)
    r['fps_last_min'] = round(statistics.mean(fps[-12:]), 1)  # (a line every 5 s) 60 has to hold on a warm phone
    r['ms_p50'] = round(statistics.median(p50), 2)
    r['ms_p99'] = round(statistics.median(p99), 2)
    r['ms_p99_worst'] = max(p99)
    r['ms_max'] = max(worst)
    r['late_pct'] = round(statistics.mean(late), 2) if late else None
    r['gpu_thread_busy_pct'] = round(statistics.mean(busy))
    if gpu_thread:
        r['gpu_thread_ms'] = {k: round(statistics.mean(x[i] for x in gpu_thread), 2) for i, k in enumerate(('draws', 'dispatches', 'present'))}
    ss = [s for s in samples if s.get('in_measure')]
    if ss:
        r['charger'] = any(s.get('charger') for s in ss)
        if not r['charger'] and all('battery_ma' in s and 'battery_mv' in s for s in ss):
            r['watts'] = round(statistics.mean(abs(s['battery_ma']) * s['battery_mv'] / 1e6 for s in ss), 2)
        r['skin_end'] = ss[-1].get('temp_skin')
        r['gpu_mhz_end'] = ss[-1].get('gpu_mhz')
        for key in ('gpu_busy', 'gpu_mhz', 'thermal', 'temp_skin', 'temp_ap', 'temp_bat'):
            v = [s[key] for s in ss if key in s]
            if v:
                r[key] = round(statistics.mean(v), 1) if key != 'thermal' else max(v)
        # per-thread CPU: ticks between the first and the last sample (100 ticks a second), as ms a frame
        a, b = ss[0], ss[-1]
        secs = b['t'] - a['t']
        if secs > 5:
            frames = r['fps_avg'] * secs
            use = []
            for tid, v in b['threads'].items():
                name, ticks = v[0], v[1]
                if tid in a['threads']:
                    d = ticks - a['threads'][tid][1]
                    if d > 0:
                        use.append((d * 10.0 / frames, name, tid, round(100.0 * d / (secs * 100))))
            use.sort(reverse=True)
            # which cores the busiest threads were seen on (one look every 10 s; cores 6-7 are the two fastest here)
            seen = {}
            for smp in ss:
                for tid, v in smp['threads'].items():
                    seen.setdefault(tid, []).append(v[2])
            r['cores_seen'] = {f'{n} {t}': ''.join(str(c) for c in seen.get(t, [])) for _, n, t, _ in use[:6]}
            r['cpu_ms_per_frame'] = [{'thread': n, 'tid': t, 'ms': round(ms, 2), 'pct_of_core': pct} for ms, n, t, pct in use[:12]]
            r['cpu_ms_per_frame_all'] = round(sum(u[0] for u in use), 2)
            r['cpu_cores_busy'] = round(sum(u[3] for u in use) / 100.0, 2)  # all the game's threads together, in cores
    if last_gpu_line:
        r['gpu_line'] = last_gpu_line[last_gpu_line.find('GPU thread per frame'):][:200]
    return r


def record(folder, seconds, result):
    """A screen recording of the game (it fills the screen), as frames: what the player saw, frame after frame."""
    displays = re.findall(r'Display (\d+) ', sh('dumpsys SurfaceFlinger --display-id'))
    state = sh('dumpsys device_state | grep -m1 mCommittedState')
    display = displays[-1 if 'CLOSED' in state else 0] if displays else None
    rec = '/data/local/tmp/mua3rec.mp4'
    sh(f"screenrecord --time-limit {seconds} --bit-rate 20000000 {'--display-id ' + display if display else ''} {rec}", timeout=seconds + 30)
    mp4 = os.path.join(folder, 'rec.mp4')
    adb('pull', rec, mp4)
    sh(f'rm -f {rec}')
    frames = os.path.join(folder, 'frames')
    os.makedirs(frames, exist_ok=True)
    for f in os.listdir(frames):
        os.remove(os.path.join(frames, f))
    # every frame the recording holds, unchanged ones too (mpdecimate would hide a steady picture), half size
    subprocess.run(['ffmpeg', '-loglevel', 'error', '-y', '-i', mp4, '-vsync', '0', '-vf', 'scale=iw/2:-1', os.path.join(frames, 'f%04d.png')],
                   creationflags=NO_WINDOW)
    from PIL import Image
    reds = []
    for f in sorted(os.listdir(frames)):
        with Image.open(os.path.join(frames, f)) as im:
            small = im.convert('RGB').resize((315, 135))
            px = small.tobytes()
            # strongly red pixels: the played hero's ground ring (and red effects)
            reds.append(sum(1 for i in range(0, len(px), 3) if px[i] > 170 and px[i + 1] < 70 and px[i + 2] < 80))
    result['record_frames'] = len(reds)
    result['record_red'] = reds


def run(a):
    name = a.name or f"ch{a.chapter}_{a.checkpoint.replace(':', '-')}"
    folder = os.path.join(OUT, name)
    os.makedirs(folder, exist_ok=True)
    if not connected():
        say('the phone is not connected over adb')
        return 2
    st = wait_until_fit(a.max_thermal, max_skin=a.max_skin)
    say(f"{name}: start (thermal {st['thermal']}, skin {st.get('skin')} C, battery {st['battery']} %)")
    sh(f'am force-stop {PKG}')
    # this run's debug save: fresh from the PC's baseline test save (never the player's save folder)
    adb('shell', 'mkdir -p /data/local/tmp/mua3tpl')
    for f in ('save00', 'savedatainfo'):
        adb('push', os.path.join(TEMPLATE, f), '/data/local/tmp/mua3tpl/' + f)
    sh('chmod 755 /data/local/tmp/mua3tpl; chmod 644 /data/local/tmp/mua3tpl/*')
    as_app(f'rm -rf {FILES}/debug_save {FILES}/debug_template {FILES}/shots {FILES}/mua3_cmd.txt {FILES}/mua3.log; mkdir -p {FILES}/debug_template {FILES}/shots; '
           f'cp /data/local/tmp/mua3tpl/* {FILES}/debug_template/')
    sh('rm -rf /data/local/tmp/mua3tpl')
    if not a.keep_cache and a.cold:
        as_app(f'rm -f {FILES}/shader_cache/vulkan_*.bin')
    extras = {'MUA3_DEBUG_STAGE': '1', 'MUA3_CHAPTER': str(a.chapter), 'MUA3_CHECKPOINT': a.checkpoint, 'MUA3_SAVE_TEMPLATE': 'debug_template',
              'MUA3_DEBUG_HEROLEVEL': str(a.herolevel or 10 + 6 * a.chapter), 'MUA3_COMMANDS': '1', 'MUA3_MUTE': '1'}
    for e in a.env or []:
        k, _, v = e.partition('=')
        extras[k] = v
    sh(f'am start -n {PKG}/.BootActivity --ez play true ' + ' '.join(f'--es {k} {v}' for k, v in extras.items()))
    g = Game()
    for _ in range(20):  # (the game starts a new log)
        time.sleep(1)
        if g.pid():
            break
    time.sleep(2)
    # (the log is a new file now)
    r = {'name': name, 'start_skin': st.get('skin'), 'start_thermal': st['thermal'], 'chapter': a.chapter, 'checkpoint': a.checkpoint, 'env': a.env or [], 'when': time.strftime('%Y-%m-%d %H:%M')}
    samples = []
    try:
        if g.wait('99_game_start_logo_anime', 240) < 0:
            r['stuck'] = 'the title screen did not come up'
            return finish(g, r, samples, folder, a)
        r['version'] = next((x.split('MUA3 Native ')[1].split(' on ')[0] for x in g.lines[:8] if 'MUA3 Native ' in x), '')
        for x in g.lines[:2000]:  # (a start in portrait makes the swapchain again later)
            if m := re.search(r'swapchain (\d+x\d+)', x):
                r['swapchain'] = m[1]
        time.sleep(12)
        chapter = f'open SCENARIO/ChapterSCDATA/CHAPTER_{a.chapter:03}'
        at = -1
        for _ in range(10):  # the title menu, CONTINUE first
            g.cmd('press PLUS 300', 3.2)
            g.cmd('press A 300')
            at = g.wait(chapter, 8)
            if at >= 0 or not g.pid():
                break
        if at < 0:
            r['stuck'] = 'CONTINUE did not load the chapter'
            return finish(g, r, samples, folder, a)
        t0, skips = time.time(), 0
        while time.time() - t0 < 300 and g.pid() and not g.playing(at):
            if time.time() - t0 > 25 * (skips + 1) and skips < 6:
                g.cmd('press PLUS 300', 3)  # skip a movie: PLUS, then X
                g.cmd('press X 300')
                skips += 1
            time.sleep(1)
        if not g.playing(at):
            r['stuck'] = 'no gameplay 5 minutes after the chapter loaded'
            return finish(g, r, samples, folder, a)
        for i in range(len(g.lines) - 1, at, -1):
            if m := re.search(r'open STAGE/(ST\d+)/ST\d+_\d+\.pld', g.lines[i]):
                r['stage'] = m[1]
                break
        g.cmd('press B 300', 3)
        total = a.warm + a.measure
        say(f"{name}: in {r.get('stage', '?')}, playing {total} s ({a.warm} s warm-up)")
        g.cmd(a.script or f'fight {total + 30}', 0)
        g.pump()
        fight_line = stamp(g.lines[-1]) or 0
        t_fight = time.time()
        pid = g.pid()
        shots = 0
        recorder = None
        while time.time() - t_fight < total and g.pid():
            el = time.time() - t_fight
            s = sample(pid)
            s['in_measure'] = el >= a.warm
            s['elapsed'] = round(el)
            samples.append(s)
            if s.get('thermal', 0) >= 4:  # (critical: stop before Android does)
                r['stopped'] = f"thermal status {s['thermal']} after {round(el)} s"
                break
            if a.record and recorder is None and el >= a.warm + 8:
                recorder = threading.Thread(target=record, args=(folder, a.record, r))
                recorder.start()
            if not a.script and el >= a.warm + a.measure * (shots + 1) / 4 and shots < 3:
                shots += 1
                g.cmd(f'fight 1|shot shots/fight{shots}.bmp|fight {int(total - el) + 30}', 0)  # (a shot between two moves)
            g.pump()
            time.sleep(max(0.0, 10 - (time.time() - s['t'])))
        if recorder:
            recorder.join()
        g.pump()
        r['t_measure'] = [fight_line + a.warm, fight_line + min(total, time.time() - t_fight)]
        if not g.pid():
            r['crash'] = 'the game closed by itself'
    finally:
        pass
    return finish(g, r, samples, folder, a)


def finish(g, r, samples, folder, a):
    g.pump()
    if g.pid():
        g.cmd('stop', 0.5)
    for i in ((1, 2, 3) if not a.script else [f's{n}' for n in range(1, 1 + a.script.count('shot '))]):
        i = f'fight{i}' if isinstance(i, int) else i
        bmp = os.path.join(folder, f'{i}.bmp')
        adb('pull', f'{FILES}/shots/{i}.bmp', bmp)
        if os.path.exists(bmp):
            try:
                from PIL import Image
                with Image.open(bmp) as im:
                    im.convert('RGB').save(os.path.join(folder, f'{i}.png'))
                    px = im.convert('L').resize((64, 36))
                    r.setdefault('shot_brightness', []).append(round(sum(px.tobytes()) / (64 * 36), 1))
                os.remove(bmp)
            except Exception as e:  # (no PIL: the bmp stays)
                r['shot_error'] = str(e)
    if not a.leave_running:
        sh(f'am force-stop {PKG}')
    with open(os.path.join(folder, 'log.txt'), 'w', encoding='utf-8') as f:
        f.write('\n'.join(g.lines))
    if 't_measure' in r:
        r.update(measure(g.lines, samples, *r['t_measure']))
    for line in g.lines:
        if 'no pipeline' in line or '[ERROR]' in line:
            r.setdefault('errors', [])
            if len(r['errors']) < 8:
                r['errors'].append(line[:200])
    for s in samples:
        s.pop('threads', None)
    with open(os.path.join(folder, 'samples.json'), 'w') as f:
        json.dump(samples, f)
    with open(os.path.join(folder, 'result.json'), 'w') as f:
        json.dump(r, f, indent=1)
    with open(os.path.join(OUT, 'results.jsonl'), 'a') as f:
        f.write(json.dumps(r) + '\n')
    keys = ('stage', 'fight_pct', 'start_skin', 'skin_end', 'charger', 'watts', 'cpu_cores_busy', 'swapchain', 'fps_avg', 'fps_worst_5s', 'fps_last_min', 'ms_p50', 'ms_p99', 'late_pct', 'gpu_busy', 'gpu_mhz', 'thermal', 'temp_skin',
            'gpu_thread_busy_pct', 'gpu_thread_ms', 'cpu_ms_per_frame_all', 'stuck', 'crash', 'stopped', 'error')
    say(f"{r['name']}: " + ', '.join(f'{k} {r[k]}' for k in keys if k in r))
    for t in r.get('cpu_ms_per_frame', [])[:6]:
        say(f"    {t['thread']:<18} {t['ms']:6.2f} ms a frame ({t['pct_of_core']} % of a core)")
    return 1 if ('stuck' in r or 'crash' in r) else 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--chapter', type=int, required=True)
    ap.add_argument('--checkpoint', default='0:0')
    ap.add_argument('--warm', type=int, default=600, help='seconds played before the measured part')
    ap.add_argument('--measure', type=int, default=120)
    ap.add_argument('--name')
    ap.add_argument('--env', action='append', help='MUA3_X=value, an environment variable of the game')
    ap.add_argument('--herolevel', type=int)
    ap.add_argument('--cold', action='store_true', help='delete the pipeline cache first')
    ap.add_argument('--keep-cache', action='store_true')
    ap.add_argument('--max-thermal', type=int, default=1, help='wait until the phone is this cool before starting')
    ap.add_argument('--leave-running', action='store_true')
    ap.add_argument('--max-skin', type=float, default=33.0, help='wait until the skin temperature is at most this (C) before starting')
    ap.add_argument('--script', help="command lines joined by | instead of the fight (shots as 'shot shots/s1.bmp', s2, ...)")
    ap.add_argument('--record', type=int, default=0, help='seconds of screen recording in the measured part (frames + red count)')
    sys.exit(run(ap.parse_args()))


if __name__ == '__main__':
    main()
