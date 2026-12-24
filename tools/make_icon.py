"""Draws src/frontend/ezyemu.ico from the logo's polygons in logo.hpp. Needs Pillow."""
import re
from pathlib import Path

from PIL import Image, ImageDraw

FRONTEND = Path(__file__).resolve().parent.parent / "src" / "frontend"
SIZES = [16, 20, 24, 32, 40, 48, 64, 128, 256]
OVER = 8  # drawn this many times larger and shrunk


def polygon(source: str, name: str) -> list[tuple[float, float]]:
    body = re.search(r"%s\[\] = \{(.*?)\n\};" % name, source, re.S).group(1)
    return [(float(x), float(y)) for x, y in re.findall(r"\{([\d.]+)F, ([\d.]+)F\}", body)]


def draw(size: int, e, cross) -> Image.Image:
    side = size * OVER
    image = Image.new("RGBA", (side, side), (0, 0, 0, 0))
    pen = ImageDraw.Draw(image)
    pen.rounded_rectangle((0, 0, side - 1, side - 1), side * 0.2, fill=(30, 18, 14, 255))
    width, height = max(x for x, _ in e), max(y for _, y in e)
    k = side * 0.80 / height
    left, top = (side - width * k) / 2, (side - height * k) / 2
    for points, color in ((e, (246, 231, 211, 255)), (cross, (250, 152, 1, 255))):
        pen.polygon([(left + x * k, top + y * k) for x, y in points], fill=color)
    return image.resize((size, size), Image.LANCZOS)


def main() -> None:
    source = (FRONTEND / "logo.hpp").read_text(encoding="utf-8")
    e, cross = polygon(source, "kE"), polygon(source, "kCross")
    images = [draw(size, e, cross) for size in SIZES]
    images[-1].save(FRONTEND / "ezyemu.ico", sizes=[(s, s) for s in SIZES], append_images=images[:-1])


main()
