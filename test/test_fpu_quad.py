"""Host regressions for 68040 native fp80 extended-precision FPU backend."""
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class FpuExtendedTests(unittest.TestCase):
    def test_fp80_arithmetic_and_extended_conversions(self):
        compiler = shutil.which("c++")
        self.assertIsNotNone(compiler, "A host C++ compiler is required")
        with tempfile.TemporaryDirectory() as directory:
            binary = Path(directory) / "fpu-fp80-tests"
            subprocess.run([compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=undefined,address", "-fno-omit-frame-pointer",
                            f"-I{ROOT / 'src/basilisk/uae_cpu'}",
                            str(ROOT / "test/test_fpu_quad.cpp"), "-o", str(binary)],
                           check=True)
            result = subprocess.run([str(binary)], check=True, capture_output=True, text=True)
            self.assertIn("PASS", result.stdout)

    def test_types_uses_native_fp80_without_quad_softfloat(self):
        text = (ROOT / "src/basilisk/uae_cpu/fpu/types.h").read_text(encoding="utf-8")
        code = re.sub(r"//.*", "", text)
        code = re.sub(r"/\*.*?\*/", "", code, flags=re.S)
        self.assertIn("#define USE_FP80 1", code)
        self.assertIn("typedef fp80 fpu_register;", code)
        self.assertNotIn("long double", code)

    def test_mathlib_avoids_broken_newlib_long_double_stubs(self):
        text = (ROOT / "src/basilisk/uae_cpu/fpu/mathlib.h").read_text(encoding="utf-8")
        code = re.sub(r"//.*", "", text)
        code = re.sub(r"/\*.*?\*/", "", code, flags=re.S)
        for stub in ("truncl", "floorl", "ceill", "ldexpl", "roundl", "rintl", "fabsl", "sqrtl"):
            self.assertIsNone(re.search(rf"\b{stub}\b", code),
                              f"mathlib.h must not call broken riscv32 newlib stub {stub}")
        self.assertNotIn("long double", code)

    def test_fpu_ieee_fint_fscale_packed_and_no_long_double_literals(self):
        text = (ROOT / "src/basilisk/uae_cpu/fpu/fpu_ieee.cpp").read_text(encoding="utf-8")
        code = re.sub(r"//.*", "", text)
        code = re.sub(r"/\*.*?\*/", "", code, flags=re.S)
        self.assertIn("FPU registers[reg] = round_to_int(src);", code)
        self.assertIn("fp_ldexp(FPU registers[reg], (int)s)", code)
        self.assertIn('sprintf(str, "%.16e", (double)src);', code)
        self.assertIsNone(re.search(r"\b\d+\.\d+(?:[eE][+-]?\d+)?[lL]\b", code),
                          "fpu_ieee.cpp must not use long double float literals")


if __name__ == "__main__":
    unittest.main()
