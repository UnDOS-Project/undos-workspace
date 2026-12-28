#!/usr/bin/env python3
"""Stage the fonts and test fixture used by UnDOS images."""

import argparse
from pathlib import Path
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parent.parent


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("destination", type=Path)
    args = parser.parse_args()
    args.destination.mkdir(parents=True, exist_ok=True)
    subprocess.run(
        [sys.executable, ROOT / "Tools/create-font-fixture.py", args.destination / "FTEST.TTF"],
        check=True,
    )
    source_dir = ROOT / "Image/Fonts/BitstreamVera"
    for source, destination in (
        ("Vera.ttf", "VERA.TTF"),
        ("VeraBd.ttf", "VERABD.TTF"),
        ("COPYRIGHT.TXT", "VERALIC.TXT"),
    ):
        shutil.copy2(source_dir / source, args.destination / destination)


if __name__ == "__main__":
    main()
