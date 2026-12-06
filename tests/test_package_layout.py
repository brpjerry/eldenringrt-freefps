# SPDX-License-Identifier: BSD-3-Clause
"""Check the public ME3 profile against the package layout contract."""
from pathlib import Path
import copy
import sys
import tomllib
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import package_layout

class PackageLayoutTests(unittest.TestCase):
    def setUp(self):
        self.profile = tomllib.loads((ROOT / "package" / "eldenring-rt-batching.me3").read_text(encoding="utf-8"))

    # Bugs caught: 0, False positives: 0
    def test_shipped_profile_is_valid(self):
        package_layout.validate_profile(self.profile)

    # Bugs caught: 0, False positives: 0
    def test_runtime_companions_ship_in_package(self):
        shipped = set(package_layout.BINARIES) | set(package_layout.TEMPLATES)
        self.assertLessEqual(set(package_layout.RUNTIME_COMPANIONS), shipped)

    # Bugs caught: 0, False positives: 0
    def test_profile_rejects_extra_or_missing_companions(self):
        for change in (lambda c: c.append("README.txt"), lambda c: c.remove("RTVegetation.ini")):
            profile = copy.deepcopy(self.profile)
            change(profile["natives"][0]["config"])
            with self.subTest(config=profile["natives"][0]["config"]):
                with self.assertRaisesRegex(ValueError, "runtime companion"):
                    package_layout.validate_profile(profile)

if __name__ == "__main__":
    unittest.main()
