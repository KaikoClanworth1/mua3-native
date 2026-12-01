"""The add-on's copy of tools/mua3_formats.

An installed add-on carries the modules in this folder (build_addon.py copies them in). Run from the repository,
this folder holds only this file, and the package path points at the shared tools/mua3_formats instead.
"""
import os

_here = os.path.dirname(os.path.realpath(__file__))  # through an install link too
if not os.path.isfile(os.path.join(_here, 'g1m.py')):
    _shared = os.path.normpath(os.path.join(_here, '..', '..', 'mua3_formats'))
    if os.path.isdir(_shared):
        __path__.append(_shared)
