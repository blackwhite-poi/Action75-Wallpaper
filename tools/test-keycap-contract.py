"""Portable negative controls for the paired harness; not a renderer test."""
import copy
import unittest
from keycap_contract import (assert_cadence, assert_comparable, assert_effective,
                             assert_key_response, assert_transition, quantiles)


class EvidenceTests(unittest.TestCase):
    def setUp(self):
        self.static = {"frames": 0, "peak": 0}
        self.animated = {"frames": 120, "peak": 45}
        self.before = {"playerPid": 3, "packId": "keycap-glow", "nativeWorkerPid": 8,
                       "packSettingsRevision": 2, "framesRendered": 40}
        self.after = dict(self.before, outputReady=True, restoringWallpaper=False, error=None,
                          outputWidth=1600, outputHeight=600, framesRendered=42, nativeWorkerPid=9)
        self.sample = {"accepted": 1, "firstFrame": 42, "beforeFrame": 40, "capturedFrame": 43,
                       "milliseconds": 15.0, "localPeak": 72, "remotePeak": 0,
                       "centerGain": 30, "remoteCenterGain": 0, "outsidePeak": 0, "animated": False}
        self.run = {"packId": "keycap-glow", "packDigest": "abc", "size": [1920,720],
                    "hardware": True, "adapter": "Intel", "adapterLuid": 3,
                    "renderer": "D3D12/NativePlugin", "executionMode": "ordinary", "fpsLimit": 60,
                    "keySequence": ["KeyA","Fn"], "sampleCount": 10, "sourceRevision": "baseline",
                    "binaryDigests": {"Action75Native.exe":"abc"}, "effective": {"flowSpeed":0.0}}

    def test_contract_accepts_good(self):
        assert_cadence(self.static, self.animated)
        assert_transition(self.before, self.after, (1600,600))
        assert_key_response(self.sample)
        assert_effective({"flowSpeed":0}, {"flowSpeed":0.0})
        assert_comparable(self.run, dict(self.run, sourceRevision="other",
                                          binaryDigests={"Action75Native.exe":"def"}))

    def test_effective_wrong_flow(self):
        with self.assertRaises(AssertionError):
            assert_effective({"flowSpeed":0}, {"flowSpeed":0.45})
        with self.assertRaises(AssertionError):
            assert_effective({"flowSpeed":0.45}, {"flowSpeed":0})
        with self.assertRaises(AssertionError):
            assert_effective({"flowSpeed":0}, {})
        with self.assertRaises(AssertionError):
            assert_effective({"flowSpeed":0}, {"flowSpeed":False})

    def test_pair_wrong_flow(self):
        with self.assertRaisesRegex(AssertionError, "effective profile"):
            assert_comparable(self.run, dict(self.run, effective={"flowSpeed":0.45}))

    def test_altered_conditions(self):
        for key, value in (("packDigest","wrong"), ("size",[960,360]), ("hardware",False),
                           ("adapterLuid",8), ("renderer","D3D11"), ("executionMode","sandbox"),
                           ("fpsLimit",30), ("keySequence",["Space"]), ("sampleCount",1)):
            with self.subTest(key=key), self.assertRaises(AssertionError):
                assert_comparable(self.run, dict(self.run, **{key:value}))

    def test_resize_missing_frame_even_if_reused(self):
        changed = dict(self.after, nativeWorkerPid=8)
        assert_transition(self.before, changed, (1600,600), worker_policy="reuse")
        with self.assertRaises(AssertionError):
            assert_transition(self.before, changed, (1600,600)) # default original route contract
        for key, value in (("framesRendered",40), ("packId","other"), ("outputReady",False),
                           ("restoringWallpaper",True), ("outputHeight",720), ("packSettingsRevision",3),
                           ("error","driver"), ("playerPid",6), ("nativeWorkerPid",0)):
            with self.subTest(key=key), self.assertRaises(AssertionError):
                assert_transition(self.before,dict(changed, **{key:value}), (1600,600),worker_policy="either")
        with self.assertRaises(AssertionError):
            assert_transition(self.before,self.after,(1600,600),worker_policy="reuse")

    def test_key_negative_controls(self):
        for key,value in (("accepted",0), ("firstFrame",40), ("capturedFrame",41),
                          ("milliseconds",float("nan")),("milliseconds",-1), ("localPeak",0),("remotePeak",72),
                          ("centerGain",0),("remoteCenterGain",28),("outsidePeak",12)):
            with self.subTest(key=key), self.assertRaises(AssertionError):
                assert_key_response(dict(self.sample, **{key:value}))

    def test_cadence_negative_controls(self):
        with self.assertRaises(AssertionError):
            assert_cadence({"frames":1,"peak":0},self.animated)
        with self.assertRaises(AssertionError):
            assert_cadence(self.static,{"frames":120,"peak":0})
        with self.assertRaises(AssertionError):
            assert_cadence(self.static,{"frames":0,"peak":45})

    def test_quantiles(self):
        self.assertEqual(quantiles(list(range(1,21))), {"count":20,"p50":10.5,"p95":19})
        for values in ([], [float("nan")], [-1]):
            with self.assertRaises(AssertionError):
                quantiles(values)


if __name__ == "__main__":
    unittest.main(verbosity=2)
