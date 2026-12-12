"""Host regressions for 68040 FPU 128-bit quad precision and FINT/FSCALE."""
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class FpuQuadTests(unittest.TestCase):
    def test_quad_extended_conversions_and_bit_ops(self):
        compiler = shutil.which("c++")
        self.assertIsNotNone(compiler, "A host C++ compiler is required")
        with tempfile.TemporaryDirectory() as directory:
            binary = Path(directory) / "fpu-quad-tests"
            subprocess.run([compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=undefined,address", "-fno-omit-frame-pointer",
                            str(ROOT / "test/test_fpu_quad.cpp"), "-o", str(binary)],
                           check=True)
            result = subprocess.run([str(binary)], check=True, capture_output=True, text=True)
            self.assertIn("PASS", result.stdout)

    def test_types_enables_quad_for_binary128_long_double(self):
        text = (ROOT / "src/basilisk/uae_cpu/fpu/types.h").read_text(encoding="utf-8")
        self.assertIn("__SIZEOF_LONG_DOUBLE__ == 16", text)
        self.assertIn("__LDBL_MANT_DIG__ == 113", text)
        self.assertIn("#define USE_QUAD_DOUBLE 1", text)

    def test_mathlib_avoids_broken_newlib_long_double_stubs(self):
        text = (ROOT / "src/basilisk/uae_cpu/fpu/mathlib.h").read_text(encoding="utf-8")
        # Strip comments so explanatory comments don't trigger false positives
        code = re.sub(r"//.*", "", text)
        code = re.sub(r"/\*.*?\*/", "", code, flags=re.S)
        for stub in ("truncl", "floorl", "ceill", "ldexpl", "roundl", "rintl", "fabsl", "sqrtl"):
            self.assertIsNone(re.search(rf"\b{stub}\b", code),
                              f"mathlib.h must not call broken riscv32 newlib stub {stub}")

    def test_fpu_ieee_fint_fscale_and_packed_fixes(self):
        text = (ROOT / "src/basilisk/uae_cpu/fpu/fpu_ieee.cpp").read_text(encoding="utf-8")
        self.assertIn("FPU registers[reg] = round_to_int(src);", text)
        self.assertIn("fp_ldexp(FPU registers[reg], (int)s)", text)
        self.assertIn('sprintf(str, "%.16e", (double)src);', text)


if __name__ == "__main__":
    unittest.main()
