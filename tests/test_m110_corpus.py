#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# SPDX-FileCopyrightText: 2026 Paul R. Decker
"""Generated-data reference, scoring and corpus contract tests."""
import contextlib
import io
import json
import tempfile
import unittest
from pathlib import Path
import sys
from unittest.mock import patch
import numpy as np
ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "host"))
import corpus
import m110_reference
import m110_score
from signal_lab import FS
from signal_lab.render import RenderError, render
from signal_lab.wav_io import read_float, sha256_file, write_pcm16, write_pcm24

class Pn11Tests(unittest.TestCase):
    def test_known_prefix_and_period(self):
        data = m110_reference.pn11_payload(4200)
        self.assertEqual(data[:6].hex(), "80301e0cc7fb")
        self.assertEqual(data[:2047], data[2047:4094])




class FramingTests(unittest.TestCase):
    def test_predicted_samples_match_measured_transmitter(self):
        # Measured with m110_tx_to_pcm on 2026-09-06 (waveform samples + 48000 trailing silence).
        cases = {(600, "long", 1000): 921600, (600, "long", 1): 460800, (300, "short", 1): 86400,
                 (300, "short", 100): 201600, (300, "short", 1000): 1353600, (1200, "short", 1000): 374400,
                 (300, "long", 1000): 1612800, (1200, "long", 1000): 691200, (600, "short", 1000): 691200}
        for (rate, interleave, payload), waveform in cases.items():
            _preamble, _blocks, total = m110_reference.predicted_samples(rate, interleave, payload)
            self.assertEqual(total, waveform + FS, (rate, interleave, payload))

    def test_duration_sizing_lands_near_target(self):
        for rate in (300, 600, 1200):
            for interleave in ("long", "short"):
                payload = m110_reference.payload_bytes_for_duration(rate, interleave, 120.0)
                _p, _b, total = m110_reference.predicted_samples(rate, interleave, payload)
                self.assertTrue(112 <= total / FS <= 122, (rate, interleave, total / FS))


class ScoreParserTests(unittest.TestCase):
    LOG = """capture=x.wav samples=969600 peak=-1.3_dBFS clipped_samples=140 engine=siso anchor=earliest
burst=0 start=0.000 timing=streaming correlation=0.8370 frequency_offset_hz=-2.09 preamble_symbol=0 detected_segment=4796 countdown=13 first_body_symbol=11516 supporting_segments=17 mode=600/long
  training_frequency_hz=-2.11
  payload_hex=00112233
  stream_release=none stream_faults=0 stream_eom_found=1 stream_blocks=3 stream_bytes=4 stream_bit_errors=0 stream_exact=1
  eom=found eom_bit_errors=0
  exact_payload=yes expected_bytes=4 received_bytes=4 bit_errors=0 compared_bits=32 missing_bytes=0
stream_summary blocks=4440 bursts_completed=1 loss_of_lock=0 missing_eom=0 discontinuities=0 frontend_clipped=140
summary decoded_bursts=1 exact_payloads=1 required_exact_payloads=1 clipped_samples=140 maximum_clipped_samples=1000 audio_quality=pass
"""

    def test_parse_and_flatten(self):
        record = m110_score.parse_decoder_output(self.LOG)
        flat = m110_score.flatten(record, 4, bytes.fromhex("00112233"))
        self.assertTrue(flat["acquired"] and flat["complete_message"] and flat["eom_detected"])
        self.assertEqual((flat["mode_detected"], flat["interleaver_detected"]), (600, "long"))
        self.assertEqual(flat["ber"], 0.0)
        self.assertEqual(flat["clipped_samples"], 140)
        self.assertEqual(flat["training_frequency_hz"], -2.11)
        self.assertEqual(flat["alignment"]["correct_prefix_bytes"], 4)

    def test_alignment_detects_shift(self):
        expected = bytes(range(256)) * 4
        received = expected[:100] + expected[105:]  # five bytes vanished at offset 100
        diag = m110_score.alignment_diagnostics(received.hex(), expected)
        self.assertEqual(diag["first_mismatch_byte"], 100)
        self.assertEqual(diag["tail_best_shift_bytes"], 5)
        self.assertTrue(diag["tail_realigned"])


