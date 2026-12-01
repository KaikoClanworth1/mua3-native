"""MUA3 file formats shared by the Blender add-on (tools/blender_mua3) and the Mod Maker (tools/mod_maker).

Pure Python (+ numpy). Modules only import each other relatively, so the package also works when vendored under
another name (the Blender add-on ships a copy as blender_mua3.formats).

Owners (change another owner's module only after telling that chat):
- Blender add-on chat: g1m, g1m_write, g2a, g1t, g1co, stage
- Mod Maker chat: mes, kslt, param, schemas
- shared (tell the other chat first): zl, pkg

Round-trip self-tests against a local game dump: python -m mua3_formats.selftest <romfs> (from tools/).
"""
