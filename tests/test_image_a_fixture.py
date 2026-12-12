# SPDX-License-Identifier: GPL-3.0-only
# SPDX-FileCopyrightText: 2026 Paul R. Decker
"""Missing or substituted input never starts a historical replay."""
import contextlib
import io
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from tests import image_a_fixture as fixture


class FixtureTests(unittest.TestCase):
    def test_missing_or_changed_card_refuses_before_child(self):
        with tempfile.TemporaryDirectory() as temp:
            wrong = Path(temp) / "wrong.wav"
            wrong.write_bytes(b"not the historical recording")
            for path, reason in (("", "require WFG_FSRAND_WAV"),
                                 (str(Path(temp) / "missing.wav"), "prerequisite failed"),
                                 (str(wrong), "SHA-256 mismatch")):
                with self.subTest(path=path), patch.object(fixture.subprocess, "run") as run:
                    error = io.StringIO()
                    with contextlib.redirect_stderr(error):
                        self.assertEqual(fixture.main(["--fixture", path, "--run", "never-start"]), 2)
                    self.assertIn(reason, error.getvalue())
                    run.assert_not_called()

    def test_child_verdict_and_fixture_path_are_preserved(self):
        # This exercises dispatch only, not historical data acceptance.
        with patch.object(fixture, "validate_fixture", return_value=Path("retained.wav")) as validate, \
                patch.object(fixture.subprocess, "run") as run:
            run.return_value.returncode = 7
            self.assertEqual(fixture.main(["--fixture", "retained.wav", "--run", "test-exe", "[.image-a]"]), 7)
            validate.assert_called_once_with("retained.wav")
            self.assertEqual(run.call_args.args[0], ["test-exe", "[.image-a]"])
            self.assertEqual(run.call_args.kwargs["env"]["WFG_FSRAND_WAV"], "retained.wav")


if __name__ == "__main__":
    unittest.main()
