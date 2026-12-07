import os
import shutil
import signal
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]

FAKE_MACHINES = """set -e
repo=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
run=$repo/demo/run
qemu=$repo/fake-qemu
machine() {
    local m=$1
    shift 2
    cd "$run/$m" && exec "$qemu" "$@"
}
"""

FAKE_QEMU = """#!/usr/bin/env python3
import os, sys, time
from pathlib import Path
mode = os.environ["FAKE_GUEST_MODE"]
arm = Path.cwd().name == "arm"
console_in = os.open("console.in", os.O_RDWR)
with open("console.out", "w") as out:
    print("Startup complete", file=out, flush=True)
    if arm and mode == "arm-dies-after-start":
        time.sleep(4)
        sys.exit(0)
    if arm and mode == "arm-dies-mid-round":
        while not Path("../../simulator-entered").exists():
            time.sleep(0.02)
        sys.exit(0)
    with os.fdopen(console_in) as typed:
        for line in typed:
            if not arm and "dd if=" in line and mode != "arm-dies-after-start":
                print("arm is there", file=out, flush=True)
            if not arm and "on -p 30 balance" in line:
                print("# longest wait 1 ms", file=out, flush=True)
            if arm and "hog 8 15 2" in line:
                print("got 14.46 of 16 processor-seconds", file=out, flush=True)
"""

FAKE_POLE_MACHINE = """from pathlib import Path
Path(__file__).resolve().parent.joinpath("simulator-entered").touch()
"""


def live_in_group(pgid):
    rows = subprocess.check_output(["ps", "-axo", "pid=,pgid=,stat=,command="], text=True).splitlines()
    return [r.strip() for r in rows if r.split()[1] == str(pgid) and not r.split()[2].startswith("Z")]


class PoleWithFakeGuests(unittest.TestCase):
    def run_pole(self, mode, limit):
        root = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, root, ignore_errors=True)
        demo = root / "demo"
        for d in (demo, demo / "run" / "arm", demo / "run" / "brain"):
            d.mkdir(parents=True)
        shutil.copy(REPO / "demo" / "pole", demo / "pole")
        (demo / "machines").write_text(FAKE_MACHINES)
        (demo / "pole-machine").write_text(FAKE_POLE_MACHINE)
        qemu = root / "fake-qemu"
        qemu.write_text(FAKE_QEMU)
        qemu.chmod(0o755)
        log = root / "pole.log"
        with log.open("w") as out:
            pole = subprocess.Popen([str(demo / "pole")], stdin=subprocess.DEVNULL, stdout=out, stderr=out,
                                    start_new_session=True, env={**os.environ, "FAKE_GUEST_MODE": mode})
        self.addCleanup(self.kill_group, pole.pid)
        started = time.monotonic()
        try:
            code = pole.wait(timeout=limit)
        except subprocess.TimeoutExpired:
            self.fail(f"demo/pole still running after {limit} s:\n{log.read_text()}")
        return code, time.monotonic() - started, log.read_text(), pole.pid

    def kill_group(self, pgid):
        for row in live_in_group(pgid):
            try:
                os.kill(int(row.split()[0]), signal.SIGKILL)
            except ProcessLookupError:
                pass

    def assert_nothing_left(self, pgid):
        deadline = time.monotonic() + 1
        while live_in_group(pgid) and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertEqual(live_in_group(pgid), [])

    def test_three_rounds_finish_and_stop_both_guests(self):
        code, _, out, pgid = self.run_pole("healthy", limit=90)
        self.assertEqual(code, 0, out)
        self.assertEqual(out.count("got 14.46 of 16 processor-seconds"), 3, out)
        self.assert_nothing_left(pgid)

    def test_arm_dying_after_start_stops_the_demo(self):
        code, took, out, pgid = self.run_pole("arm-dies-after-start", limit=15)
        self.assertEqual(code, 1, out)
        self.assertIn("Stopped: brain reaching /net/arm/dev/sersensor1", out)
        self.assertLess(took, 10, out)
        self.assert_nothing_left(pgid)

    def test_arm_dying_mid_round_leaves_no_delayed_writer(self):
        code, _, out, pgid = self.run_pole("arm-dies-mid-round", limit=30)
        self.assertEqual(code, 1, out)
        self.assertIn("Stopped: arm's work reporting its processor time", out)
        self.assert_nothing_left(pgid)


if __name__ == "__main__":
    unittest.main()
