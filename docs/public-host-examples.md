<!-- SPDX-License-Identifier: GPL-3.0-only -->
<!-- SPDX-FileCopyrightText: 2026 Paul R. Decker -->

# Host examples for ALE and M110

The host tools can generate or accept a WAV, apply repeatable channel
impairments, and inspect the result without a radio. The generator does not
implement a second modem. The modem examples use the public ModemCore code.

| Work | Entry point | Current boundary |
| --- | --- | --- |
| Generate and recover a short 2G ALE sounding | [Offline ALE example](../examples/modem-core-ale/README.md) | Installed M141 package; 48 kHz mono WAVs; generated TWAS example only. |
| Produce an M110 serial-tone burst | [M110 encoder adapter](../examples/modem-core-encoder/README.md) | 75 through 2400 bit/s short/long interleave and 4800Z; no high-rate Appendix C encoder claim. |
| Generate and score a small M110 corpus | [Corpus and scoring](modules/corpus-rendering-and-scoring.md) | Optional installed-core command tools; generated serial-tone references and explicit SISO/adaptive results. |
| Mix several interfering stations | [Chain renderer](modules/signal-lab-chain.md) | Existing C++ channel engine, one impairment history per station, explicit level references. |
| Build and test host tools | [Build and dependencies](modules/build-and-dependencies.md), [testing](testing.md) | Host checks are distinct from player board qualification and external recording replay. |

The public ModemCore source includes the M141 (2G ALE) component and the M110A
receiver needed by these examples. Build and install the package below before
enabling the optional integrations. Their options still default to `OFF`; the
rest of the generator, including the chain renderer, needs no ModemCore package.

The ALE example is optional and uses an installed package. The existing M110
adapter is a separate optional source integration. Neither is fetched silently.
Both keep their decoder/encoder implementation in ModemCore.

The corpus/scoring tools are an optional installed-package integration with an
explicit transmit/decode command contract. Radio control and USB simulator
extensions remain separate work. Existing public player sources and their pinned
submodules remain available; this host update does not qualify a firmware image
or a physical radio path.

Some existing full-suite replay checks require the exact external Image A CUT
fixture described in the testing documentation. Generated substitute data does
not satisfy that prerequisite. The new ALE and chain tests generate their own
input, so they can run without that fixture. A focused passing test list should
not be presented as a full-suite result.

## Install the public ModemCore package

Use this public source revision for the compatible 2G ALE and M110 serial-tone
package. Run these commands from the generator repository root:

```sh
git clone https://github.com/kg7hf/modem-core.git build/public-modem-core
git -C build/public-modem-core checkout 304026bcfe2a0884f365205920c5c71ba95e5aa2
```

Follow that revision's [package build and installation guide](https://github.com/kg7hf/modem-core/blob/304026bcfe2a0884f365205920c5c71ba95e5aa2/docs/ale/packages.md).
Build the core and generator with the same C++23 compiler and runtime, then pass
the core's install prefix as `CMAKE_PREFIX_PATH` in the example commands.
The ALE example requires component `M141`. The corpus tools require `M110A`,
`M110_BODY_RECEIVER_CIR_ENGINE=ON` and `M110_CW_TONE_CANCELLER=ON`.
These are source-package instructions, not a prebuilt binary download or a claim
that other modem families are available. The core's [testing guide](https://github.com/kg7hf/modem-core/blob/304026bcfe2a0884f365205920c5c71ba95e5aa2/docs/testing.md)
explains its own tests separately from the generator's integration checks.
