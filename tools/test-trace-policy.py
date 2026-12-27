"""Portable contract checks; actual route authority is exercised on Windows."""
import importlib.util
import json
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

ROOT=Path(__file__).resolve().parents[1]
spec=importlib.util.spec_from_file_location("trace",ROOT/"skills/action75-wallpaper-author/scripts/trace.py")
trace=importlib.util.module_from_spec(spec);spec.loader.exec_module(trace)


class TestPolicy(unittest.TestCase):
    def test_canonical_and_clone_layout_distinct(self):
        with tempfile.TemporaryDirectory() as d:
            src=Path(d)/"src";src.mkdir()
            for name in trace.NATIVE_COMPONENTS:
                (src/name).write_bytes(name.encode())
            pack=src/"pack";pack.mkdir()
            (pack/"manifest.json").write_text('{"id":"keycap-glow"}')
            official=Path(d)/"official";official.mkdir()
            external=Path(d)/"external";external.mkdir()
            for root,mode,folder in ((official,True,"keycap-glow"),(external,False,"candidate")):
                player,id=trace.stage_runtime(root,src/trace.NATIVE_COMPONENTS[0],pack,mode)
                self.assertEqual(id,"keycap-glow")
                self.assertEqual(player,root/"dist/Action75Native/Action75Native.exe")
                for name in trace.NATIVE_COMPONENTS:
                    self.assertEqual(trace.digest(src/name),trace.digest(player.with_name(name)))
                self.assertTrue((root/"wallpapers-native"/folder/"manifest.json").exists())
            self.assertFalse((external/"wallpapers-native/keycap-glow").exists())

    def test_missing_worker_and_escape_fail(self):
        with tempfile.TemporaryDirectory() as d:
            p=Path(d)
            (p/"manifest.json").write_text('{"id":"../escape"}')
            with self.assertRaises(ValueError):
                trace.stage_runtime(p,p/"nonexistent.exe",p)
            (p/"manifest.json").write_text('{"id":"safe"}')
            (p/trace.NATIVE_COMPONENTS[0]).write_bytes(b"not a real executable")
            with self.assertRaises(FileNotFoundError):
                trace.stage_runtime(p,p/trace.NATIVE_COMPONENTS[0],p)

    def call_policy(self, rows, mode):
        calls=[]
        def run(args,**kwargs):
            calls.append(json.loads(args[-1]))
            return subprocess.CompletedProcess(args,0,json.dumps({"ok":True,"result":rows[len(calls)-1]}).encode(),b"")
        with patch.object(trace.subprocess,"CREATE_NO_WINDOW",0,create=True), patch.object(trace.subprocess,"run",side_effect=run):
            return trace.execution_policy(Path("player.exe"),Path("."),Path("state"),"fixture",mode),calls

    def test_explicit_only(self):
        external={"packId":"fixture","capability":"externalExecutable","decision":"needsDecision",
                  "revisionDigest":"c"*64,"revision":"flat@identity"}
        with self.assertRaisesRegex(RuntimeError,"explicit"):
            self.call_policy([external],None)
        approved,calls=self.call_policy([external,dict(external,decision="sandbox")],"sandbox")
        self.assertEqual(approved["decision"],"sandbox")
        self.assertEqual(calls[1],{"action":"setPackExecutionPolicy","packId":"fixture","mode":"sandbox",
                                    "revisionDigest":"c"*64,"revision":"flat@identity"})
        with self.assertRaisesRegex(RuntimeError,"mismatch"):
            self.call_policy([external,dict(external,decision="sandbox",revisionDigest="d"*64)],"sandbox")
        result,calls=self.call_policy([dict(external,capability="official",decision="ordinary")],None)
        self.assertEqual(len(calls),1)
        self.assertEqual(result["capability"],"official")


if __name__=="__main__":
    unittest.main(verbosity=2)
