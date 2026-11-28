#!/usr/bin/env python3
"""Run the DJ desk (booth/service/desk.py) from the top of the booth folder."""
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent / 'service'))
from desk import main

if __name__ == '__main__':
    raise SystemExit(main())
