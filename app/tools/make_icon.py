"""Rebuild a missing Windows icon from the 256 px FastMD artwork shipped in res/."""
from pathlib import Path

from PIL import Image


def main() -> None:
    source = Path(__file__).resolve().parents[1] / "res" / "fastmd.png"
    sizes = [16, 20, 24, 32, 40, 48, 64, 256]
    with Image.open(source) as image:
        image.convert("RGBA").save(source.with_suffix(".ico"), sizes=[(n, n) for n in sizes])


if __name__ == "__main__":
    main()
