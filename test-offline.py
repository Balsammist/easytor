"""Check losing and restoring a route without modifying the host network."""
import json
import os
from pathlib import Path
import runpy
import selectors
import subprocess
import time
import unittest

PROJECT = Path(__file__).resolve().parent
fixtures = runpy.run_path(str(PROJECT / "test-integration.py"))


def ip(*args):
    subprocess.run(["ip", *args], check=True)


def add_default_route():
    ip("route", "add", "default", "via", "192.0.2.1", "dev", "route0")


def wait_status(process, text, timeout=7):
    target = text.encode()
    deadline = time.monotonic() + timeout
    with selectors.DefaultSelector() as selector:
        selector.register(process.stdout, selectors.EVENT_READ)
        output = b""
        while time.monotonic() < deadline and selector.select(max(0, deadline - time.monotonic())):
            chunk = os.read(process.stdout.fileno(), 4096)
            if not chunk:
                break
            output += chunk
            if target in output:
                return
    raise AssertionError(f"Missing status {text!r}. Saw: {output.decode(errors='replace')}")


class Offline(unittest.TestCase):
    def setUp(self):
        self.fixture = fixtures["Integration"]()
        self.fixture.setUp()
        self.addCleanup(self.fixture.doCleanups)
        old_path = os.environ["PATH"]
        self.addCleanup(os.environ.__setitem__, "PATH", old_path)
        os.environ["PATH"] = str(self.fixture.root) + ":" + old_path
        self.addCleanup(self.clear_routes)

    @staticmethod
    def clear_routes():
        ip("route", "flush", "default")

    def test_interrupted_bridge_request_restarts_after_reconnect(self):
        add_default_route()
        marker = self.fixture.root / "fetch-attempt"
        curl = self.fixture.root / "curl"
        payload = json.dumps({"settings": [{"bridges": {
            "type": "webtunnel", "bridge_strings": [fixtures["BRIDGE"]]}}]})
        curl.write_text(f"""#!/usr/bin/env python3
from pathlib import Path
import sys, time
if sys.argv[-1].endswith('/moat/circumvention/settings'):
    marker = Path({str(marker)!r})
    if not marker.exists():
        marker.touch()
        time.sleep(90)
    print({payload!r})
else:
    print('{{"IsTor": true}}', end='')
""")
        curl.chmod(0o700)
        process, port, state, _ = self.fixture.start_mock(["--check-interval", "1"])
        wait_status(process, "Fetching bridges from Tor Project")
        deadline = time.monotonic() + 4
        while not marker.exists() and time.monotonic() < deadline:
            time.sleep(0.1)
        self.assertTrue(marker.exists())
        self.clear_routes()
        wait_status(process, "Offline. Will reconnect automatically")
        add_default_route()
        wait_status(process, "Connected")
        self.fixture.assert_socks(port)
        saved = state / "bridges-auto"
        self.fixture.wait_for_file(saved)
        self.assertTrue(saved.read_text().startswith("automatic\n"))

    def test_stays_running_without_route_and_resumes(self):
        fixture = self.fixture
        curl = fixture.root / "curl"
        attempts = fixture.root / "probes"
        curl.write_text(f"""#!/usr/bin/env python3
from pathlib import Path
with Path({str(attempts)!r}).open('a') as log:
    log.write('probe\\n')
print('{{"IsTor": true}}', end='')
""")
        curl.chmod(0o700)

        process, port, state, _ = fixture.start_mock(
            ["--qr-file", fixture.image, "--check-interval", "1"])
        wait_status(process, "Offline. Will reconnect automatically")
        self.assertFalse((state / "mock-pid").exists())
        add_default_route()
        wait_status(process, "Connected")
        fixture.assert_socks(port)
        pid = (state / "mock-pid").read_text()

        ip("route", "del", "default", "via", "192.0.2.1", "dev", "route0")
        wait_status(process, "Offline. Will reconnect automatically")
        time.sleep(1)
        before = attempts.read_text() if attempts.exists() else ""
        time.sleep(4)
        after = attempts.read_text() if attempts.exists() else ""
        self.assertEqual(before, after, "SOCKS checks continued while offline")
        self.assertIsNone(process.poll(), "EasyTor quit while offline")
        self.assertEqual((state / "mock-pid").read_text(), pid)

        add_default_route()
        wait_status(process, "Connected")
        deadline = time.monotonic() + 4
        while time.monotonic() < deadline:
            if attempts.exists() and attempts.read_text() != before:
                break
            time.sleep(0.1)
        else:
            self.fail("SOCKS checks did not resume")
        fixture.assert_socks(port)
        self.assertEqual((state / "mock-pid").read_text(), pid)


if __name__ == "__main__":
    if os.environ.get("EASYTOR_ISOLATED_NETNS") != "1":
        raise SystemExit("Run through make test-offline to use an isolated namespace.")
    ip("link", "set", "lo", "up")
    ip("link", "add", "route0", "type", "dummy")
    ip("link", "set", "route0", "up")
    ip("addr", "add", "192.0.2.2/24", "dev", "route0")
    unittest.main(verbosity=2)
