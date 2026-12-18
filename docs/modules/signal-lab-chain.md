<!-- SPDX-License-Identifier: GPL-3.0-only -->
<!-- SPDX-FileCopyrightText: 2026 Paul R. Decker -->

# Chained renders: several interfering stations

## 1. Scope

How to put more than one interfering station in one rendered WAV, and the two
numerical rules that make the result mean what it says. The driver is
[`host/signal_lab_chain.py`](../../host/signal_lab_chain.py); its tests are
`tests/test_signal_lab_chain.py` (CTest `wfg-signal-lab-chain`).

## 2. 50,000-foot view

The engine takes [one second-source overlay](second-source.md) per scenario.
Several stations are therefore several renders: pass 1 mixes the first station
into the wanted signal, pass 2 takes pass 1's output as its source and mixes the
second, and so on; one final pass adds noise and interference to the whole mix.
Nothing new is modulated or coded, and no engine code changes.

```json
{
  "schema": "signal-lab.chain/1",
  "seed": 12345,
  "source": "wanted.wav",
  "source_gain_db": -6,
  "clip_policy": "reject",
  "interferers": [
    {"source_path": "station-a.wav", "si_db": 6, "fading": {"spread_hz": 1.0}},
    {"source_path": "station-b.wav", "si_db": 12, "start_frame": 48000, "frequency_offset_hz": -16}
  ],
  "noise": [{"type": "awgn", "snr_db": 10}]
}
```

```text
python host/signal_lab_chain.py --chain chain.json --renderer signal_lab_render.exe
                               --output mixed.wav [--sidecar mixed.json] [--work-dir DIR]
                               [--base-dir DIR] [--block N] [--overwrite]
                               [--allow-saturate] [--level-tolerance-db 0.5]
```

The work directory must be new or empty, including when `--overwrite` is set.
The driver never removes an existing work directory or its contents. The flag
permits replacing only the named final WAV and sidecar. Both must be outside
the work directory and distinct from each other, the chain file, the renderer,
and every input WAV. Resolved paths and existing same-file aliases are checked
before rendering. An existing sidecar also requires `--overwrite`. Keep inputs
and destinations exclusively owned while the command runs; these checks are
not filesystem locks against another process changing paths afterward.

Relative paths resolve against the chain file unless `--base-dir` says
otherwise. The work directory keeps every pass's scenario, sidecar and
intermediate WAV, so a chain is reproducible pass by pass. The chain sidecar
records each pass's scenario path, seed, reference and measured levels.

This is a `signal_lab_render` driver. The Python engine cannot stand in for it:
its scenario schema accepts neither `reference_rms` nor `second_source`.

## 3. How to use it

### The S/I reference must be held fixed

`second_source` scales its excerpt to
`reference_rms * 10^(source_gain_db/20) * 10^(-si_db/20)`, where
`reference_rms` is the primary source's reference **for that pass**. Within one
pass that is exactly right. Across a chain it drifts, because pass 2's primary
source is pass 1's output (the wanted signal **plus** station 1), so an
auto-measured reference is larger and station 2 lands that much low, with every
later station lower still.

The driver measures the wanted signal's reference once, in pass 1, and passes
the same number to every later pass. `test_an_unpinned_second_pass_puts_the_station_measurably_high`
renders one pass both ways: with two equal-power components ahead of it, the
unreferenced station lands about 3 dB from its target, while the fixed-reference pass is
within 0.1 dB.

### The source gain is applied once

The scaled reference is `reference_rms * g`, `g = 10^(source_gain_db/20)`.
Passes after the first read a file that already carries the gain, so the driver
runs them at `source_gain_db: 0` with `reference_rms` pre-scaled to
`R * g`. Applying the gain again would scale the whole accumulation a second
time.

### A mix pass carries only its own second_source

A `fade`, `watterson` or `frequency_shift` stage in a mix pass acts on the whole
file, so it would impair every station already in it, once more per later pass.
Per-station fading and offset belong in the interferer's own entry, which
`second_source` supports directly (`fading.spread_hz`, `frequency_offset_hz`,
`markov_on_off`, `start_frame`, `source_start_frame`, `duration_frames`).
The driver builds mix passes itself and rejects those four stage types in the
`noise` list, which may hold `awgn`, `cw`, `impulse` and `sample_slip`: the
impairments a receiver sees applied to the whole mix.

### Noise runs once, at the end

Because the reference is the same in every pass including the last, an `snr_db` in
the final pass is referenced to the wanted signal, not to the accumulated mix.

### Levels are measured, not assumed

