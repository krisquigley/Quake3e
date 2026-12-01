#!/usr/bin/env python3
"""Quake3e launcher. See tools/launcher/launcher.py, or run with --help."""
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "tools", "launcher"))
from launcher import main  # noqa: E402

if __name__ == "__main__":
    sys.exit(main())
