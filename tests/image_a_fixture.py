# SPDX-License-Identifier: GPL-3.0-only
# SPDX-FileCopyrightText: 2026 Paul R. Decker
"""Validate the retained Image A card before executing an opt-in replay."""
import argparse
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import wave
import zlib

FRAMES = 2_880_000
DATA_CRC = 0x93B97321
SHA256 = "7bbbefe6fc44bd89d172bb6ebc795c951cc7cd0eb2596d24ee9188c8bc260866"


def validate_fixture(name: str) -> Path:
    """Return the exact card path or raise before any historical row executes."""
    if not name:
        raise ValueError("Image A tests require WFG_FSRAND_WAV naming the retained FSRAND.WAV")
    path = Path(name).resolve(strict=True)
    if not path.is_file():
        raise ValueError(f"Image A fixture is not a regular file: {path}")
    # The original RIFF file is about 8.6 MB; reject unbounded inputs before reading.
    if path.stat().st_size > FRAMES * 3 + 65_536:
        raise ValueError(f"Image A fixture exceeds its WAV size bound: {path}")
    digest = hashlib.sha256(path.read_bytes()).hexdigest()
    if digest != SHA256:
        raise ValueError(f"Image A fixture SHA-256 mismatch: {path}; expected {SHA256}, got {digest}")
    with wave.open(str(path), "rb") as wav:
        geometry = (wav.getnchannels(), wav.getsampwidth(), wav.getframerate(), wav.getnframes(), wav.getcomptype())
        if geometry != (1, 3, 48_000, FRAMES, "NONE"):
            raise ValueError(f"Image A fixture must be {FRAMES} mono PCM24 frames at 48000 Hz: {path}")
        data = wav.readframes(FRAMES)
    if len(data) != FRAMES * 3 or zlib.crc32(data) != DATA_CRC:
        raise ValueError(f"Image A fixture data CRC-32 mismatch: {path}")
    return path


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fixture", default=os.environ.get("WFG_FSRAND_WAV", ""))
    parser.add_argument("--run", nargs=argparse.REMAINDER, help="validate, then run this historical test command")
    args = parser.parse_args(argv)
    try:
        path = validate_fixture(args.fixture)
        if args.run is not None:
            if not args.run:
                raise ValueError("--run requires a test command")
            environment = dict(os.environ, WFG_FSRAND_WAV=str(path))
            return subprocess.run(args.run, env=environment, check=False).returncode
        return 0
    except (OSError, ValueError, wave.Error) as error:
        print(f"Image A prerequisite failed: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