An unrecognized top-level scenario key is ignored by the parser (#62) and a
duplicate key keeps the first (#63), so a misspelled `reference_rms` would
silently restore the drift. The driver therefore validates its own keys and the
scenario keys it writes, rejects duplicates in the chain file, and checks each
station's measured `component_rms_dbfs` against its `si_db` target, failing the
chain if it misses by more than `--level-tolerance-db`. A faded or gated
station's mean power over its own window is not its unfaded target, so its level
is recorded (`level_enforced: false`) rather than enforced.

### Clipping fails the chain

`clip_policy` defaults to `reject` and `saturate` needs `--allow-saturate`.
Accumulating stations raise the peak, and a chain that clips should fail rather
than quietly distort; silent distortion is the failure that looks like a
receiver problem weeks later.

## 4. Scientist and maintainer view

### Per-pass seeds

Reusing one seed in every pass would give two faded stations the same fading
realization, which is the one thing separate passes are for. Each pass's seed is
one splitmix64 step over the chain seed and the pass index, masked to 53 bits
because a JSON number above 2^53 does not round-trip through the scenario parser
(#64). The seeds are recorded in the chain sidecar, so any pass can be re-run on
its own.

### What a chain does not change

A one-interferer chain is byte-identical to the equivalent single scenario
(`test_one_interferer_renders_exactly_as_a_single_scenario_does`): the driver
adds no processing of its own.

### Intermediate quantization

Every hop is PCM24: `signal_lab_render` reads and writes packed PCM24 (the
legacy PCM16 import aside), so there is no float intermediate to carry. Each
pass therefore quantizes once, and the per-pass component levels above stay
within about 0.03 dB of their targets in the tests. How many passes it takes
before quantization or clip rejection becomes the practical limit has **not**
been measured; at 24 bits it should be many, but that is an assumption until a
chain is run long enough to show it.

### Campaign use

The chain specification is self-contained, so a campaign step passes one path
and treats the driver as a single render. The driver scores nothing and records
no results: cells, plans, slices and scoring stay with the campaign.

## 5. Plain-language intuition and a worked example

One render can add one extra station. To get three, render three times: each
pass takes the previous file, adds one more station, and writes a new file. Two
things must stay the same from pass to pass or the levels drift. The reference
level that each station's `si_db` is measured against must be the wanted
signal's, every time, and the gain applied to the wanted signal must be applied
once, not once per pass.

Worked example: a wanted station with two interferers and noise.

1. Write `chain.json` with `source` set to the wanted WAV, an `interferers` list
   of two entries (for example `si_db` 6 and 12, the second starting at frame
   48000 with `frequency_offset_hz` -16), and one `awgn` entry under `noise`.
2. Run the driver:

   ```sh
   python host/signal_lab_chain.py --chain chain.json --renderer signal_lab_render \
     --output mixed.wav --work-dir work
   ```

3. The driver runs three renders: station 1, station 2, then noise. Open
   `mixed.json`. Each interferer's entry records its pass seed, the reference
   RMS used, and the measured `component_rms_dbfs`. The measured level of an
   unfaded station is within `--level-tolerance-db` of its `si_db`, or the driver
   stops with an error.
4. `work/` holds every pass's scenario and intermediate WAV. Re-run any one pass
   by hand with `signal_lab_render` to reproduce it.

## 6. Source reading order and tests

Read [`host/signal_lab_chain.py`](../../host/signal_lab_chain.py) in this order:

| Function | Job |
|---|---|
| `load_chain`, `_no_duplicates`, `_check_keys` | read the chain file, reject duplicate and unknown keys |
| `_validate_interferer`, `_validate_noise` | check each entry's fields, and that the noise list holds no per-station stage |
| `derive_seed` | one splitmix64 step over the chain seed and the pass index, masked to 53 bits |
| `build_passes`, `_make_pass` | build one scenario per pass: reference held fixed, gain applied in pass 1 only, `clip_policy` from the chain |
| `run_chain` | run the passes in order, read each sidecar, check measured levels, write the chain sidecar |
| `_validate_output_paths`, `_prepare_work_dir`, `_same_file` | check that inputs, outputs and the work directory are distinct files and that the work directory is new |
| `main` | command line |

Invariants:

- every pass after the first runs at `source_gain_db` 0 with `reference_rms` equal to the wanted reference times the first pass's gain;
- the reference RMS is the same number in every pass's scenario;
- a mix pass holds exactly one `second_source` and no other stage;
- the noise pass holds only the stages the chain file lists, after every station;
- the driver adds no processing of its own: one interferer renders as the single scenario would.

The tests are in [`tests/test_signal_lab_chain.py`](../../tests/test_signal_lab_chain.py)
(CTest `wfg-signal-lab-chain`). They check, from the output WAV and not from the
renderer's own statistics, that three stations land on their `si_db` targets,
that a second pass without the fixed reference lands about 3 dB high, that a
faded station is not faded again, that each pass has its own seed, that noise
runs once at the end, that unknown and duplicate keys, an empty chain and a
clipping chain are rejected, and that existing files and the work directory are
left alone on failure.

For ready-made channel and interference conditions to feed such a chain, see the
[ALE scenario fixtures](signal-lab-ale-scenarios.md).
