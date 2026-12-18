#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# SPDX-FileCopyrightText: 2026 Paul R. Decker

"""Chain several signal_lab_render passes so one output carries several interfering stations.

Guide: docs/modules/signal-lab-chain.md (usage, rules, reading order, tests).

The C++ engine takes at most one second_source stage per scenario, so several
interferers are rendered as several passes: pass 1 mixes the first interferer
into the wanted signal, pass 2 takes that output as its source and mixes the
second, and so on; one final pass adds noise and interference to the whole mix.

Two numerical rules make the chain mean what it says, and both are enforced here:

* The S/I reference is held fixed. second_source scales its excerpt to
  reference_rms * 10^(source_gain_db/20) * 10^(-si_db/20), where reference_rms
  is the primary source's reference for THAT pass. Left to measure it, pass 2
  would measure wanted+station1 and land station 2 that much low, and every
  later station lower still. The wanted signal's reference is therefore measured
  once, in pass 1, and passed to every later pass.
* The source gain is applied once. The scaled reference is
  reference_rms * 10^(source_gain_db/20), and passes after the first read a file
  that already carries the gain, so they run at 0 dB with the reference
  pre-scaled.

A mix pass carries its second_source stage and nothing else. A fade, Watterson
or frequency_shift stage in a mix pass would fade or shift every station already
in the file a second time; per-interferer fading and offset belong in the
interferer's own entry, which second_source supports directly.

This is a signal_lab_render driver. The Python engine cannot stand in for it:
its scenario schema accepts neither reference_rms nor second_source.
"""

from __future__ import annotations

import argparse
import json
import math
import subprocess
import sys
from pathlib import Path

CHAIN_SCHEMA = "signal-lab.chain/1"
RENDER_SCHEMA = "signal-lab.chain-render/1"
SCENARIO_SCHEMA = "signal-lab.scenario/1"

# Scenario keys the C++ parser accepts. An unrecognized top-level key is IGNORED by
# the parser (wfg #62), so a misspelled reference_rms would silently restore the
# drift this driver exists to remove. Every key the driver writes is listed here.
SCENARIO_KEYS = frozenset({"schema", "test_id", "seed", "source_gain_db", "noise_bandwidth_hz",
                           "clip_policy", "reference", "reference_rms", "impairments"})

CHAIN_KEYS = frozenset({"schema", "test_id", "seed", "source", "source_gain_db", "noise_bandwidth_hz",
                        "clip_policy", "reference", "interferers", "noise"})

# second_source's own members, minus "type", which the driver writes.
INTERFERER_KEYS = frozenset({"stream_id", "source_path", "si_db", "start_frame", "source_start_frame",
                             "duration_frames", "frequency_offset_hz", "fading", "markov_on_off"})

# Stage types a final pass may carry. They act on the whole mix, which is what a
# receiver sees. The refused ones would act on every station already in the file.
NOISE_STAGE_TYPES = frozenset({"awgn", "cw", "impulse", "sample_slip"})
PER_STATION_STAGE_TYPES = frozenset({"fade", "watterson", "frequency_shift", "second_source"})

PATH_FIELD_BYTES = 255
SEED_BITS = 53  # JSON numbers above 2^53 do not round-trip through the parser (wfg #64).
DEFAULT_LEVEL_TOLERANCE_DB = 0.5


class ChainError(RuntimeError):
    """A refusal before or during rendering. Nothing is published after one."""


def _no_duplicates(pairs):
    """Reject duplicate JSON keys: the scenario parser keeps the first (wfg #63)."""
    seen = {}
    for key, value in pairs:
        if key in seen:
            raise ChainError("duplicate key " + repr(key) + " in the chain specification")
        seen[key] = value
    return seen


def load_chain(path: Path) -> dict:
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as error:
        raise ChainError(f"cannot read the chain specification: {error}") from error
    try:
        document = json.loads(text, object_pairs_hook=_no_duplicates)
    except ValueError as error:
        raise ChainError(f"the chain specification is not valid JSON: {error}") from error
    if not isinstance(document, dict):
        raise ChainError("the chain specification must be a JSON object")
    return document


