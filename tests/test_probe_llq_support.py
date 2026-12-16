# SPDX-License-Identifier: BSD-3-Clause
"""Offline tests for the EC2 probe's resource tracking."""

import json
import os
import signal
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

SCRIPTS = Path(__file__).resolve().parents[1] / "samples/httpreply-mc/scripts"
sys.path.insert(0, str(SCRIPTS))
import probe_llq_support as probe  # noqa: E402
import run_ec2_verification as deploy  # noqa: E402


class ProbeTests(unittest.TestCase):
    def test_cost_guard_and_timeout(self):
        product = {
            "terms": {
                "OnDemand": {
                    "term": {
                        "priceDimensions": {
                            "hour": {"unit": "Hrs", "pricePerUnit": {"USD": "0.10264"}}
                        }
                    }
                }
            }
        }
        response = json.dumps({"PriceList": [json.dumps(product)]})
        with patch.object(probe, "aws", return_value=(0, response, "")):
            self.assertAlmostEqual(probe.cost_guard(["c7a.large"], 720), 5.10264)
            with self.assertRaises(ValueError):
                probe.cost_guard(["c7a.large"], 721)
            with self.assertRaises(ValueError):
                probe.cost_guard(["c7a.large"], 60)

    def test_no_instance_is_not_termination_permission(self):
        def fake(args, timeout=120):
            if args[1] == "describe-instances":
                return 0, '{"Reservations": []}', ""
            return 254, "", "DryRunOperation"

        with patch.object(probe, "aws", side_effect=fake):
            self.assertFalse(probe.cleanup_permission_preflight())

    def test_cleanup_order_and_state_persistence(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "state.json"
            state = probe.ProbeState(path, token="token")
            for name, value in (
                ("instance", "i-123"),
                ("ami", "ami-123"),
                ("snapshot", "snap-123"),
            ):
                state.pending(name)
                state.created(name, value)
            calls = []

            def fake(args, timeout=120):
                calls.append(args[1])
                if args[1] == "describe-volumes":
                    return 0, '{"Volumes": []}', ""
                if args[1] == "describe-images":
                    return 0, '{"Images": []}', ""
                if args[1] == "describe-snapshots":
                    return 0, '{"Snapshots": []}', ""
                return 0, "", ""

            with (
                patch.object(probe, "aws", side_effect=fake),
                patch.object(probe, "wait_state", return_value="terminated"),
            ):
                state.cleanup()
            self.assertEqual(
                calls,
                [
                    "terminate-instances",
                    "describe-volumes",
                    "deregister-image",
                    "describe-images",
                    "delete-snapshot",
                    "describe-snapshots",
                ],
            )
            restored = probe.ProbeState(path, load=True)
            self.assertIsNone(restored.data["instance"])
            self.assertIsNone(restored.data["ami"])
            self.assertIsNone(restored.data["snapshot"])

    def test_invalid_describe_is_not_treated_as_clean(self):
        with patch.object(probe, "aws", return_value=(0, "{}", "")):
            with self.assertRaises(RuntimeError):
                probe.wait_resource_absent(["ec2", "describe-volumes"], "Volumes")

    def test_absent_resources_are_confirmed_on_recovery(self):
        with tempfile.TemporaryDirectory() as tmp:
            state = probe.ProbeState(Path(tmp) / "state.json", token="token")
            state.created("ami", "ami-123")
            state.created("snapshot", "snap-123")

            def fake(args, timeout=120):
                if args[1] == "deregister-image":
                    return 1, "", "InvalidAMIID.NotFound"
                if args[1] == "delete-snapshot":
                    return 1, "", "InvalidSnapshot.NotFound"
                if args[1] == "describe-images":
                    return 0, '{"Images": []}', ""
                if args[1] == "describe-snapshots":
                    return 0, '{"Snapshots": []}', ""
                raise AssertionError(args)

            with patch.object(probe, "aws", side_effect=fake):
                state.cleanup()
            self.assertIsNone(state.data["ami"])
            self.assertIsNone(state.data["snapshot"])

    def test_cleanup_failure_keeps_id_and_stops(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "state.json"
            state = probe.ProbeState(path, token="token")
            state.created("instance", "i-123")
            state.created("ami", "ami-123")
            with patch.object(
                probe, "retry_cleanup", side_effect=RuntimeError("denied")
            ) as request:
                with self.assertRaises(RuntimeError):
                    state.cleanup()
            self.assertEqual(request.call_count, 1)
            self.assertEqual(
                probe.ProbeState(path, load=True).data["instance"], "i-123"
            )

    def test_pending_recovery_by_tag(self):
        with tempfile.TemporaryDirectory() as tmp:
            state = probe.ProbeState(Path(tmp) / "state.json", token="token")
            state.pending("snapshot")
            response = json.dumps({"Snapshots": [{"SnapshotId": "snap-123"}]})
            with patch.object(probe, "aws", return_value=(0, response, "")):
                state.resolve_pending()
            self.assertEqual(state.data["snapshot"], "snap-123")
            self.assertIsNone(state.data["pending"])

    def test_signal_during_launch_records_and_cleans_instance(self):
        with tempfile.TemporaryDirectory() as tmp:
            evidence = Path(tmp)
            state = probe.ProbeState(evidence / "state.json", token="token")
            calls = []

            def fake(args, timeout=120):
                calls.append(args[1])
                if args[1] == "run-instances":
                    os.kill(os.getpid(), signal.SIGTERM)
                    return 0, "i-123", ""
                if args[1] == "describe-volumes":
                    return 0, '{"Volumes": []}', ""
                return 0, "", ""

            def handler(_signum, _frame):
                raise InterruptedError("signal")

            old = signal.signal(signal.SIGTERM, handler)
            try:
                with (
                    patch.object(probe, "aws", side_effect=fake),
                    patch.object(probe, "wait_state", return_value="terminated"),
                    patch.object(probe.signal, "alarm"),
                ):
                    with self.assertRaises(InterruptedError):
                        probe.probe("ami-123", "c7a.large", state, 720, evidence)
                    self.assertEqual(state.data["instance"], "i-123")
                    state.cleanup()
            finally:
                signal.signal(signal.SIGTERM, old)
            self.assertEqual(
                calls, ["run-instances", "terminate-instances", "describe-volumes"]
            )
            self.assertIsNone(state.data["instance"])

    def test_permission_probe_terminates_immediately(self):
        with tempfile.TemporaryDirectory() as tmp:
            evidence = Path(tmp)
            state = probe.ProbeState(evidence / "state.json", token="token")
            calls = []

            def fake(args, timeout=120):
                calls.append(args[1])
                if args[1] == "run-instances":
                    return 0, "i-123", ""
                if "--dry-run" in args:
                    return 254, "", "DryRunOperation"
                if args[1] == "describe-volumes":
                    return 0, '{"Volumes": []}', ""
                return 0, "", ""

            with (
                patch.object(probe, "aws", side_effect=fake),
                patch.object(probe, "wait_state", return_value="terminated"),
                patch.object(probe.signal, "alarm"),
                patch.object(probe.signal, "pthread_sigmask"),
            ):
                self.assertEqual(
                    probe.probe(
                        "ami-123", "t3.nano", state, 720, evidence, permission_only=True
                    ),
                    "permission-verified",
                )
            self.assertEqual(
                calls,
                [
                    "run-instances",
                    "terminate-instances",
                    "terminate-instances",
                    "describe-volumes",
                ],
            )
            self.assertIsNone(state.data["instance"])

    def test_unresolved_creation_is_not_reported_clean(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "state.json"
            state = probe.ProbeState(path, token="token")
            state.pending("instance")
            with (
                patch.object(
                    probe, "aws", return_value=(0, '{"Reservations": []}', "")
                ),
                patch.object(probe.time, "sleep"),
            ):
                with self.assertRaises(RuntimeError):
                    state.cleanup()
            self.assertEqual(
                probe.ProbeState(path, load=True).data["pending"], "instance"
            )

    def test_full_probe_tracks_and_cleans_resources(self):
        with tempfile.TemporaryDirectory() as tmp:
            kernel = Path(tmp) / "kernel.efi"
            kernel.write_bytes(b"probe")
            evidence = Path(tmp) / "evidence"
            evidence.mkdir()

            def upload(_disk, _workdir, on_created, run_token):
                on_created("snap-123")
                return "snap-123"

            def register(_snap, boot_mode, on_created, run_token):
                on_created("ami-123")
                return "ami-123"

            def fake(args, timeout=120):
                operation = args[1]
                if operation == "run-instances":
                    return 0, "i-123", ""
                if operation == "get-console-output":
                    return 0, json.dumps({"Output": "probe halt"}), ""
                if operation == "describe-volumes":
                    return 0, '{"Volumes": []}', ""
                if operation == "describe-images":
                    return 0, '{"Images": []}', ""
                if operation == "describe-snapshots":
                    return 0, '{"Snapshots": []}', ""
                return 0, "", ""

            args = [
                "probe",
                "--uefi",
                "--evidence-dir",
                str(evidence),
                str(kernel),
                "c7a.large",
            ]
            with (
                patch.object(sys, "argv", args),
                patch.object(probe, "cost_guard", return_value=5.1),
                patch.object(probe, "cleanup_permission_preflight", return_value=True),
                patch.object(probe, "create_bootable_disk_uefi", return_value=kernel),
                patch.object(probe, "upload_ebs_snapshot", side_effect=upload),
                patch.object(probe, "register_ami", side_effect=register),
                patch.object(probe, "wait_ip_free", return_value=True),
                patch.object(
                    probe, "wait_state", side_effect=lambda _iid, want, **kw: want
                ),
                patch.object(probe, "aws", side_effect=fake),
                patch.object(probe.signal, "signal"),
                patch.object(probe.signal, "alarm"),
                patch.object(probe.signal, "pthread_sigmask"),
                patch.object(probe.atexit, "register"),
            ):
                self.assertEqual(probe.main(), 0)
            result_dir = next(evidence.iterdir())
            state = json.loads((result_dir / "state.json").read_text())
            self.assertTrue(
                all(
                    state[key] is None
                    for key in ("instance", "ami", "snapshot", "pending")
                )
            )
            launch = json.loads((result_dir / "c7a.large_launch.json").read_text())
            self.assertEqual(
                (launch["instance"], launch["ami"], launch["snapshot"]),
                ("i-123", "ami-123", "snap-123"),
            )
            self.assertEqual(
                (result_dir / "c7a.large_console.txt").read_text(), "probe halt"
            )

    def test_interrupted_upload_cleans_created_snapshot(self):
        with tempfile.TemporaryDirectory() as tmp:
            kernel = Path(tmp) / "kernel.efi"
            kernel.write_bytes(b"probe")
            evidence = Path(tmp) / "evidence"
            evidence.mkdir()

            def upload(_disk, _workdir, on_created, run_token):
                on_created("snap-123")
                raise InterruptedError("signal")

            def fake(args, timeout=120):
                if args[1] == "describe-snapshots":
                    return 0, '{"Snapshots": []}', ""
                return 0, "", ""

            args = [
                "probe",
                "--uefi",
                "--evidence-dir",
                str(evidence),
                str(kernel),
                "c7a.large",
            ]
            with (
                patch.object(sys, "argv", args),
                patch.object(probe, "cost_guard", return_value=5.1),
                patch.object(probe, "cleanup_permission_preflight", return_value=False),
                patch.object(probe, "create_bootable_disk_uefi", return_value=kernel),
                patch.object(probe, "upload_ebs_snapshot", side_effect=upload),
                patch.object(probe, "aws", side_effect=fake) as aws,
                patch.object(probe.signal, "signal"),
                patch.object(probe.atexit, "register"),
            ):
                self.assertEqual(probe.main(), 1)
            self.assertEqual(
                [call.args[0][1] for call in aws.call_args_list],
                ["delete-snapshot", "describe-snapshots"],
            )
            state_path = next(evidence.glob("*/state.json"))
            self.assertIsNone(json.loads(state_path.read_text())["snapshot"])

    def test_signal_is_delivered_after_id_recording(self):
        seen = []
        old = signal.getsignal(signal.SIGTERM)

        def handler(_signum, _frame):
            seen.append("signal")
            raise InterruptedError("signal")

        def command(_cmd, **_kwargs):
            os.kill(os.getpid(), signal.SIGTERM)
            return '{"SnapshotId": "snap-123"}'

        signal.signal(signal.SIGTERM, handler)
        try:
            with patch.object(deploy, "run_cmd", side_effect=command):
                with self.assertRaises(InterruptedError):
                    deploy.tracked_create(
                        ["aws"], "SnapshotId", lambda ident: seen.append(ident)
                    )
        finally:
            signal.signal(signal.SIGTERM, old)
        self.assertEqual(seen, ["snap-123", "signal"])


if __name__ == "__main__":
    unittest.main()