class CorpusRecoveryTests(unittest.TestCase):
    def test_score_cache_and_record_use_actual_wav_for_both_sidecar_schemas(self):
        with tempfile.TemporaryDirectory() as temp:
            temp = Path(temp)
            decoder = temp / "decoder.exe"
            decoder.write_bytes(b"fixed decoder identity")
            payload = temp / "payload.bin"
            payload.write_bytes(bytes.fromhex("00112233"))
            for artifact_key in ("wav", "output"):
                with self.subTest(sidecar_schema=artifact_key):
                    wav = temp / (artifact_key + ".wav")
                    wav.write_bytes(b"first WAV")
                    sidecar = {"test_id": artifact_key, "mode": "600L", artifact_key: {"sha256": sha256_file(wav)}}
                    expected = {"path": str(payload)}
                    if artifact_key == "wav":
                        sidecar.update(kind="reference_perfect", payload=expected)
                    else:
                        sidecar.update(source_reference={"payload": expected, "mode": "600L"},
                                       tags={"family": "noise"})
                    wav.with_suffix(".json").write_text(json.dumps(sidecar), encoding="utf-8")
                    with patch("m110_score.run_decoder", return_value=([], 0, 0.0, ScoreParserTests.LOG)) as run, \
                            contextlib.redirect_stdout(io.StringIO()):
                        first = corpus.stage_score([wav], decoder, ["siso"], 1, False)
                        self.assertEqual(run.call_count, 1)
                        unchanged = corpus.stage_score([wav], decoder, ["siso"], 1, False)
                        self.assertEqual(run.call_count, 1)
                        self.assertEqual(first, unchanged)
                        wav.write_bytes(b"regenerated WAV")
                        sidecar[artifact_key]["sha256"] = sha256_file(wav)
                        wav.with_suffix(".json").write_text(json.dumps(sidecar), encoding="utf-8")
                        regenerated = corpus.stage_score([wav], decoder, ["siso"], 1, False)
                        self.assertEqual(run.call_count, 2)
                        self.assertEqual(regenerated["siso"][0]["wav_sha256"], sha256_file(wav))
                        # Changed input bytes must also invalidate a cache when its sidecar is stale.
                        wav.write_bytes(b"replaced WAV with stale sidecar")
                        replaced = corpus.stage_score([wav], decoder, ["siso"], 1, False)
                        self.assertEqual(run.call_count, 3)
                        self.assertEqual(replaced["siso"][0]["wav_sha256"], sha256_file(wav))

    def test_verify_reports_missing_cases_and_mismatches(self):
        with tempfile.TemporaryDirectory() as temp, contextlib.redirect_stdout(io.StringIO()):
            temp = Path(temp)
            write_pcm16(temp / "src.wav", np.full(128, 0.25))
            scenario = {"test_id": "present", "source": {"path": "src.wav"}, "source_gain_db": 0}
            output = temp / "present.wav"
            sidecar = render(scenario, output, base_dir=temp)
            present = (scenario, output)
            missing = (dict(scenario, test_id="missing"), temp / "missing.wav")
            self.assertEqual(corpus.stage_verify([present], 1), [])
            self.assertEqual(corpus.stage_verify([present, missing], 1), ["missing"])
            sidecar["output"]["pcm"]["sha256"] = "incorrect digest"
            output.with_suffix(".json").write_text(json.dumps(sidecar), encoding="utf-8")
            self.assertEqual(corpus.stage_verify([present], 1), ["present"])

    def test_verify_requires_the_retained_wav_and_its_recorded_bytes(self):
        with tempfile.TemporaryDirectory() as directory, contextlib.redirect_stdout(io.StringIO()):
            root=Path(directory); write_pcm16(root / "source.wav",np.full(128,0.1))
            scenario={"test_id":"retained","source":{"path":"source.wav"},"source_gain_db":0}
            output=root / "retained.wav"
            render(scenario,output,base_dir=root)
            original=output.read_bytes()
            output.unlink()
            self.assertEqual(corpus.stage_verify([(scenario,output)],1),["retained"])
            output.write_bytes(b"changed WAV")
            self.assertEqual(corpus.stage_verify([(scenario,output)],1),["retained"])
            output.write_bytes(original)
            self.assertEqual(corpus.stage_verify([(scenario,output)],1),[])

    def test_verify_missing_corpus_fails_command_and_empty_plan_is_rejected(self):
        with tempfile.TemporaryDirectory() as temp, contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(corpus.main(["--root", temp, "--stage", "verify"]), 4)
        with self.assertRaisesRegex(RenderError, "no scenarios"):
            corpus.stage_verify([], 1)



