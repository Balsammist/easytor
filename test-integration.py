import json
import os
from pathlib import Path
import selectors
import signal
import socket
import subprocess
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parent
SCRATCH = Path(os.environ.get("EASYTOR_TEST_TMP", tempfile.gettempdir()))
BRIDGE = "webtunnel 192.0.2.1:443 0123456789ABCDEF0123456789ABCDEF01234567 url=https://example.com/bridge"
MOCK = r"""#!/usr/bin/env python3
import os, pathlib, re, socket, sys
config = pathlib.Path(sys.argv[2]).read_text()
assert len(re.findall(r"^Bridge webtunnel ", config, re.M)) == 1
port = int(re.search(r"^SocksPort 127[.]0[.]0[.]1:(\d+)$", config, re.M)[1])
with socket.socket() as sock:
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind(("127.0.0.1", port))
    sock.listen()
    pathlib.Path(sys.argv[2]).with_name("mock-pid").write_text(str(os.getpid()))
    print("[notice] Bootstrapped 100% (done): Done", flush=True)
    while True:
        client, _ = sock.accept()
        with client:
            if client.recv(3) == bytes([5, 1, 0]):
                client.sendall(bytes([5, 0]))
"""


class Integration(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="easytor-test-", dir=SCRATCH)
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.image = self.root / "bridge.png"
        subprocess.run(["qrencode", "-o", self.image, "Bridge " + BRIDGE], check=True)

    def test_screenshot(self):
        helper = ROOT / "easytor-qr"
        result = subprocess.run([helper, "image", self.image], capture_output=True, check=True)
        self.assertEqual(result.stdout.decode(), BRIDGE + "\n")
        subprocess.run(["qrencode", "-o", self.image, "https://example.com/"], check=True)
        self.assertEqual(subprocess.run([helper, "image", self.image]).returncode, 1)
        self.assertEqual(subprocess.run([helper, "image", self.root / "missing"]).returncode, 2)

    def test_multiple_lines_in_one_qr(self):
        second = BRIDGE.replace("/bridge", "/other")
        subprocess.run(["qrencode", "-o", self.image, f"{BRIDGE}\n{second}"], check=True)
        result = subprocess.run([ROOT / "easytor-qr", "image", self.image],
                                capture_output=True, check=True)
        self.assertEqual(result.stdout.decode(), f"{BRIDGE}\n{second}\n")

    def test_occupied_port(self):
        with socket.socket() as occupied:
            occupied.bind(("127.0.0.1", 0))
            occupied.listen()
            port = occupied.getsockname()[1]
            self.assertNotEqual(port, 9050)
            result = subprocess.run([ROOT / "easytor", "--headless", "--state",
                                     self.root / "state", "--port", str(port)],
                                    capture_output=True, timeout=3)
        self.assertEqual(result.returncode, 1)
        self.assertIn(str(port), result.stdout.decode())
        self.assertFalse((self.root / "state" / "torrc").exists())

    def test_official_format_and_camera_decoder(self):
        second = BRIDGE.replace("/bridge", "/other")
        encoded = json.dumps([BRIDGE, second])
        subprocess.run(["qrencode", "-s", "7", "-o", self.image, encoded], check=True)
        helper = ROOT / "easytor-qr"
        expected = f"{BRIDGE}\n{second}\n".encode()
        result = subprocess.run([helper, "image", self.image], capture_output=True, check=True)
        self.assertEqual(result.stdout, expected)
        result = subprocess.run([helper, "camera-test", self.image], capture_output=True,
                                check=True, timeout=9)
        previews, bridges = 0, []
        data = result.stdout
        while data:
            length = int.from_bytes(data[1:5], "big")
            kind, payload, data = data[:1], data[5:5 + length], data[5 + length:]
            self.assertEqual(len(payload), length)
            if kind == b"F":
                self.assertEqual(length, 1920 * 1080 * 3)
                previews += 1
            else:
                self.assertEqual(kind, b"B")
                bridges.append(payload)
        self.assertGreaterEqual(previews, 1)
        self.assertEqual(bridges, [expected])

    def test_inverted_screenshot(self):
        subprocess.run(["qrencode", "--foreground=FFFFFF", "--background=000000",
                        "-o", self.image, json.dumps([BRIDGE])], check=True)
        result = subprocess.run([ROOT / "easytor-qr", "image", self.image],
                                capture_output=True, check=True)
        self.assertEqual(result.stdout, (BRIDGE + "\n").encode())

    def test_soft_recovery_keeps_tor_pid_and_listening_port(self):
        curl = self.root / "curl"
        marker = self.root / "state" / "new-circuits"
        curl.write_text(f"""#!/usr/bin/env python3
from pathlib import Path
import sys
if not Path({str(marker)!r}).exists():
    sys.exit(28)
print('{{"IsTor": true}}', end='')
""")
        curl.chmod(0o700)
        control = r"""import threading
sock_path = re.search(r'^ControlSocket "(.+)"$', config, re.M)[1]
cookie_path = pathlib.Path(re.search(r'^CookieAuthFile "(.+)"$', config, re.M)[1])
cookie_path.write_bytes(b'X' * 32)
server = socket.socket(socket.AF_UNIX)
server.bind(sock_path)
server.listen()

def controller():
    while True:
        stream, _ = server.accept()
        with stream, stream.makefile('rb') as inp:
            for request in inp:
                if request.strip() == b'AUTHENTICATE ' + b'58' * 32:
                    stream.sendall(b'250 OK\r\n')
                elif request == b'SIGNAL NEWNYM\r\n':
                    cookie_path.with_name("new-circuits").touch()
                    stream.sendall(b'250 OK\r\n')
                elif request.startswith(b'GETINFO '):
                    stream.sendall(b'250+' + request[8:].strip() + b'=\r\n.\r\n250 OK\r\n')
                else:
                    stream.sendall(b'510 Unrecognized command\r\n')

threading.Thread(target=controller, daemon=True).start()
"""
        mock = MOCK.replace('with socket.socket() as sock:', control + '\nwith socket.socket() as sock:')
        env = dict(os.environ, PATH=str(self.root) + ":" + os.environ["PATH"])
        process, port, state, _ = self.start_mock(
            ["--qr-file", self.image, "--check-interval", "1"], env=env, tor_script=mock)
        self.wait_online(process)
        original = (state / "mock-pid").read_text()
        self.wait_for_file(marker)
        self.assertEqual((state / "mock-pid").read_text(), original)
        self.assert_socks(port)

    def test_watchdog_recovers_when_process_stays_alive(self):
        curl = self.root / "curl"
        marker = self.root / "failed-proxy"
        state = self.root / "state"
        curl.write_text(f"""#!/usr/bin/env python3
import pathlib, sys
assert '--noproxy' in sys.argv and sys.argv[sys.argv.index('--noproxy') + 1] == ''
assert sys.argv[sys.argv.index('--proxy') + 1].startswith('socks5h://127.0.0.1:')
marker = pathlib.Path({str(marker)!r})
pid = pathlib.Path({str(state / "mock-pid")!r}).read_text()
if not marker.exists():
    marker.write_text(pid)
if marker.read_text() == pid:
    sys.exit(28)
print('{{"IsTor": true}}', end='')
""")
        curl.chmod(0o700)
        old = os.environ["PATH"]
        try:
            os.environ["PATH"] = str(self.root) + ":" + old
            process, port, state, _ = self.start_mock(["--qr-file", self.image, "--check-interval", "1"])
        finally:
            os.environ["PATH"] = old
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            if marker.exists() and (state / "mock-pid").read_text() != marker.read_text():
                self.assert_socks(port)
                return
            time.sleep(.08)
        self.fail("SOCKS watchdog did not replace the live Tor process")

    def start_mock(self, arguments, env=None, tor_script=MOCK, *, state_files=None, presets=None, use_saved_port=False):
        tor = self.root / "bundle" / "tor"
        transport = tor / "pluggable_transports"
        transport.mkdir(parents=True)
        for path, contents in ((tor / "tor", tor_script), (transport / "lyrebird", "#!/bin/sh\nexit 0\n")):
            path.write_text(contents)
            path.chmod(0o700)
        if presets:
            (transport / "pt_config.json").write_text(json.dumps({"bridges": presets}))
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            port = probe.getsockname()[1]
        self.assertNotEqual(port, 9050)
        state = self.root / "state"
        command = [ROOT / "easytor", "--headless", "--state", state, "--bundle", tor.parent]
        if not use_saved_port:
            command.extend(["--port", str(port)])
        if state_files:
            state.mkdir(mode=0o700)
            for name, contents in state_files.items():
                (state / name).write_text(contents.replace("%PORT%", str(port)))
        proc = subprocess.Popen(command + arguments, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.addCleanup(self.stop_process, proc)
        return proc, port, state, command

    @staticmethod
    def stop_process(proc):
        if proc.poll() is None:
            proc.terminate()
        try:
            proc.communicate(timeout=6)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.communicate(timeout=3)

    def wait_online(self, process):
        with selectors.DefaultSelector() as selector:
            selector.register(process.stdout, selectors.EVENT_READ)
            pending = b""
            deadline = time.monotonic() + 8
            while time.monotonic() < deadline and selector.select(max(0, deadline - time.monotonic())):
                received = os.read(process.stdout.fileno(), 4096)
                if not received:
                    break
                pending += received
                if "Connected".encode() + b"\n" in pending:
                    return
            self.fail(f"Startup status: {pending.decode(errors='replace')}")

    def assert_socks(self, port):
        with socket.create_connection(("127.0.0.1", port), timeout=2) as client:
            client.sendall(bytes([5, 1, 0]))
            self.assertEqual(client.recv(2), bytes([5, 0]))

    def test_import_restart_lock_and_shutdown(self):
        process, port, state, command = self.start_mock(["--qr-file", self.image])
        self.wait_online(process)
        self.assert_socks(port)
        self.assertEqual((state / "bridges").read_text(), "manual\n" + BRIDGE + "\n")
        self.assertEqual((state / "bridges").stat().st_mode & 0o777, 0o600)
        duplicate = subprocess.run(command, capture_output=True, timeout=3)
        self.assertEqual(duplicate.returncode, 2)
        original = int((state / "mock-pid").read_text())
        os.kill(original, signal.SIGKILL)
        self.wait_online(process)
        self.assertNotEqual(original, int((state / "mock-pid").read_text()))
        self.assert_socks(port)
        self.stop_process(process)
        self.assertEqual(process.returncode, 0)
        self.assertFalse((state / "torrc").exists())
        with self.assertRaises(OSError):
            socket.create_connection(("127.0.0.1", port), timeout=1)

    def wait_for_file(self, path):
        deadline = time.monotonic() + 4
        while not path.exists() and time.monotonic() < deadline:
            time.sleep(.05)
        self.assertTrue(path.exists(), f"Missing {path.name}")

    def test_tor_ignores_legacy_proxy_environment(self):
        env = dict(os.environ, https_proxy="http://127.0.0.1:28080",
                   EASYTOR_FALLBACK_SOCKS="127.0.0.1:28081",
                   EASYTOR_UPSTREAM_SOCKS="127.0.0.1:28082")
        mock = MOCK.replace('config = pathlib.Path', 'assert "https_proxy" not in os.environ\nconfig = pathlib.Path')
        process, port, state, _ = self.start_mock(["--qr-file", self.image], env=env, tor_script=mock)
        self.wait_online(process)
        self.assert_socks(port)
        torrc = (state / "torrc").read_text()
        self.assertNotIn("HTTPSProxy", torrc)
        self.assertNotIn("Socks5Proxy", torrc)

    def test_qr_skips_broken_bridge_in_export(self):
        second = BRIDGE.replace("/bridge", "/other")
        broken = BRIDGE[:BRIDGE.index("url=")] + "url= ver=0.0.1"
        subprocess.run(["qrencode", "-o", self.image, json.dumps([BRIDGE, broken, second])], check=True)
        result = subprocess.run([ROOT / "easytor-qr", "image", self.image], capture_output=True, check=True)
        self.assertEqual(result.stdout.decode(), f"{BRIDGE}\n{second}\n")

    def test_automatic_fetch_saves_bridges_before_verification(self):
        curl = self.root / "curl"
        saved = self.root / "state" / "bridges"
        permit = self.root / "allow-probe"
        manual = "manual\n" + BRIDGE.replace("/bridge", "/manual") + "\n"
        payload = {"settings": [{"bridges": {"type": "webtunnel", "bridge_strings": [BRIDGE]}}]}
        curl.write_text(f"""#!/usr/bin/env python3
from pathlib import Path
import sys, time
if sys.argv[-1].endswith('/moat/circumvention/settings'):
    Path({str(saved)!r}).write_text({manual!r})
    print({json.dumps(payload)!r})
else:
    while not Path({str(permit)!r}).exists():
        time.sleep(.05)
    print('{{"IsTor": true}}', end='')
""")
        curl.chmod(0o700)
        env = dict(os.environ, PATH=str(self.root) + ":" + os.environ["PATH"])
        process, port, state, _ = self.start_mock([], env=env)
        self.wait_online(process)
        self.assert_socks(port)
        fetched = state / "bridges-auto"
        self.assertFalse(permit.exists())
        self.assertEqual(fetched.read_text(), "automatic\n" + BRIDGE + "\n")
        self.assertEqual(fetched.stat().st_mode & 0o777, 0o600)
        self.assertEqual(saved.read_text(), manual)
        permit.touch()
        curl.write_text("#!/bin/sh\nexit 22\n")
        original = int((state / "mock-pid").read_text())
        os.kill(original, signal.SIGKILL)
        self.wait_online(process)
        self.assert_socks(port)
        self.assertIn(BRIDGE, (state / "torrc").read_text())

    def test_selected_list_filters_disabled_bridge_and_uses_saved_port(self):
        import hashlib
        disabled = BRIDGE.replace("/bridge", "/excluded")
        key = hashlib.sha256(disabled.encode()).hexdigest()
        process, port, state, _ = self.start_mock([], use_saved_port=True, state_files={
            "settings.ini": "[Settings]\nport=%PORT%\nmethod=fetched\n",
            "bridges-auto": f"automatic\n{disabled}\n{BRIDGE}\n",
            "disabled-bridges.ini": f"[fetched]\n{key}=true\n",
        })
        self.wait_online(process)
        self.assert_socks(port)
        torrc = (state / "torrc").read_text()
        self.assertIn(f"Bridge {BRIDGE}\n", torrc)
        self.assertNotIn(disabled, torrc)

    def test_direct_mode_has_no_bridge_or_transport(self):
        mock = MOCK.replace('assert len(re.findall(r"^Bridge webtunnel ", config, re.M)) == 1',
                            'assert "UseBridges 0\\n" in config and "ClientTransportPlugin" not in config')
        process, port, _, _ = self.start_mock(["--mode", "direct"], tor_script=mock)
        self.wait_online(process)
        self.assert_socks(port)

    def test_smart_falls_back_to_bundled_snowflake(self):
        snowflake = "snowflake 192.0.2.3:80 2B280B23E1107BB62ABFC40DDCC8824814F80A72 url=https://example.com/"
        curl = self.root / "curl"
        curl.write_text("#!/bin/sh\nexit 22\n")
        curl.chmod(0o700)
        env = dict(os.environ, PATH=str(self.root) + ":" + os.environ["PATH"])
        env.pop("EASYTOR_FALLBACK_SOCKS", None)
        env.pop("EASYTOR_UPSTREAM_SOCKS", None)
        for key in ("https_proxy", "HTTPS_PROXY", "all_proxy", "ALL_PROXY"):
            env.pop(key, None)
        mock = MOCK.replace('assert len(re.findall(r"^Bridge webtunnel ", config, re.M)) == 1',
                            'assert "Bridge snowflake " in config')
        process, port, state, _ = self.start_mock([], env=env, tor_script=mock, presets={"snowflake": [snowflake]},
            state_files={"bridges": f"manual\n{BRIDGE}\n"})
        self.wait_online(process)
        self.assert_socks(port)
        self.assertIn(f"Bridge {snowflake}\n", (state / "torrc").read_text())


if __name__ == "__main__":
    unittest.main(verbosity=2)
