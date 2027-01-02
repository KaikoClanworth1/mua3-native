#!/usr/bin/env python3
"""Build and run the standalone presence model tests (no game or Discord required)."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "cl" if os.name == "nt" else "g++"),
                        help="Compiler executable, e.g. g++, clang++, cl")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="mua3-presence-") as directory:
        work = Path(directory)
        exe = work / ("test_model.exe" if os.name == "nt" else "test_model")
        src = ROOT / "src"
        test = ROOT / "tests/discord_presence/test_model.cpp"
        model = src / "app/discord_presence_model.cpp"
        if Path(args.cxx).name.lower() in {"cl", "cl.exe", "clang-cl", "clang-cl.exe"}:
            command = [args.cxx, "/nologo", "/std:c++20", "/utf-8", "/EHsc", "/W4",
                       f"/I{src}", str(test), str(model), f"/Fe:{exe}"]
        else:
            command = [args.cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror",
                       "-I", str(src), str(test), str(model), "-o", str(exe)]
        subprocess.run(command, cwd=work, check=True)
        result = subprocess.run([str(exe)], cwd=work, capture_output=True, check=True)
        records = [json.loads(line) for line in result.stdout.splitlines()]
        expected = ["hero_0019", "hero_0009", "hero_0010", "hero_0001", "hero_0019"]
        if [record["assets"]["small_image"] for record in records] != expected:
            raise RuntimeError("Unexpected portrait sequence")
        for record in records:
            if (record["details"] != "Chapter 3 · Shadowland"
                    or record["state"] != "Spider-Man · Deadpool · Hulk · Iron Man"
                    or record["assets"]["large_image"] != "checkpoint_03_01_00"
                    or record["timestamps"] != {"start": 1234567}
                    or record["instance"] is not False):
                raise RuntimeError("Unexpected activity payload")
        print("PASS: configuration, synthetic save validation, privacy, fallback, rotation and JSON (5 frames).")


if __name__ == "__main__":
    main()