def _check_keys(document: dict, allowed: frozenset, what: str) -> None:
    unknown = sorted(set(document) - allowed)
    if unknown:
        raise ChainError(f"{what}: unknown member(s) " + ", ".join(unknown))


def _scenario_path_field(path: Path) -> str:
    """second_source's fixed path field: forward slashes, no escapes, 255 bytes."""
    text = str(path).replace("\\", "/")
    if len(text.encode("utf-8")) > PATH_FIELD_BYTES:
        raise ChainError(f"the resolved path does not fit the scenario's {PATH_FIELD_BYTES}-byte path field: {text}")
    if '"' in text or "\\" in text or any(ord(character) < 0x20 for character in text):
        raise ChainError(f"the resolved path needs JSON escaping, which the scenario parser refuses: {text}")
    return text


def derive_seed(seed: int, index: int) -> int:
    """A distinct, reproducible seed per pass: one splitmix64 step, kept under 2^53.

    Reusing the chain's seed in every pass would give two faded interferers the
    same fading realization, which is the one thing separate passes are for.
    """
    mask = 0xFFFFFFFFFFFFFFFF
    state = (seed + (index + 1) * 0x9E3779B97F4A7C15) & mask
    state = ((state ^ (state >> 30)) * 0xBF58476D1CE4E5B9) & mask
    state = ((state ^ (state >> 27)) * 0x94D049BB133111EB) & mask
    state ^= state >> 31
    return state & ((1 << SEED_BITS) - 1)


def _validate_interferer(entry, index: int) -> dict:
    if not isinstance(entry, dict):
        raise ChainError(f"interferer {index}: must be a JSON object")
    _check_keys(entry, INTERFERER_KEYS, f"interferer {index}")
    for required in ("source_path", "si_db"):
        if required not in entry:
            raise ChainError(f"interferer {index}: {required} is required")
    return dict(entry)


def _validate_noise(stages) -> list:
    if not isinstance(stages, list):
        raise ChainError("noise must be an array of impairment stages")
    for stage in stages:
        if not isinstance(stage, dict) or not isinstance(stage.get("type"), str):
            raise ChainError("each noise stage must be an object with a string type")
        kind = stage["type"]
        if kind in PER_STATION_STAGE_TYPES:
            raise ChainError(f"noise stage {kind!r} would impair every station already in the file; "
                             "per-interferer fading and offset belong in the interferer entry")
        if kind not in NOISE_STAGE_TYPES:
            raise ChainError(f"unsupported noise stage {kind!r}; expected one of " + ", ".join(sorted(NOISE_STAGE_TYPES)))
    return list(stages)


def _dbfs(value: float) -> float:
    return 20.0 * math.log10(value) if value > 0.0 else float("-inf")


class Pass:
    """One signal_lab_render invocation."""

    def __init__(self, index: int, kind: str, scenario: dict, scenario_path: Path, source: Path,
                 output: Path, sidecar: Path, interferer):
        self.index = index
        self.kind = kind
        self.scenario = scenario
        self.scenario_path = scenario_path
        self.source = source
        self.output = output
        self.sidecar = sidecar
        self.interferer = interferer


def _make_pass(index: int, kind: str, scenario: dict, work_dir: Path, source: Path, output: Path,
               last: bool, interferer) -> Pass:
    stem = f"pass-{index + 1:02d}"
    return Pass(index, kind, scenario, work_dir / (stem + ".scenario.json"), source,
                output if last else work_dir / (stem + ".wav"), work_dir / (stem + ".sidecar.json"), interferer)


