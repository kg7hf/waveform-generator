<!-- SPDX-License-Identifier: GPL-3.0-only -->
<!-- SPDX-FileCopyrightText: 2026 Paul R. Decker -->

# Offline M110 transmit and receive tools

These optional host tools generate serial-tone M110A/B audio and decode WAV
captures through the installed modem core. The transmitter and receiver are
existing application tools, packaged here so corpus generation and scoring do
not require another source checkout. No modem algorithm is implemented in the
waveform generator. This is the serial-tone waveform, not 110B Appendix C.

## Build

Install a reviewed ModemCore 0.3 package with `M110_BODY_RECEIVER_CIR_ENGINE=ON`
and `M110_CW_TONE_CANCELLER=ON`, then configure this repository:

```sh
cmake -S . -B build/m110-tools -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DWFG_BUILD_M110_TOOLS=ON -DCMAKE_PREFIX_PATH=/path/to/modem-core/install
cmake --build build/m110-tools --target m110_tx_to_pcm m110_app_decode --parallel 2
```

The executables are under `build/m110-tools/host/render/m110-tools` (with `.exe`
on Windows). `WFG_BUILD_M110_TOOLS` defaults to `OFF`; the ordinary generator
build does not require ModemCore. The optional build fails at configure time if
its required receive engines are unavailable. It does not search sibling source
folders, fetch private dependencies, or enable different engines silently.

## Generate a known transmission

```sh
m110_tx_to_pcm 600 long reference.wav --file payload.bin
m110_tx_to_pcm --bits 16 1200 short legacy.wav --file payload.bin
```

The first two positional arguments select the information rate and interleave.
Rates are 75, 150, 300, 600, 1200, 2400 and 4800 bit/s; interleave names are
`long`, `short` and `zero`. Core mode validation decides which combinations are
legal; 4800 uses `zero`. The final argument can also be a text message instead of
`--file payload.bin`. Files are binary payloads, not encoded bit strings.

A `.wav` output is 48 kHz mono PCM24 by default. `--bits 16` selects PCM16.
A `.pcm` output is raw little-endian PCM16 unless `--bits 24` is supplied.
WAV output includes one second of trailing silence. The printed waveform-sample
count excludes that tail; the WAV data length includes it. The status line also
reports the number of body blocks. The CLI exits 0 after writing successfully,
2 for invalid arguments, and 1 for generation or file errors. Output paths are
written directly; the corpus driver owns its stronger overwrite protections.

## Decode and compare a capture

```sh
m110_app_decode reference.wav --engine siso --expect-file payload.bin \
  --maximum-payload-octets 4096
m110_app_decode reference.wav --engine adaptive --expect-file payload.bin \
  --maximum-payload-octets 4096
```

Input is a 48 kHz mono PCM16, PCM24 or IEEE float32 WAV. `--engine siso` is the
default application profile: streaming acquisition supplies the half-symbol
burst to the core's whole-burst turbo decoder. It uses four turbo iterations,
channel re-estimation and its existing EOM/delivery rules. `--engine adaptive`
delivers the streaming receiver's adaptive DFE/Viterbi copy. Selecting `siso`
does not substitute the core's separate buffered serial-burst API.

`--expect-file` supplies reference bytes for comparison; ordinary decoding does
not use those bytes to recover the signal. Additional diagnostic options,
including explicit reference-assisted experiments, remain in the imported CLI;
they are not enabled by these commands or by the default corpus. Such experiments
must be reported separately from unaided receiver results.

`--maximum-payload-octets` caps delivered payload. The report includes capture
settings, each acquired burst's detected mode, payload bytes, EOM status and
comparison counts, followed by stream and final summaries. BER compares received
bytes against the reference; missing bytes are reported separately and must not
be read as correct bits. The corpus scorer records mode and EOM independently.

With a reference file, exit 0 means the required exact-payload count and clipping
budget passed. Exit 1 can mean either a completed measured failure or an
operational failure; a scorer must require the complete result trailer and check
explicit runtime errors before accepting it as a measured result. Exit 2 reports
invalid arguments. A crash or a truncated report is not a channel measurement.
The unchanged CLI includes an optional `--receiver live` path; the initial corpus
smoke exercises the default whole-burst application path, not every diagnostic
option or live scheduling condition.

## Source and validation boundary

The release preparation tracks the authoritative source revisions and selected
files in its private import manifest. Public builds use only the sources shipped
here and the installed core. Imports preserve `modem_app` and `campaign_tools`
namespaces. Packaging changes are local include paths, GPL and
author notices, public-facing comments/help, formatting, and the generator's
critical-error handler at process entry. Decoder scheduling, arithmetic, payload
selection and CLI diagnostics retain their source behavior. Future corrections
belong in the authoritative sources first and should be imported together.

These are offline application tools: they may allocate for captures and payloads,
use files and run completion threads. They are not embedded sample-path code.
Build warnings, source formatting/error-style checks and the host-main inventory
apply. The existing generator complexity and bool-return ratchets do not include
`host/tools`; this import does not claim a new complexity or legacy API migration.
Focused corpus tests use generated payloads and generated channels. Their results
are software regressions, not waveform conformance or RF performance claims.
