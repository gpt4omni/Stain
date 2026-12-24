"""Rebuild and compare Cordial's ETC2 decoder offline. Pass a local Cordial git checkout."""

import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
PIN = "4b03f27909713721182c7fed0ba04e1efbc43ba9"
ANDROID = Path("crates/cordial-runtime/src/android")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cordial", type=Path)
    parser.add_argument("--cpu", default="native", help="rustc target-cpu (default: native)")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="stain-etc-") as tmp:
        root = Path(tmp)
        src = root / ANDROID
        src.mkdir(parents=True)
        for name in ("bc_encode.rs", "etc_decode.rs"):
            data = subprocess.check_output(
                ["git", "-C", args.cordial, "show", f"{PIN}:{ANDROID}/{name}"]
            )
            (src / name).write_bytes(data)
        shutil.copyfile(src / "etc_decode.rs", src / "baseline.rs")
        shutil.copyfile(HERE / "bench.rs", src / "bench.rs")
        patch = HERE.parents[1] / "native/perf.patch"
        subprocess.run(["git", "apply", patch], cwd=root, check=True)
        common = ["rustc", "--edition=2021", "-O", "-C", f"target-cpu={args.cpu}", "bench.rs"]
        for step, flags in [("tests", ["--test"]), ("bench", [])]:
            subprocess.run([*common, *flags, "-o", root / step], cwd=src, check=True)
            subprocess.run([root / step], cwd=root, check=True)


if __name__ == "__main__":
    main()