def build_passes(chain: dict, base_dir: Path, work_dir: Path, output: Path, allow_saturate: bool):
    _check_keys(chain, CHAIN_KEYS, "chain")
    if chain.get("schema", CHAIN_SCHEMA) != CHAIN_SCHEMA:
        raise ChainError(f"chain schema must be {CHAIN_SCHEMA!r}")

    if "source" not in chain:
        raise ChainError("chain: source is required")
    source = (base_dir / str(chain["source"])).resolve()
    if not source.is_file():
        raise ChainError(f"the wanted-signal source is not a file: {source}")

    seed = chain.get("seed", 0)
    if not isinstance(seed, int) or isinstance(seed, bool) or seed < 0 or seed >= (1 << 64):
        raise ChainError("chain: seed must be a whole number from 0 to 2^64 - 1")

    gain_db = chain.get("source_gain_db", 0.0)
    if isinstance(gain_db, bool) or not isinstance(gain_db, (int, float)) or not math.isfinite(gain_db):
        raise ChainError("chain: source_gain_db must be a finite number")

    clip_policy = chain.get("clip_policy", "reject")
    if clip_policy not in ("reject", "saturate"):
        raise ChainError('chain: clip_policy must be "reject" or "saturate"')
    if clip_policy == "saturate" and not allow_saturate:
        raise ChainError('chain: clip_policy "saturate" needs --allow-saturate. Accumulating stations raise the peak, '
                         "and a chain that clips should fail rather than quietly distort")

    interferers = chain.get("interferers", [])
    if not isinstance(interferers, list):
        raise ChainError("chain: interferers must be an array")
    interferers = [_validate_interferer(entry, index) for index, entry in enumerate(interferers)]
    noise = _validate_noise(chain.get("noise", [])) if "noise" in chain else []

    if not interferers and not noise:
        raise ChainError("chain: nothing to render - give at least one interferer or one noise stage")

    common = {"schema": SCENARIO_SCHEMA, "clip_policy": clip_policy}
    if "test_id" in chain:
        common["test_id"] = chain["test_id"]
    if "noise_bandwidth_hz" in chain:
        common["noise_bandwidth_hz"] = chain["noise_bandwidth_hz"]

    passes = []
    total = len(interferers) + (1 if noise else 0)
    current_source = source

    for index, entry in enumerate(interferers):
        stage = {"type": "second_source"}
        stage.update(entry)
        stage["source_path"] = _scenario_path_field((base_dir / str(entry["source_path"])).resolve())
        scenario = dict(common)
        scenario["seed"] = derive_seed(seed, index)
        scenario["source_gain_db"] = gain_db if index == 0 else 0.0
        if index == 0 and "reference" in chain:
            scenario["reference"] = chain["reference"]
        scenario["impairments"] = [stage]
        passes.append(_make_pass(index, "mix", scenario, work_dir, current_source, output, index + 1 == total, stage))
        current_source = passes[-1].output

    if noise:
        index = len(interferers)
        scenario = dict(common)
        scenario["seed"] = derive_seed(seed, index)
        scenario["source_gain_db"] = gain_db if index == 0 else 0.0
        if index == 0 and "reference" in chain:
            scenario["reference"] = chain["reference"]
        scenario["impairments"] = noise
        passes.append(_make_pass(index, "noise", scenario, work_dir, current_source, output, True, None))

    for item in passes:
        _check_keys(item.scenario, SCENARIO_KEYS, f"pass {item.index + 1} scenario")

    return passes, {"seed": seed, "source": source, "source_gain_db": gain_db, "clip_policy": clip_policy}


def _read_sidecar(path: Path) -> dict:
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        raise ChainError(f"cannot read the renderer sidecar {path}: {error}") from error


def _component_rms_dbfs(sidecar: dict):
    for stage in sidecar.get("stages", []):
        if stage.get("type") == "second_source":
            return stage.get("component_rms_dbfs")
    return None


