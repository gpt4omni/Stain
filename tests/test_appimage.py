"""Exercise an extracted AppImage layout without building a release package."""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

WRAPPERS = Path(__file__).resolve().parents[1] / "packaging/appimage"


class AppImage(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.app = self.root / "Stain: extracted; test"
        self.bin = self.app / "usr/bin"
        self.lib = self.app / "usr/lib/stain"
        self.bin.mkdir(parents=True)
        self.lib.mkdir(parents=True)
        shutil.copy2(WRAPPERS / "AppRun", self.app)
        shutil.copy2(WRAPPERS / "stain-runtime", self.bin)

    def test_link_and_relative_arguments(self):
        launcher = self.bin / "stain"
        launcher.write_text('#!/bin/sh\nprintf "%s\\n" "$PWD" "$LD_LIBRARY_PATH" "$@"\n')
        launcher.chmod(0o755)
        link = self.root / "stain"
        link.symlink_to(self.app.name + "/AppRun")
        args = ["analyze", "relative path.jsonl", "other*.jsonl"]
        env = {"PATH": "/usr/bin:/bin", "LD_LIBRARY_PATH": str(self.root)}
        output = subprocess.check_output([link, *args], cwd=self.root, env=env, text=True)
        self.assertEqual(output.splitlines(), [str(self.root), str(self.root), *args])

    @unittest.skipUnless(shutil.which("cc"), "dynamic loader check requires a C compiler")
    def test_private_libraries(self):
        # Use a tiny ELF program to exercise the loader's real path splitting.
        subprocess.run(["cc", "-x", "c", "-", "-shared", "-fPIC", "-o", "libstain_test.so"],
                       input="int probe(void) { return 42; }", cwd=self.lib, text=True, check=True)
        subprocess.run(["cc", "-x", "c", "-", "-L.", "-lstain_test", "-o", "stain-runtime"],
                       input="int probe(void); int main(void) { return probe() != 42; }",
                       cwd=self.lib, text=True, check=True)
        subprocess.run([self.bin / "stain-runtime"], cwd=self.root, env={"PATH": "/usr/bin:/bin"},
                       check=True)
