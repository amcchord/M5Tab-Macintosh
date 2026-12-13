"""Host regressions for Time Manager static TMDesc pool and esp_timer scheduling."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class TimerManagerTests(unittest.TestCase):
    def test_timer_manager_pool_and_esp_timer_scheduling(self):
        compiler = shutil.which("c++")
        self.assertIsNotNone(compiler, "A host C++ compiler is required")
        with tempfile.TemporaryDirectory() as directory:
            binary = Path(directory) / "timer-manager-tests"
            subprocess.run([
                compiler, "-std=c++17", "-O1", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-function",
                "-fsanitize=undefined,address", "-fno-omit-frame-pointer",
                f"-I{ROOT / 'src/basilisk/include'}",
                str(ROOT / "test/test_timer_manager.cpp"),
                "-o", str(binary),
            ], check=True)
            result = subprocess.run([str(binary)], check=True, capture_output=True, text=True)
            self.assertIn("PASS:", result.stdout)


if __name__ == "__main__":
    unittest.main()