def run_chain(chain_path: Path, renderer: Path, output: Path, work_dir: Path, *, base_dir=None,
              block=None, allow_saturate: bool = False,
              level_tolerance_db: float = DEFAULT_LEVEL_TOLERANCE_DB) -> dict:
    chain = load_chain(chain_path)
    base = base_dir if base_dir is not None else chain_path.resolve().parent
    passes, settings = build_passes(chain, base, work_dir, output, allow_saturate)

    scaled_reference = None
    measured_reference = None
    records = []

    for item in passes:
        if scaled_reference is not None:
            item.scenario["reference_rms"] = scaled_reference
        item.scenario_path.write_text(json.dumps(item.scenario, indent=1) + "\n", encoding="utf-8")

        command = [str(renderer), "--scenario", str(item.scenario_path), "--source", str(item.source),
                   "--output", str(item.output), "--sidecar", str(item.sidecar)]
        if block is not None:
            command.extend(["--block", str(block)])
        completed = subprocess.run(command, capture_output=True, text=True, check=False)
        if completed.returncode != 0:
            raise ChainError(f"pass {item.index + 1} of {len(passes)} failed (exit {completed.returncode}):\n"
                             + completed.stdout + completed.stderr)

        sidecar = _read_sidecar(item.sidecar)
        if scaled_reference is None:
            measured_reference = sidecar.get("reference_rms")
            if not isinstance(measured_reference, (int, float)) or not measured_reference > 0.0:
                raise ChainError("pass 1 reported no positive reference_rms; the chain cannot be pinned")
            # Every later pass reads a file that already carries the source gain.
            scaled_reference = measured_reference * (10.0 ** (settings["source_gain_db"] / 20.0))

        record = {"index": item.index + 1, "kind": item.kind, "scenario": str(item.scenario_path),
                  "seed": item.scenario["seed"], "source": str(item.source), "output": str(item.output),
                  "sidecar": str(item.sidecar), "source_gain_db": item.scenario["source_gain_db"],
                  "reference_rms": sidecar.get("reference_rms"),
                  "scaled_reference_rms_dbfs": sidecar.get("scaled_reference_rms_dbfs"),
                  "peak_dbfs": sidecar.get("peak_dbfs"), "rms_dbfs": sidecar.get("rms_dbfs"),
                  "clipped_samples": sidecar.get("clipped_samples"),
                  "output_digest": sidecar.get("output_digest")}

        if item.interferer is not None:
            si_db = float(item.interferer["si_db"])
            target = _dbfs(scaled_reference) - si_db
            measured = _component_rms_dbfs(sidecar)
            shaped = "fading" in item.interferer or "markov_on_off" in item.interferer
            record["interferer"] = {"source_path": item.interferer["source_path"], "si_db": si_db}
            record["target_rms_dbfs"] = target
            record["component_rms_dbfs"] = measured
            record["level_enforced"] = not shaped
            if measured is None:
                raise ChainError(f"pass {item.index + 1} reported no second_source component level")
            record["deviation_db"] = measured - target
            # A faded or gated station's mean power over its own window is not its
            # unfaded target, so its level is recorded rather than enforced.
            if not shaped and abs(measured - target) > level_tolerance_db:
                raise ChainError(f"pass {item.index + 1}: the interferer landed at {measured:.3f} dBFS, "
                                 f"{measured - target:+.3f} dB from its si_db target of {target:.3f} dBFS")

        records.append(record)

    final = _read_sidecar(passes[-1].sidecar)
    return {"schema": RENDER_SCHEMA, "chain": str(chain_path.resolve()), "renderer": str(renderer),
            "source": str(settings["source"]), "output": str(output), "work_dir": str(work_dir),
            "seed": settings["seed"], "source_gain_db": settings["source_gain_db"],
            "clip_policy": settings["clip_policy"], "block_frames": block,
            "reference_rms": measured_reference, "scaled_reference_rms": scaled_reference,
            "scaled_reference_rms_dbfs": _dbfs(scaled_reference),
            "level_tolerance_db": level_tolerance_db, "passes": records,
            "output_peak_dbfs": final.get("peak_dbfs"), "output_rms_dbfs": final.get("rms_dbfs"),
            "output_digest": final.get("output_digest"), "frames_out": final.get("frames_out")}