class ScoringBoundaryTests(unittest.TestCase):
    def test_completed_miss_is_distinct_from_runtime_or_contract_failure(self):
        good = ScoreParserTests.LOG
        miss = good.replace("exact_payload=yes", "exact_payload=no").replace("bit_errors=0 compared_bits=32", "bit_errors=1 compared_bits=32").replace("exact_payloads=1 required", "exact_payloads=0 required")
        for code, text, measured in ((0, good, True), (1, miss, True), (1, good, False),
                (2, good, False), (-9, good, False), (1, good.split("summary decoded")[0], False),
                (0, good + "process_audio_block failed at block 7", False),
                (0, good + "abort_burst failed: device", False),
                (0, good.replace("audio_quality=pass", "audio_quality=fail"), False)):
            with self.subTest(code=code, suffix=text[-55:]):
                error = m110_score.observation_error(code, text, m110_score.parse_decoder_output(text), "siso")
                self.assertEqual(error is None, measured)

    def test_primary_ber_never_realigns_or_counts_missing_bits_as_received(self):
        cases = [("00112232", 1, 32, 0, 0, 1 / 32), ("0011", 0, 16, 2, 0, 0.0),
                 ("0011223344", 0, 32, 0, 1, 0.0)]
        expected = bytes.fromhex("00112233")
        for payload, errors, bits, missing, extra, ber in cases:
            text = ScoreParserTests.LOG.replace("payload_hex=00112233", "payload_hex=" + payload)
            text = text.replace("exact_payload=yes expected_bytes=4 received_bytes=4 bit_errors=0 compared_bits=32 missing_bytes=0",
                    f"exact_payload=no expected_bytes=4 received_bytes={len(payload)//2} bit_errors={errors} compared_bits={bits} missing_bytes={missing}")
            flat = m110_score.flatten(m110_score.parse_decoder_output(text), 4, expected)
            self.assertEqual((flat["ber"], flat["undelivered_bits"], flat["extra_bytes"]), (ber, missing * 8, extra))
            self.assertFalse(flat["complete_message"])
        empty = m110_score.flatten(m110_score.parse_decoder_output(""), 4, expected)
        self.assertIsNone(empty["ber"])
        self.assertEqual(empty["undelivered_bits"], 32)

    def test_cache_tracks_payload_controls_and_contract(self):
        with tempfile.TemporaryDirectory() as directory, contextlib.redirect_stdout(io.StringIO()):
            root = Path(directory); wav = root / "sample.wav"; decoder = root / "decoder"; payload = root / "payload.bin"
            wav.write_bytes(b"same WAV"); decoder.write_bytes(b"same decoder"); payload.write_bytes(bytes.fromhex("00112233"))
            wav.with_suffix(".json").write_text(json.dumps({"mode":"600L", "payload":{"path":str(payload)}}))
            with patch("m110_score.run_decoder", return_value=([],0,0.0,ScoreParserTests.LOG)) as run:
                first = corpus.stage_score([wav],decoder,["siso"],1,False)
                corpus.stage_score([wav],decoder,["siso"],1,False)
                self.assertEqual(run.call_count,1)
                payload.write_bytes(b"abcd")
                second = corpus.stage_score([wav],decoder,["siso"],1,False)
                self.assertEqual(run.call_count,2)
                self.assertNotEqual(first["siso"][0]["request"], second["siso"][0]["request"])
            base, *_ = m110_score.score_request(decoder,wav,"siso")
            for options in ({"maximum_payload_octets":8192}, {"extra_args":["--anchor","acquired"]}):
                other, *_ = m110_score.score_request(decoder,wav,"siso",**options)
                self.assertNotEqual(base,other)
            for args in (["--expect-file","elsewhere"], ["--engine=adaptive"], ["--maximum-payload-octets","1"], ["--receiver","live"]):
                with self.assertRaisesRegex(ValueError,"cannot replace"):
                    m110_score.score_request(decoder,wav,"siso",args)
            with self.assertRaisesRegex(ValueError,"truth-assisted"):
                m110_score.score_request(decoder,wav,"siso",["--genie-da-ce"])
            with patch("m110_score.run_decoder", return_value=([],2,0.0,ScoreParserTests.LOG)):
                with self.assertRaisesRegex(RuntimeError,"did not complete"):
                    corpus.stage_score([wav],decoder,["siso"],1,True)
            saved=json.loads(wav.with_suffix(".siso.score.json").read_text())
            self.assertEqual(saved["status"],"tool_error")
            self.assertFalse(saved["result"]["complete_message"])

    def test_extra_options_exclude_file_writes_and_check_arity_and_values(self):
        for arguments in (["--json","output.json"], ["--conditioned-out","input.wav"],
                ["--anchor=earliest"], ["--anchor"], ["--anchor","strongest"],
                ["--turbo-iterations","0"], ["--eom-errors","33"], ["--minimum-exact","-1"],
                ["--anchor","earliest","--anchor","acquired"]):
            with self.subTest(arguments=arguments), self.assertRaises(ValueError):
                m110_score.validate_extra_args(arguments)
        m110_score.validate_extra_args(["--anchor","acquired","--turbo-iterations","3",
                                       "--eom-errors","2","--turbo-reestimate","off"])

    def test_batch_refuses_output_alias_to_another_input_before_decoding(self):
        with tempfile.TemporaryDirectory() as directory:
            root=Path(directory); decoder=root / "decoder"; decoder.write_bytes(b"decoder")
            payload=root / "payload.bin"; payload.write_bytes(bytes.fromhex("00112233"))
            first=root / "first.wav"; first.write_bytes(b"first input")
            second=first.with_suffix(".siso.score.json"); second.write_bytes(b"second input")
            with patch("m110_score.run_decoder") as run, contextlib.redirect_stderr(io.StringIO()):
                result=m110_score.main(["--decoder",str(decoder),"--expect-file",str(payload),str(first),str(second)])
            self.assertEqual(result,2)
            run.assert_not_called()
            self.assertEqual(second.read_bytes(),b"second input")
            self.assertFalse(first.with_suffix(".siso.decode.log").exists())

    def test_summary_rejects_replaced_decoder_and_incomplete_scores(self):
        spec=corpus.load_spec(ROOT / "corpus/public-smoke.json")
        with tempfile.TemporaryDirectory() as directory, contextlib.redirect_stdout(io.StringIO()):
            root=Path(directory); decoder=root / "decoder"; decoder.write_bytes(b"old decoder")
            wav=root / "reference.wav"; wav.write_bytes(b"wav")
            payload=root / "payload.bin"; payload.write_bytes(bytes.fromhex("00112233"))
            wav.with_suffix(".json").write_text(json.dumps({"payload":{"path":str(payload)}}))
            with patch("m110_score.run_decoder",return_value=([],0,0.0,ScoreParserTests.LOG)):
                score=m110_score.score_one(decoder,wav,"siso",(),payload)
            decoder.write_bytes(b"replacement decoder")
            with patch("corpus.all_wavs",return_value=[wav]):
                with self.assertRaisesRegex(ValueError,"stale score"):
                    corpus.stage_summary(spec,root,[],{"siso":[score]},["siso"])
                with self.assertRaisesRegex(ValueError,"every planned WAV"):
                    corpus.stage_summary(spec,root,[],{"siso":[]},["siso"])
            self.assertFalse((root / "manifests").exists())

    def test_summary_refuses_stale_generation_metadata_after_fresh_scoring(self):
        spec=corpus.load_spec(ROOT / "corpus/public-smoke.json")
        with tempfile.TemporaryDirectory() as directory:
            root=Path(directory); decoder=root / "decoder"; decoder.write_bytes(b"decoder")
            wav=root / "reference.wav"; write_pcm24(wav,np.full(128,0.1))
            payload=root / "payload.bin"; payload.write_bytes(bytes.fromhex("00112233"))
            side={"kind":"reference_perfect", "payload":{"path":str(payload)},
                  "wav":{"sha256":sha256_file(wav),"samples":128,"duration_seconds":128/FS}}
            wav.with_suffix(".json").write_text(json.dumps(side))
            write_pcm24(wav,np.full(144,0.2))
            with patch("m110_score.run_decoder",return_value=([],0,0.0,ScoreParserTests.LOG)):
                score=m110_score.score_one(decoder,wav,"siso",())
            self.assertEqual(score["wav_sha256"],sha256_file(wav))
            with patch("corpus.all_wavs",return_value=[wav]):
                with self.assertRaisesRegex(ValueError,"stale artifact metadata"):
                    corpus.stage_summary(spec,root,[],{"siso":[score]},["siso"])
            self.assertFalse((root / "manifests").exists())

    def test_corpus_preflight_preserves_payload_and_spec_before_manifest_write(self):
        spec=corpus.load_spec(ROOT / "corpus/public-smoke.json")
        with tempfile.TemporaryDirectory() as directory:
            root=Path(directory); decoder=root / "decoder"; decoder.write_bytes(b"decoder")
            wav=root / "reference.wav"; wav.write_bytes(b"wav")
            payload=root / "manifests/corpus-manifest.json"; payload.parent.mkdir(); payload.write_bytes(bytes.fromhex("00112233"))
            wav.with_suffix(".json").write_text(json.dumps({"payload":{"path":str(payload)}}))
            with patch("m110_score.run_decoder",return_value=([],0,0.0,ScoreParserTests.LOG)):
                score=m110_score.score_one(decoder,wav,"siso",())
            with patch("corpus.all_wavs",return_value=[wav]):
                with self.assertRaisesRegex(ValueError,"aliases"):
                    corpus.stage_summary(spec,root,[],{"siso":[score]},["siso"])
            self.assertEqual(payload.read_bytes(),bytes.fromhex("00112233"))
            self.assertFalse((root / "manifests/summary.json").exists())
            with self.assertRaisesRegex(ValueError,"aliases"):
                corpus.preflight_outputs(spec,root,corpus.plan(spec,root),["siso"],[payload])

    def test_summary_cannot_replace_a_sidecar_or_decoder(self):
        with tempfile.TemporaryDirectory() as directory:
            root=Path(directory); wav=root / "sample.wav"; wav.write_bytes(b"wav")
            payload=root / "payload.bin"; payload.write_bytes(bytes.fromhex("00112233"))
            decoder=root / "decoder.json"; decoder.write_bytes(b"decoder")
            side=wav.with_suffix(".json"); side.write_text(json.dumps({"payload":{"path":str(payload)}}))
            original=side.read_bytes()
            with patch("m110_score.run_decoder",return_value=([],0,0.0,ScoreParserTests.LOG)):
                score=m110_score.score_one(decoder,wav,"siso",())
            for target in (side,decoder):
                with self.assertRaisesRegex(ValueError,"aliases"):
                    m110_score.write_summary([score],root / "not-written.csv",target)
                self.assertFalse((root / "not-written.csv").exists())
            self.assertEqual(side.read_bytes(),original)
            self.assertEqual(decoder.read_bytes(),b"decoder")

    def test_missing_planned_wav_or_failed_future_cannot_be_omitted(self):
        spec=corpus.load_spec(ROOT / "corpus/public-smoke.json")
        with tempfile.TemporaryDirectory() as directory, contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            root=Path(directory); decoder=root / "decoder"; decoder.write_bytes(b"decoder")
            with self.assertRaisesRegex(FileNotFoundError,"planned WAVs"):
                corpus.all_wavs(spec,root,corpus.plan(spec,root))
            wav=root / "present.wav"; wav.write_bytes(b"wav")
            with patch("m110_score.score_one",side_effect=OSError("launch failed")):
                with self.assertRaisesRegex(RuntimeError,"did not complete"):
                    corpus.stage_score([wav],decoder,["siso"],1,False)

    def test_reference_gate_requires_mode_eom_and_successful_run(self):
        spec=corpus.load_spec(ROOT / "corpus/public-smoke.json")
        with tempfile.TemporaryDirectory() as directory, contextlib.redirect_stdout(io.StringIO()):
            root=Path(directory); decoder=root / "decoder"; decoder.write_bytes(b"decoder")
            base={"test_id":"reference", "mode":"600L", "family":"reference", "severity":None,"engine":"siso", "wav":"x", "decode_time_s":0,
                  "status":"measured", "exit_code":0, "result":m110_score.flatten(m110_score.parse_decoder_output(ScoreParserTests.LOG),4)}
            for changes, result_changes in (({},{}), ({"exit_code":1},{}), ({},{"eom_detected":False}), ({},{"interleaver_detected":"short"})):
                score=dict(base,**changes,result=dict(base["result"],**result_changes))
                with patch("m110_score.score_one",return_value=score):
                    failures=corpus.stage_validate(spec,root,decoder,1,["600L"])
                    self.assertEqual(bool(failures),bool(changes or result_changes))


