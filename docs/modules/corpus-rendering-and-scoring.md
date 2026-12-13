<!-- SPDX-License-Identifier: GPL-3.0-only -->
<!-- SPDX-FileCopyrightText: 2026 Paul R. Decker -->

# Corpus rendering and decoder scoring

## Overview

A corpus is a set of generated messages and channel conditions. The transmitter
creates each clean reference from known payload bytes. A reference must decode
exactly in the requested mode, with an end-of-message marker, before the
orchestrator renders impaired copies. The scorer compares the received bytes
at their original positions and reports missing bytes separately from bit errors.

The Python code coordinates the tools. ModemCore owns the encoder and receiver.
The `siso` profile uses the existing streaming burst capture and turbo decoder;
`adaptive` uses the existing adaptive receiver. They are separate configurations,
not interchangeable names for the same result.

These are offline serial-tone checks. They do not establish RF performance,
MIL-STD conformance, interoperability, or the high-rate Appendix C modes. The
reference generator supports 75, 150, 300, 600, 1200 and 2400 bit/s with short
or long interleave. The separate encoder adapter also supports 4800Z; the
reference-duration helper here does not generate that mode.

## Build the optional command tools

Install the public ModemCore package with its M110A component and the CIR engine
and CW tone canceller enabled, using the same
compiler and runtime as this project. No private source checkout is needed and
nothing is fetched implicitly. Use the [pinned public package setup](../public-host-examples.md#install-the-public-modemcore-package),
then run the following from the generator repository root:

```sh
python -m pip install -r host/requirements-render.txt
cmake -S . -B build/corpus -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DWFG_TARGET=host \
  -DWFG_BUILD_M110_TOOLS=ON -DCMAKE_PREFIX_PATH=/path/to/modem-core-install
cmake --build build/corpus --target m110_tx_to_pcm m110_app_decode --parallel 2
ctest --test-dir build/corpus -R '^wfg-m110-corpus' --output-on-failure
```

`WFG_BUILD_M110_TOOLS` defaults to `OFF`. Enabling it without an installed M110A
package, or with either required receiver feature disabled, fails at configure time. The ordinary build remains independent of
ModemCore. The executable directory is `build/corpus/host/render/m110-tools` with
Ninja; add `.exe` on Windows. A multi-configuration generator adds its selected
configuration directory. See [host tools](../../host/tools/README.md) for the
source provenance and supported command surface.

## Run a small generated experiment

Stay at the repository root and choose a fresh output directory:

```sh
python host/corpus.py --stage plan --spec corpus/public-smoke.json
python host/corpus.py --spec corpus/public-smoke.json --root /tmp/m110-smoke \
  --tx build/corpus/host/render/m110-tools/m110_tx_to_pcm \
  --decoder build/corpus/host/render/m110-tools/m110_app_decode \
  --engines siso,adaptive --jobs 1 --stage all
python host/corpus.py --spec corpus/public-smoke.json --root /tmp/m110-smoke --stage verify
```

The small specification selects 600L and 1200S, a nominal ten-second reference
for each, an identity channel and seeded AWGN at 35 dB. Framing rounds durations
to complete blocks. Each rate's payload is sized using long-interleave framing;
short-interleave files can be shorter than the requested duration. There are
six WAVs, including the two references. The SNR value is the renderer's existing
3 kHz reference-band convention, not a measured radio SNR.

`--stage all` runs `refs`, `validate`, `render`, `score` and `summary` in order.
It stops before rendering if a clean reference fails. `verify` is separate and
first checks each retained WAV against its recorded hash, then re-renders the
declared impaired cases to temporary files for PCM comparison. A missing or
changed retained WAV fails verification.
The real integration test requires all six generated files to recover exactly
under both profiles. It does not use a private recording or an external CUT
fixture. Other full-suite replay tests still have their documented prerequisites.

## Command reference

### `host/corpus.py`

| Argument | Meaning |
| --- | --- |
| `--spec PATH` | JSON specification; defaults to `corpus/public-smoke.json`. |
| `--root PATH` | Output directory. Otherwise use `spec.root` relative to the repository. |
| `--tx PATH` | Transmitter executable; alternatively `M110_TX_TO_PCM`. Required by `refs`. |
| `--decoder PATH` | Decoder executable; alternatively `M110_APP_DECODE`. Required by `validate` and `score`. |
| `--stage NAME` | `plan`, `refs`, `validate`, `render`, `score`, `summary`, `verify` or `all` (default). |
| `--engines LIST` | Distinct comma-separated `siso` and/or `adaptive`; default both. The clean-reference gate always uses `siso`. |
| `--only-modes LIST` | A subset of the specification's modes; names use uppercase `L` or `S`. |
| `--jobs N` | Positive worker count; default at most two. Use one for small runs. |
| `--overwrite` | Regenerate named reference, rendered WAV and score files. It never removes the output directory. |

Exit 0 means the selected stage completed. An impaired reception may be a
measured miss while the scoring stage still completes. Exit 2 is an input,
filesystem, tool or incomplete-scoring error; exit 3 is a failed clean-reference
gate; exit 4 is a failed verification. Argument parsing also uses exit 2.
Read the summary's message results rather than treating process success as
proof that every impaired message was received.

The specification names modes, reference durations and optional additional
reference tags, cases, a base seed, level defaults and impairment lists. Mode
names, case names and reference tags are validated as path components. Case
families are `cw`, `impulse`, `fade`, `sample-slip`, `noise` and `mixed`.
Impairment syntax and units come from the existing [signal lab](signal-lab-engine.md).
A case may restrict its `modes`. A numeric `snr_db` is used directly; the older
`corner_offset_db` form requires an explicit `corner_snr_db` mapping in the
specification. Such labels do not establish conformance thresholds.

### `host/m110_reference.py`

```sh
python host/m110_reference.py --tx /path/to/m110_tx_to_pcm \
  --out-dir /tmp/references --modes 600L,1200S --seconds 10
```

`--tx` and `--out-dir` are required. `--modes` defaults to
`300L,300S,600L,600S,1200L,1200S`; `--seconds` defaults to 120 and must be finite
and positive. `--tag` adds a filename suffix containing only letters, digits,
underscore, plus or minus. `--overwrite` permits replacement of the generated
WAV and sidecar. Existing payload bytes must match the deterministic PN11
sequence; a mismatch is preserved and refused even with overwrite enabled.

A 65,536-byte master payload bounds the generated message size. The helper
predicts the complete preamble and body blocks, including 32 EOM bits, 144 flush
bits and one second of trailing silence. It invokes:

```text
m110_tx_to_pcm RATE long|short OUTPUT.wav --file PAYLOAD.bin
```

The producer must finish within one hour and report waveform sample count,
sample rate and body-block count. Current `Hz, 24-bit (...)` and historical
`Hz (...)` reports are accepted. The helper checks those counts against the
actual WAV and framing prediction. Output is 48 kHz mono PCM24. A legacy PCM16
producer is promoted to that container and its original bytes are retained in
`.producer-pcm16.wav`; promotion does not add signal precision.

The `.json` sidecar records actual WAV and payload hashes, framing, level
measurements and the executable identity. Here "perfect reference" means no
added channel impairment. It still has to pass the clean-reference decoder gate.

### `host/m110_score.py`

```sh
python host/m110_score.py --decoder /path/to/m110_app_decode --engine siso \
  --expect-file /tmp/message.bin --summary /tmp/results \
  /tmp/received.wav
```

`--decoder` and one or more WAV paths are required. `--engine` is `siso` (default)
or `adaptive`. The expected payload is normally read from the WAV's reference
sidecar, including a rendered WAV's `source_reference`. `--expect-file` supplies
it explicitly. `--jobs` defaults to one. `--maximum-payload-octets` sets a
positive receiver workspace cap; otherwise the helper uses
`max(4096, 2 * expected_bytes + 512)`. This is a workspace bound, not a claim that
undelivered bytes were decoded.

`--extra` is a whitespace-separated list of supported option/value pairs:

| Option | Accepted value |
| --- | --- |
| `--anchor` | `earliest` or `acquired` |
| `--turbo-reestimate` | `on` or `off` |
| `--turbo-iterations` | Positive integer |
| `--eom-errors`, `--stream-eom-errors` | Integer from 0 through 32 |
| `--minimum-exact`, `--maximum-clipped` | Nonnegative integer |

Each option may occur once and its value is a separate token. The wrapper
rejects unlisted switches, including file-writing diagnostics, `--genie-*`
truth-assisted experiments and overrides of its engine, expected file, payload
cap or receiver. Scoring explicitly uses the whole-burst receiver text contract;
live-receiver reports are not supported. Run the decoder directly for other
experiments and keep their results separate from these corpus measurements.
The clean-reference gate uses unchanged defaults, independent of ad hoc extras.

`--summary STEM` writes `STEM.csv` and `STEM.json`. Each WAV also gets `.ENGINE.score.json` and
`.ENGINE.decode.log`. Existing generated scores and logs are replaced after
checking that they do not alias an input. A summary cannot overwrite a WAV,
payload, sidecar, score, log or decoder executable.

The child command is:

```text
m110_app_decode INPUT.wav --engine ENGINE --expect-file PAYLOAD.bin --maximum-payload-octets N
```

Each invocation has a one-hour process timeout. The decoder's text output must
include a valid capture header, stream summary and final summary. Payload and
summary counters must be consistent. Exit 1 can represent a completed missed
message or clipping failure; it is not automatically a process error. A crash,
setup failure, incomplete report or explicit audio-processing failure is a
`tool_error`. It cannot count as a completed experiment. The scorer returns
nonzero when any invocation has such an error; a valid measured miss remains
a normal result.

## Reading and reusing results

BER is `bit_errors / compared_bits` at the original payload offsets. With no
compared bits it is null, not zero. Missing bytes and their `undelivered_bits`
are separate fields. `extra_bytes` records excess received bytes. The optional
alignment diagnostic can help explain a shifted tail, but never changes primary
BER or turns an incomplete message into an exact one. Payload correctness,
mode agreement, EOM and audio quality remain separate observations.

A score's `status` is `measured` or `tool_error`; `request` binds the WAV bytes,
sidecar, expected payload, decoder executable, profile, arguments, payload cap
and scoring contract. Corpus reuse compares all of them. Changing a payload
without changing its size invalidates the score. Summary-only mode checks the
current inputs and decoder bytes again and refuses missing or stale rows.
It also refuses a generation sidecar whose WAV hash or geometry differs from
the current file. Standalone scoring can inspect a deliberately replaced WAV,
but that does not make its old generation metadata current.

Reference reuse checks the payload, WAV, transmitter and reference-helper
identities. Render reuse checks the scenario, source WAV, output WAV and renderer
identity. A stale reference or rendered file requires explicit `--overwrite` or
a fresh root. Output paths are checked before writing; no stage recursively
deletes a directory. Keep experiment outputs separate from tools and source
files. The checks cover ordinary resolved paths and existing hard links, not
hostile concurrent filesystem mutation.

Manifests and CSV/JSON summaries describe every planned file and selected engine.
They are written only after complete scoring. A failed worker or absent WAV
cannot silently reduce the denominator. The small specification is intended for
routine integration checks; larger experiments should explicitly choose their
payload durations, worker counts and storage. Decode memory grows with the
payload cap, and reference measurements read a whole generated WAV into memory.

## Plain-language explanation

The transmitter starts with bytes whose value is known. The channel renderer
changes only the audio. The receiver then tries to recover the bytes without
being given their values as signal-processing input. The scorer compares what
arrived with what was sent. A missing message is a measurement. A decoder that
crashed before finishing is a failed experiment. Keeping those two outcomes
separate is what makes the summary useful.
