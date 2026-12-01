"""MUA3 Mod Maker:  cd tools && python -m mod_maker [project.mua3proj]   (needs PySide6)"""
import os
import sys

if __package__ in (None, ''):  # run as a script or frozen: make tools\ importable
    sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    from mod_maker.ui.app import main
else:
    from .ui.app import main

sys.exit(main())
