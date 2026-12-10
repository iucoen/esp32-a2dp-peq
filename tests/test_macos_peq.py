"""Compare the native app's actual filter math and metadata with the Python CLI.

First run: make -C tools/macos-peq test
"""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
sys.path.insert(0, str(Path(__file__).parents[1] / "tools"))
from peq_config import load_editable_profile

BINARY = Path(__file__).parents[1] / "tools/macos-peq/build/model-tests"


@unittest.skipUnless(BINARY.exists(), "build native model-tests first")
class NativeParity(unittest.TestCase):
    def test_filter_design_and_metadata_match(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder)/"Fixture.txt"
            for kind in ("PK", "LS", "HS", "LP", "HP"):
                for frequency in (31, 180, 1000, 9000, 20000):
                    for enabled in ("ON", "OFF"):
                        with self.subTest(kind=kind, frequency=frequency, enabled=enabled):
                            path.write_text(f"Preamp: -6 dB\nFilter 1: {enabled} {kind} Fc {frequency} Hz Gain -4.25 dB Q 1.2\n")
                            expected = load_editable_profile(path)
                            result = subprocess.run([str(BINARY), str(path)], check=True, capture_output=True, text=True)
                            actual = json.loads(result.stdout)
                            for key in ("preamp", "parameters", "name"):
                                self.assertEqual(actual[key], expected[key])
                            # libm implementations may differ by the final Q2.30 unit.
                            self.assertTrue(all(abs(a-b) <= 1 for a,b in zip(actual["bands"][0], expected["bands"][0])))


if __name__ == "__main__":
    unittest.main()
