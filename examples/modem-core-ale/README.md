<!-- SPDX-License-Identifier: GPL-3.0-only -->
<!-- SPDX-FileCopyrightText: 2026 Paul R. Decker -->

# Offline 2G ALE sounding example

`wfg_ale_file` connects the installed ModemCore M141 API to the generator's WAV
reader and writer. It generates a short TWAS sounding, or checks a file for that
sounding. It opens no audio device, serial port or radio. This is a software
integration example, not a station, interoperability test or conformance claim.

## Build

Install the public ModemCore package that provides the `M141` component first;
the [pinned package setup](../../docs/public-host-examples.md#install-the-public-modemcore-package)
links its source revision and installation instructions.
The example does not fetch source or build another copy of the core. Use the
same compiler and C++ runtime as that package. Initialize this repository's
public host dependencies as described in [the build guide](../../docs/modules/build-and-dependencies.md).

```sh
cmake -S . -B out/ale -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DWFG_BUILD_MODEM_CORE_ALE=ON -DCMAKE_PREFIX_PATH=/path/to/modem-core/install
cmake --build out/ale --target wfg_ale_file signal_lab_render --parallel 2
ctest --test-dir out/ale -R '^wfg-ale-offline$' --output-on-failure
```

The option defaults to `OFF`. Ordinary generator builds need no ModemCore
package. Enabling it without an installed M141 component fails configuration.
It is independent of the [M110 encoder plugin](../modem-core-encoder/README.md),
which has its own source-based integration and tests.

## Commands

Paths below are relative to the repository root. Add `.exe` to executable names
on Windows. Keep the working directory at the repository root and choose new
output filenames if files from an earlier run exist.

```sh
out/ale/host/render/modem-core-ale/wfg_ale_file generate sounding.wav ABC
out/ale/host/render/modem-core-ale/wfg_ale_file check sounding.wav ABC
```

| Argument | Meaning |
| --- | --- |
| `generate` | Render one TWAS word for the supplied address, repeated eight times, to a new WAV file. |
| `check` | Decode the WAV and require at least one accepted TWAS word for the supplied address, with no other accepted words. |
| `FILE.wav` | Output path for `generate`, input path for `check`. Quote paths containing spaces. |
| `ABC` | Exactly three uppercase ASCII letters or digits. This short-address restriction keeps the example to one word; it does not limit the core's station addressing. |

The output is 48,000 frames/s, mono, signed 24-bit PCM. The checker also accepts
legacy signed 16-bit PCM through the existing WAV reader. Other sample rates,
channel counts, malformed/truncated WAVs, empty input, and input longer than
60 seconds are rejected. A check succeeds only after every input frame has
been consumed. Initial acquisition can consume words, so success does not
promise eight decoded words.

Exit status is `0` for success, `1` for file, rendering or recovery failure, and
`2` for invalid command arguments. A failure prints its reason to standard
error. `generate` rejects an output that already exists when it starts. The
caller must give this process exclusive use of that path; the existence check
is not a lock against another writer. Output passes through a temporary spool
before publication. A filesystem error while publishing can leave a partial
output, which should be removed before trying again.

## Pass a generated sounding through the channel renderer

Save this as `noise.json`:

```json
{
  "seed": 12345,
  "source_gain_db": -12,
  "clip_policy": "reject",
  "impairments": [{"type": "awgn", "snr_db": 35}]
}
```

```sh
out/ale/host/render/signal_lab_render --source sounding.wav \
  --scenario noise.json --output noisy.wav --sidecar noisy.json
out/ale/host/render/modem-core-ale/wfg_ale_file check noisy.wav ABC
```

The seed makes this generated scenario repeatable. Source gain is in dB; SNR
uses the channel engine's documented noise-band reference, not a calibrated
radio meter. See [the signal-lab guide](../../docs/modules/signal-lab-engine.md) for the
reference and clipping rules, and [chained renders](../../docs/modules/signal-lab-chain.md)
for several independently impaired interfering stations. The 35 dB example is
a small regression case, not a measured receive threshold.

## How the example uses the API

`generate` builds one word with `ale_build_sounding`, renders eight repetitions
with `render_ale_playback_into`, and writes blocks through `WavSpool`. Sample
and symbol storage has fixed static capacity for that transmission; there is
no growing sample vector. `check` opens `WavSource`, feeds bounded blocks into
`Ale2GReceiveStream`, and counts accepted words in its sink. The receiver is
static so its working storage does not consume the caller's stack. The WAV
reader, writer and C++ file paths remain host utilities and may allocate.

`tests/test_ale_offline.py` exercises the generated PCM24 file, an identity
render, seeded noise, a wrong expected address, invalid input files and
arguments, and refusal to overwrite an existing output. All input is generated
by the test. These checks require no recording archive and no hardware.