class ReferenceBoundaryTests(unittest.TestCase):
    def test_current_and_legacy_tx_reports_validate_actual_framing(self):
        from types import SimpleNamespace
        with tempfile.TemporaryDirectory() as directory:
            root=Path(directory); tx=root / "tx"; tx.write_bytes(b"transmitter")
            master, payloads=m110_reference.write_payloads(root / "payload", [1])
            _p, blocks, total=m110_reference.predicted_samples(600,"short",1)
            samples=np.zeros(total); samples[:total-FS]=0.1
            for spelling in ("Hz", "Hz, 24-bit"):
                out=root / ("legacy.wav" if spelling=="Hz" else "current.wav")
                produced = []
                def produce(argv, **_kwargs):
                    writer = write_pcm16 if spelling == "Hz" else write_pcm24
                    writer(Path(argv[3]),samples)
                    produced.append(Path(argv[3]).read_bytes())
                    return SimpleNamespace(returncode=0,stdout=f"wrote {total-FS} waveform samples at {FS} {spelling} ({blocks} body blocks)",stderr="")
                with patch("m110_reference.subprocess.run",side_effect=produce):
                    side=m110_reference.generate(tx,"600S",out,payloads[1],1,10,master)
                self.assertTrue(side["framing"]["prediction_matches"])
                self.assertEqual(side["wav"]["sample_rate_hz"],FS)
                if spelling == "Hz":
                    retained = out.with_suffix(".producer-pcm16.wav")
                    self.assertEqual(retained.read_bytes(),produced[0])
                    np.testing.assert_array_equal(read_float(out)[0],read_float(retained)[0])
                    self.assertIsNotNone(side["producer"]["original_pcm16"])
            with patch("m110_reference.subprocess.run", return_value=SimpleNamespace(returncode=0,stdout="wrote 1 waveform samples at 48000 Hz (1 body blocks)",stderr="")):
                with self.assertRaisesRegex(RuntimeError,"framing"):
                    m110_reference.generate(tx,"600S",out,payloads[1],1,10,master,overwrite=True)

    def test_payload_and_output_collisions_preserve_inputs(self):
        with tempfile.TemporaryDirectory() as directory:
            root=Path(directory); master,payloads=m110_reference.write_payloads(root / "payload",[4])
            payloads[4].write_bytes(b"mine")
            with self.assertRaisesRegex(FileExistsError,"existing payload differs"):
                m110_reference.write_payloads(root / "payload",[4])
            self.assertEqual(payloads[4].read_bytes(),b"mine")
            tx=root / "tx"; tx.write_bytes(b"tx")
            with self.assertRaisesRegex(ValueError,"aliases"):
                m110_reference.generate(tx,"600L",payloads[4],payloads[4],4,10,master,overwrite=True)
            self.assertEqual(payloads[4].read_bytes(),b"mine")
            wav=root / "x.wav"; wav.write_bytes(b"wav")
            wav.with_suffix(".siso.decode.log").hardlink_to(payloads[4])
            with self.assertRaisesRegex(ValueError,"unlinked"):
                m110_score.score_one(tx,wav,"siso",(),payloads[4])
            self.assertEqual(payloads[4].read_bytes(),b"mine")

    def test_unsafe_components_and_reference_sizes_are_rejected(self):
        spec=corpus.load_spec(ROOT / "corpus/public-smoke.json")
        spec["cases"][0]["name"]="../../outside"
        with self.assertRaisesRegex(ValueError,"safe corpus path"):
            corpus.plan(spec,Path("output"))
        for seconds in (0,-1,float("inf"),float("nan")):
            with self.assertRaisesRegex(ValueError,"finite and positive"):
                m110_reference.payload_bytes_for_duration(600,"long",seconds)
        with tempfile.TemporaryDirectory() as directory:
            output=Path(directory)/"not-created"
            with self.assertRaisesRegex(ValueError,"1..65536"):
                m110_reference.write_payloads(output,[0,65537])
            self.assertFalse(output.exists())

if __name__ == "__main__":
    unittest.main()
