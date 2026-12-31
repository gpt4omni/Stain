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

    def test_arm64_system_doctor(self):
        # Simulate aarch64 on any build host, without an installed game.
        entry = self.app / "AppRun"
        script = (WRAPPERS.parent / "arm64/AppRun").read_text()
        entry.write_text(script.replace("/lib/ld-linux-aarch64.so.1", "mock-loader"))
        for tool, body in {
            self.bin / "stain": 'printf "%s\\n" "$@"',
            self.root / "uname": 'echo aarch64',
            self.root / "getconf": 'echo "$PAGE"',
            self.root / "mock-loader": (
                'test "$1" = --list && test "$2" = "$RUNTIME" && '
                'test "$LD_LIBRARY_PATH" = \'$ORIGIN\' || exit 1\n'
                'printf "%s" "$ERROR" >&2\nexit "$STATUS"'
            ),
        }.items():
            tool.write_text("#!/bin/sh\n" + body + "\n")
            tool.chmod(0o755)
        env = {"PATH": f"{self.root}:/usr/bin:/bin", "RUNTIME": str(self.lib / "stain-runtime")}
        output = subprocess.check_output([entry, "doctor"], env=env, text=True)
        self.assertEqual(output, "doctor\n")
        for page, status, error, expected in [
            ("4096", "0", "", 0), ("16384", "0", "", 0), ("65536", "0", "", 1),
            ("16384", "127", "libexample.so missing", 1),
            ("16384", "0", "version not found", 1),
        ]:
            env.update(PAGE=page, STATUS=status, ERROR=error)
            result = subprocess.run([entry, "doctor", "--system"], env=env,
                                    text=True, capture_output=True)
            self.assertEqual(result.returncode, expected, result)
            self.assertIn("aarch64", result.stdout)
            self.assertIn(page, result.stdout)
            self.assertIn(error, result.stderr)
