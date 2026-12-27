"""Explicit execution choices for known, disposable regression fixtures only.

This calls the native authority; it never creates a policy file or computes
a substitute fingerprint. Real unconsented tests call the ordinary wire
directly and must fail/prompt before a Worker exists.
"""
import json
from pathlib import Path
import subprocess


def choose_fixture_mode(call, pack_id, mode="sandbox", *, trial_directory=None,
                        expect_external=True):
    if mode not in ("sandbox", "ordinary"):
        raise ValueError("Unknown test execution mode")
    fields = {"packId": pack_id}
    if trial_directory is not None:
        fields["trialDirectory"] = str(trial_directory)
    policy = call("getPackExecutionPolicy", **fields)
    if policy["packId"] != pack_id:
        raise AssertionError(policy)
    if policy["capability"] != "externalExecutable":
        if expect_external or policy["decision"] != "ordinary":
            raise AssertionError(f"Fixture was not classified as external: {policy}")
        return policy
    if len(policy["revisionDigest"]) != 64 or not policy["revision"]:
        raise AssertionError(policy)
    if policy["decision"] == mode:
        return policy
    if policy["decision"] not in ("needsDecision", "ordinary", "sandbox"):
        raise AssertionError(policy)
    approved = call("setPackExecutionPolicy", **fields, mode=mode,
                    revisionDigest=policy["revisionDigest"], revision=policy["revision"])
    for field in ("packId", "capability", "revisionDigest", "revision"):
        if approved[field] != policy[field]:
            raise AssertionError((policy, approved))
    if approved["decision"] != mode:
        raise AssertionError(approved)
    return approved


def offline_policy_call(binary, root, state):
    """Inspect/commit before an isolated preview or trial is started."""
    root, state = Path(root).resolve(), Path(state).resolve()

    def call(action, **fields):
        request = json.dumps(dict(action=action, **fields))
        result = subprocess.run(
            [binary, "--root", root, "--state-dir", state,
             "--execution-policy-command", request],
            cwd=root, stdin=subprocess.DEVNULL, capture_output=True,
            creationflags=subprocess.CREATE_NO_WINDOW, timeout=15)
        reply = json.loads(result.stdout.decode("utf-8-sig"))
        if result.returncode or not reply["ok"]:
            raise AssertionError(reply)
        return reply["result"]
    return call
