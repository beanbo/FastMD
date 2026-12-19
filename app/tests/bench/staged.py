"""Reproduce the staged reader measurements with an existing Release build.

python -X utf8 app/tests/bench/staged.py --sizes 37 100 500 --runs 3
Large cases repeat the public corpus, ending on a complete UTF-8 line.
The times are for file preparation, parsing and literal search, without window creation.
"""
import argparse
import hashlib
import pathlib
import subprocess
import tempfile


ROOT = pathlib.Path(__file__).resolve().parents[3]
SOURCE = ROOT / "bench/corpus/large.md"


def generate(path, source, size):
    remaining = size * 1_000_000
    with path.open("xb") as f:
        while remaining >= len(source):
            f.write(source)
            remaining -= len(source)
        end = source.rfind(b"\n", 0, remaining) + 1
        f.write(source[:end])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=pathlib.Path, default=ROOT / "app/build/Release")
    parser.add_argument("--sizes", type=int, nargs="*", default=[])
    parser.add_argument("--runs", type=int, default=1)
    parser.add_argument("--edit-map", action="store_true", help="Also parse with editor source mapping. Large files need several GiB of RAM.")
    args = parser.parse_args()
    if args.runs < 1 or any(n < 2 or n > 1000 for n in args.sizes):
        parser.error("Use a positive run count and sizes between 2 and 1000 decimal MB")
    exe = (args.build / "fastmd-reader-tests.exe").resolve(strict=True)
    subprocess.run([exe], check=True)
    with tempfile.TemporaryDirectory(prefix="FastMD-reader-") as directory:
        for size in [0, *dict.fromkeys(args.sizes)]:
            path = SOURCE
            if size:
                path = pathlib.Path(directory) / f"repeat-{size}.md"
                generate(path, SOURCE.read_bytes(), size)
            with path.open("rb") as f:
                print(path.name, hashlib.file_digest(f, "sha256").hexdigest(), flush=True)
            for index in range(args.runs):
                print(f"run={index + 1}", flush=True)
                subprocess.run([exe, *(["--edit-map"] if args.edit_map else []), path], check=True)


if __name__ == "__main__":
    main()
