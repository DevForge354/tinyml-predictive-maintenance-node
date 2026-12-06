#!/usr/bin/env python3
"""Host tests (no hardware) for tools/record_session.py using a fake serial port."""
import builtins
import contextlib
import csv
import io
import os
import sys
import tempfile
import types
import unittest
import zlib

TOOLS_DIR = os.path.dirname(os.path.abspath(__file__))
if TOOLS_DIR not in sys.path:
    sys.path.insert(0, TOOLS_DIR)

import record_session  # noqa: E402


def make_data_line(source, label, window_id, first_seq, n=4, lsb=8192):
    t0 = first_seq * 1000
    t1 = t0 + (n - 1) * 1000
    vals = ",".join("0,0,8192" for _ in range(n))
    body = f"DATA,2,{source},{label},{window_id},{first_seq},{n},{t0},{t1},{lsb},{vals}"
    crc = zlib.crc32(body.encode("ascii"))
    return f"{body},*{crc:08X}"


class FakeClock:
    def __init__(self):
        self.now = 0.0

    def monotonic(self):
        return self.now

    def advance(self, dt):
        self.now += dt


class FakeSerial:
    """Simulated serial port that advances FakeClock on each readline()."""

    def __init__(self, clock, ack=True, step_s=0.25, spinup_windows=12, post_windows=4):
        self.clock = clock
        self.ack = ack
        self.step_s = step_s
        self.spinup_windows = spinup_windows
        self.post_windows = post_windows
        self.tx = []
        self.rx = []
        self.closed = False
        self.seq = 0

    def reset_input_buffer(self):
        self.rx.clear()

    def write(self, data):
        cmd = data.decode("ascii").strip()
        self.tx.append(cmd)
        if self.ack and cmd.startswith("label "):
            lbl = cmd.split()[1]
            self.rx.append(f"I (1000) pipeline: Label set: {lbl}\n".encode("ascii"))
            # Windows emitted during the 3 s fan spin-up (window_id 0..spinup-1)
            for wid in range(self.spinup_windows):
                self.rx.append(make_data_line("mock", lbl, wid, self.seq).encode("ascii") + b"\n")
                self.seq += 4
            # Stable windows emitted after settling (window_id 100..)
            for wid in range(100, 100 + self.post_windows):
                self.rx.append(make_data_line("mock", lbl, wid, self.seq).encode("ascii") + b"\n")
                self.seq += 4

    def flush(self):
        pass

    def readline(self):
        self.clock.advance(self.step_s)
        if self.rx:
            return self.rx.pop(0)
        return b""

    def close(self):
        self.closed = True


