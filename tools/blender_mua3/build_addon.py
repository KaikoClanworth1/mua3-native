"""Build the installable add-on zip: tools/blender_mua3 with tools/mua3_formats vendored into its formats/ folder.

    python tools/blender_mua3/build_addon.py [output.zip]      (default: build/blender/mua3_tools.zip)
"""
import os
import sys
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
SHARED = os.path.normpath(os.path.join(HERE, '..', 'mua3_formats'))
ROOT = os.path.normpath(os.path.join(HERE, '..', '..'))


def build(out):
    os.makedirs(os.path.dirname(out), exist_ok=True)
    with zipfile.ZipFile(out, 'w', zipfile.ZIP_DEFLATED) as z:
        for dp, dn, fn in os.walk(HERE):
            dn[:] = [d for d in dn if d != '__pycache__']
            for f in fn:
                if f.endswith(('.pyc', '.zip')) or f == 'build_addon.py':
                    continue
                p = os.path.join(dp, f)
                z.write(p, os.path.join('blender_mua3', os.path.relpath(p, HERE)))
        for f in sorted(os.listdir(SHARED)):
            if f.endswith('.py') and f != '__init__.py' and not f.startswith('selftest'):
                z.write(os.path.join(SHARED, f), os.path.join('blender_mua3', 'formats', f))
    return out


if __name__ == '__main__':
    out = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, 'build', 'blender', 'mua3_tools.zip')
    print(build(out))