def _prepare_work_dir(work_dir: Path) -> None:
    if work_dir.exists() and (not work_dir.is_dir() or any(work_dir.iterdir())):
        raise ChainError(f"the work directory must be new or empty: {work_dir}")
    work_dir.mkdir(parents=True, exist_ok=True)


def _same_file(left: Path, right: Path) -> bool:
    return left == right or (left.exists() and right.exists() and left.samefile(right))


def _validate_output_paths(passes, settings, chain_path: Path, renderer: Path,
                           output: Path, sidecar: Path, work_dir: Path, overwrite: bool) -> None:
    inputs = [chain_path, renderer, settings["source"]]
    inputs.extend(Path(item.interferer["source_path"]) for item in passes if item.interferer is not None)
    for path in inputs:
        if not path.is_file():
            raise ChainError(f"an input is not a file: {path}")
    if _same_file(output, sidecar):
        raise ChainError("output and sidecar must be different files")
    for destination in (output, sidecar):
        if any(_same_file(destination, source) for source in inputs):
            raise ChainError(f"output or sidecar aliases an input: {destination}")
        if destination == work_dir or work_dir in destination.parents:
            raise ChainError("output and sidecar must be outside the work directory")
        if destination.exists() and (not overwrite or not destination.is_file()):
            raise ChainError(f"destination already exists: {destination} (use --overwrite for a file)")


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description="Render a chain of signal_lab_render passes into one WAV.")
    parser.add_argument("--chain", type=Path, required=True, help="chain specification JSON")
    parser.add_argument("--renderer", type=Path, required=True, help="signal_lab_render executable")
    parser.add_argument("--output", type=Path, required=True, help="final WAV")
    parser.add_argument("--sidecar", type=Path, help="chain sidecar JSON; default is the output stem with .json")
    parser.add_argument("--work-dir", type=Path, help="per-pass scenarios, sidecars and intermediate WAVs")
    parser.add_argument("--base-dir", type=Path, help="resolve the chain's relative paths here; default is its directory")
    parser.add_argument("--block", type=int, help="renderer processing block, 1 through 2048")
    parser.add_argument("--overwrite", action="store_true", help="replace the final output and sidecar; the work directory must remain new or empty")
    parser.add_argument("--allow-saturate", action="store_true", help='permit clip_policy "saturate"')
    parser.add_argument("--level-tolerance-db", type=float, default=DEFAULT_LEVEL_TOLERANCE_DB,
                        help=f"accepted S/I deviation per unfaded interferer (default {DEFAULT_LEVEL_TOLERANCE_DB})")
    arguments = parser.parse_args(argv)

    output = arguments.output.resolve()
    sidecar = (arguments.sidecar or output.with_suffix(".json")).resolve()
    work_dir = (arguments.work_dir or output.with_name(output.stem + ".chain")).resolve()

    try:
        renderer = arguments.renderer.resolve(strict=True)
        chain_path = arguments.chain.resolve(strict=True)
        base_dir = arguments.base_dir.resolve() if arguments.base_dir else chain_path.parent
        passes, settings = build_passes(load_chain(chain_path), base_dir, work_dir, output, arguments.allow_saturate)
        _validate_output_paths(passes, settings, chain_path, renderer, output, sidecar, work_dir, arguments.overwrite)
        _prepare_work_dir(work_dir)
        report = run_chain(chain_path, renderer, output, work_dir,
                           base_dir=base_dir,
                           block=arguments.block, allow_saturate=arguments.allow_saturate,
                           level_tolerance_db=arguments.level_tolerance_db)
    except (ChainError, OSError) as error:
        sys.stderr.write(str(error) + "\n")
        return 2

    sidecar.write_text(json.dumps(report, indent=1) + "\n", encoding="utf-8")
    count = len(report["passes"])
    sys.stdout.write(f"{count} pass{'es' if count != 1 else ''}, "
                     f"reference {report['scaled_reference_rms_dbfs']:.3f} dBFS, "
                     f"output {report['output_rms_dbfs']:.3f} dBFS rms, peak {report['output_peak_dbfs']:.3f} dBFS\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