class RecordSessionHostTests(unittest.TestCase):
    def _run_main(self, fake_ser, clock, argv):
        fake_serial_mod = types.SimpleNamespace(Serial=lambda *a, **kw: fake_ser)
        orig_serial = sys.modules.get("serial")
        orig_input = builtins.input
        orig_argv = sys.argv
        orig_monotonic = record_session.time.monotonic
        stdout_buf = io.StringIO()
        stderr_buf = io.StringIO()
        try:
            sys.modules["serial"] = fake_serial_mod
            builtins.input = lambda _prompt="": ""
            sys.argv = argv
            record_session.time.monotonic = clock.monotonic
            with contextlib.redirect_stdout(stdout_buf), contextlib.redirect_stderr(stderr_buf):
                rc = record_session.main()
        finally:
            if orig_serial is not None:
                sys.modules["serial"] = orig_serial
            else:
                sys.modules.pop("serial", None)
            builtins.input = orig_input
            sys.argv = orig_argv
            record_session.time.monotonic = orig_monotonic
        return rc, stdout_buf.getvalue(), stderr_buf.getvalue()

    def test_settle_discards_spinup_windows_without_rejection(self):
        clock = FakeClock()
        # 12 windows * 0.25 s = 3.0 s of spin-up DATA lines before stable windows (id 100..103)
        fake_ser = FakeSerial(clock, ack=True, step_s=0.25, spinup_windows=12, post_windows=4)

        with tempfile.TemporaryDirectory() as tmp:
            rc, out, err = self._run_main(
                fake_ser, clock,
                ["record_session.py", "--port", "COM99", "--windows", "3",
                 "--session", "settle_test", "--out-dir", tmp],
            )
            self.assertEqual(rc, 0, f"stderr={err}\nstdout={out}")
            self.assertEqual(out.count("Settling 3 s (fan spin-up)..."), 3, out)
            self.assertEqual(out.count("0 rejected"), 3, out)
            self.assertTrue(fake_ser.closed)

            for lbl in ("normal", "imbalance", "loose"):
                csv_path = os.path.join(tmp, f"mock_{lbl}_settle_test.csv")
                self.assertTrue(os.path.exists(csv_path), f"missing {csv_path}")
                with open(csv_path, newline="") as f:
                    rows = list(csv.DictReader(f))
                window_ids = sorted({int(r["window_id"]) for r in rows})
                self.assertEqual(window_ids, [100, 101, 102],
                                 f"expected only post-settle windows, got {window_ids}")

    def test_rounds_rotate_classes_and_append_blocks(self):
        clock = FakeClock()
        fake_ser = FakeSerial(clock, ack=True, step_s=0.25, spinup_windows=0, post_windows=4)

        with tempfile.TemporaryDirectory() as tmp:
            rc, out, err = self._run_main(
                fake_ser, clock,
                ["record_session.py", "--port", "COM99", "--windows", "5", "--rounds", "2",
                 "--settle", "0", "--session", "rounds_test", "--out-dir", tmp],
            )
            self.assertEqual(rc, 0, f"stderr={err}\nstdout={out}")
            # Rotation: every class once per round, in order.
            self.assertEqual(fake_ser.tx, ["label normal", "label imbalance", "label loose"] * 2)
            for lbl in ("normal", "imbalance", "loose"):
                with open(os.path.join(tmp, f"mock_{lbl}_rounds_test.csv"), newline="") as f:
                    rows = list(csv.DictReader(f))
                # 5 windows split 3 + 2, 4 samples each, one header only.
                self.assertEqual(len(rows), 5 * 4, lbl)
                self.assertIn(f"{lbl:10s}:    5 windows", out)

    def test_refuses_to_reuse_existing_session(self):
        clock = FakeClock()
        fake_ser = FakeSerial(clock, ack=True)
        with tempfile.TemporaryDirectory() as tmp:
            open(os.path.join(tmp, "mpu6050_normal_day1.csv"), "w").close()
            with self.assertRaises(SystemExit) as cm:
                self._run_main(
                    fake_ser, clock,
                    ["record_session.py", "--port", "COM99", "--session", "day1", "--out-dir", tmp],
                )
            self.assertIn("already has files", str(cm.exception.code))
            self.assertEqual(fake_ser.tx, [])

    def test_classes_finishes_an_interrupted_session(self):
        clock = FakeClock()
        fake_ser = FakeSerial(clock, ack=True, step_s=0.25, spinup_windows=0, post_windows=4)
        with tempfile.TemporaryDirectory() as tmp:
            # normal already recorded earlier in this session: must be allowed and untouched
            done = os.path.join(tmp, "mock_normal_day1.csv")
            with open(done, "w") as f:
                f.write("keep me\n")
            rc, out, err = self._run_main(
                fake_ser, clock,
                ["record_session.py", "--port", "COM99", "--windows", "3", "--settle", "0",
                 "--session", "day1", "--out-dir", tmp, "--classes", "loose", "imbalance"],
            )
            self.assertEqual(rc, 0, f"stderr={err}\nstdout={out}")
            self.assertEqual(fake_ser.tx, ["label imbalance", "label loose"])
            with open(done) as f:
                self.assertEqual(f.read(), "keep me\n")
            for lbl in ("imbalance", "loose"):
                self.assertTrue(os.path.exists(os.path.join(tmp, f"mock_{lbl}_day1.csv")))

    def test_missing_ack_retries_and_exits_nonzero(self):
        clock = FakeClock()
        fake_ser = FakeSerial(clock, ack=False, step_s=0.5)

        with tempfile.TemporaryDirectory() as tmp:
            rc, out, err = self._run_main(
                fake_ser, clock,
                ["record_session.py", "--port", "COM99", "--windows", "3",
                 "--session", "noack_test", "--out-dir", tmp],
            )
            self.assertNotEqual(rc, 0)
            self.assertEqual(fake_ser.tx, ["label normal", "label normal"])
            self.assertIn(
                "Firmware did not confirm 'label normal'. Is the firmware flashed and the port correct?",
                err,
            )
            self.assertTrue(fake_ser.closed)
            self.assertEqual(os.listdir(tmp), [])


if __name__ == "__main__":
    unittest.main(verbosity=2)
