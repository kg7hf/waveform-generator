# SPDX-License-Identifier: GPL-3.0-only
# SPDX-FileCopyrightText: 2026 Paul R. Decker
"""Preflight explicit corpus outputs before a tool can replace an input file."""
from pathlib import Path


def aliases(left, right):
    left, right = Path(left), Path(right)
    return left.resolve() == right.resolve() or (left.exists() and right.exists() and left.samefile(right))


def check_outputs(outputs, inputs=(), overwrite=False):
    """Refuse aliases, directories and linked destinations; create or remove nothing."""
    outputs, inputs = [Path(p) for p in outputs], [Path(p) for p in inputs]
    for index, output in enumerate(outputs):
        if output.is_symlink() or (output.exists() and (not output.is_file() or output.stat().st_nlink > 1)):
            raise ValueError(f"output must be an unlinked regular file: {output}")
        if any(aliases(output, other) for other in inputs + outputs[:index]):
            raise ValueError(f"output aliases an input or another output: {output}")
        if output.exists() and not overwrite:
            raise FileExistsError(f"refusing to overwrite {output}")
