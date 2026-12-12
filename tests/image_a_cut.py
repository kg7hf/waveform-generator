# SPDX-License-Identifier: GPL-3.0-only
# SPDX-FileCopyrightText: 2026 Paul R. Decker
"""Opt-in historical Image A CUT rows; the exact external WAV is required."""
import hashlib
import os
from pathlib import Path
import tempfile
import unittest
import zlib

from tests.image_a_fixture import validate_fixture
from tests.test_cut_schedule import cuts, data_chunk, firmware_predict


# Image A's CUT rows on FSRAND.WAV (build/main/bringup/w4/CHECKLIST.md row 6,
# w4/expected-values.json), as the bench measured them on 2057673 at
# 2026-10-09 01:28-02:00Z, where the cuts acted on the card before the
# engine. A clean card's output is the card, so after the channel they are
# the same. (command, cut_count, drop, zero, rejected, sent, first position, CRC)
FSRAND_FRAMES = 2_880_000
FSRAND_CRC = 0x93B97321
IMAGE_A_ROWS = {
    "6.1 ZERO only": ("CUT:480000:144:zero,1440000:2400:zero,2400000:4800:zero", 3, 0, 7344, 0, 2_887_344, 480_000, 0xF8EA55BF),
    "6.2 DROP only": ("CUT:480000:144:drop,1440000:2400:drop,2400000:4800:drop", 3, 7344, 0, 0, 2_872_656, 480_000, 0xD4A76BBC),
    "6.3 mixed, 16": ("CUT:48000:1:zero,96001:1:drop,240000:4800:zero,240000:4800:drop,480003:4800:drop,484803:480:zero,720000:2400:zero,"
                      "960007:2400:drop,962407:144:drop,1200000:144:zero,1440000:4800:zero,1680001:4800:drop,1920000:1:zero,1920000:1:drop,"
                      "2400000:999:zero,2879999:4800:drop", 16, 16947, 13625, 0, 2_876_678, 48_000, 0x0AD9F805),
    "6.4 past the end": ("CUT:960000:2400:zero,2880000:4800:drop", 1, 0, 2400, 1, 2_882_400, 960_000, 0x5ED0E17A),
    "6.5 seeded": ("CUT:249985:4776:zero,311356:507:zero,504653:4728:drop,580974:4797:zero,954749:3250:drop,1035966:407:zero,1159831:1812:zero,"
                   "1601291:382:drop,1686226:4561:zero,1757988:1091:zero,2004946:2373:zero,2098308:3434:zero,2377812:1182:zero,2533153:4430:drop,"
                   "2637665:965:zero,2814903:4677:zero", 16, 12790, 30582, 0, 2_897_792, 249_985, 0x64A4A2D3),
}


class ImageARows(unittest.TestCase):
    """Image A's CUT rows 6.1 to 6.5 on the host: this module and the
    firmware's cut stage give the values the bench measured, unchanged."""

    @classmethod
    def setUpClass(cls):
        cls.card = validate_fixture(os.environ.get("WFG_FSRAND_WAV", ""))
        if not os.environ.get("WFG_CUT_PREDICTOR"):
            raise RuntimeError("WFG_CUT_PREDICTOR is required for selected Image A tests")
        cls.folder = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.folder.cleanup)
        cls.raw = Path(cls.folder.name) / "FSRAND.PCM"
        data = data_chunk(cls.card)
        cls.raw.write_bytes(data)
        cls.data_crc = zlib.crc32(data)
        cls.sha256 = hashlib.sha256(cls.card.read_bytes()).hexdigest()

    def test_the_card_is_image_as(self):
        self.assertEqual((cuts.card_data(self.card)[1], self.data_crc), (FSRAND_FRAMES, FSRAND_CRC))
        self.assertEqual(self.sha256, "7bbbefe6fc44bd89d172bb6ebc795c951cc7cd0eb2596d24ee9188c8bc260866")

    def test_rows(self):
        for row, (command, count, drop, zero, rejected, sent, first, crc) in IMAGE_A_ROWS.items():
            expected = {"uac_play_cut_count": count, "uac_play_cut_drop_frames": drop, "uac_play_cut_zero_frames": zero,
                        "uac_play_cut_rejected": rejected, "uac_play_sent_frames": sent, "uac_play_file_frames": FSRAND_FRAMES,
                        "cut_first_position": first, "uac_play_crc32_l": crc, "uac_play_crc32_r": crc, "stream_frames": sent}
            with self.subTest(row=row):
                host = cuts.predict(self.card, cuts.parse_command(command), first_frame_index=0)
                board = firmware_predict(self.raw, command)
                self.assertEqual({key: host[key] for key in expected}, expected, "host/cut_schedule.py")
                self.assertEqual({key: board[key] for key in expected}, expected, "the firmware's cut stage")
                self.assertEqual((host["uac_play_cut_first_index"], host["uac_play_last_frame_index"]), (first, sent - 1))

    def test_seeded_row_is_the_generators(self):
        made = cuts.generate(7, file_frames=FSRAND_FRAMES, count=16, zero_fraction=0.5, min_spacing=48_000)
        self.assertEqual(cuts.render_command(made), IMAGE_A_ROWS["6.5 seeded"][0])


if __name__ == "__main__":
    unittest.main()
