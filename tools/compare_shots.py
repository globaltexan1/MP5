"""Side by side: the reference build's shot, the native build's, and where they differ.

    python -I tools/compare_shots.py <ref_name> <native_name> [out_name]
reads build/ref-live/<ref_name>.png and build/native-live/<native_name>.png (both 640x480),
writes build/compare/<out_name>.png and prints the mean difference.
"""
import sys
from pathlib import Path
from PIL import Image, ImageChops

ROOT = Path(__file__).resolve().parent.parent


def main():
    ref_name, nat_name = sys.argv[1], sys.argv[2]
    out_name = sys.argv[3] if len(sys.argv) > 3 else nat_name
    ref = Image.open(ROOT / "build" / "ref-live" / f"{ref_name}.png").convert("RGB").resize((640, 480))
    nat = Image.open(ROOT / "build" / "native-live" / f"{nat_name}.png").convert("RGB").resize((640, 480))
    diff = ImageChops.difference(ref, nat).convert("L")
    mean = sum(i * n for i, n in enumerate(diff.histogram())) / (640 * 480)
    heat = diff.point(lambda v: min(255, v * 4)).convert("RGB")
    out = Image.new("RGB", (640 * 3, 480))
    for i, im in enumerate((ref, nat, heat)):
        out.paste(im, (640 * i, 0))
    path = ROOT / "build" / "compare" / f"{out_name}.png"
    path.parent.mkdir(parents=True, exist_ok=True)
    out.save(path)
    print(f"{path}  mean difference {mean:.1f}/255")


if __name__ == "__main__":
    main()
