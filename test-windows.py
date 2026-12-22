"""Exercise Windows launch, local ControlPort, recovery and process ownership."""

import argparse
import base64
import os
from pathlib import Path
import shutil
import socket
import subprocess
import tempfile
import time

# A PNG QR for an inert example WebTunnel bridge.
QR_PNG = "iVBORw0KGgoAAAANSUhEUgAAAIcAAACHAQMAAAAGKdhJAAAABlBMVEUAAAD///+l2Z/dAAAAAnRSTlP//8i138cAAAAJcEhZcwAACxIAAAsSAdLdfvwAAAG2SURBVEiJ3daxraUwEAXQixw4gwYsuQ1nbsk0gHkNQEvO3IYlN4AzByNmxXt//5c2YZA2WC0iOoGlmTseAP/54D+RA4iZ5sSrN4AVSmNafG3drs5EFksyc+fWVcsU9ANZvBk67908FLtpQNMDYYpJrd62/FPFrRzAnM3n/e7YrTBz6zRqCrDf6dzKoTGwCc4MucQsFWb76lelC+orWaGcuizOjLoMyUxdKgfsntWmC7RqXzN2L8wACE5tnob3ORI5nN07t1Q3j5ilwrkEXTdNIyp3qZyuvjrvma6WdhZK4/eQZNVy3d/nSIS7eiW14WfGJHLqEpMZUWKnBVLhbHfGosvUyydBkSQaOgH2BO8sldPzBoq5bq4MSSoHSsyVc4mJpgdSW+dT05zq6lkojWnK9nRlyGb+SudeTq0OKM6Kc4GTSrtWwXV35qRWSOW8Ese7TDNnqbSMqVNAGR0+XZUIM7dEo1ebto2lcgBB12sz6K/+SKQxBXdFPyT72QkiSdfCPzQtDtAPJCbFXa1atf5Agrvuzugx/v6C3AtT8FcWQ1erY6EcQHA0JYoJ4T0tEvnX/i7+jvwC7vTGZVEI5+8AAAAASUVORK5CYII="
BRIDGE = "webtunnel 192.0.2.3:443 0123456789ABCDEF0123456789ABCDEF01234567 url=https://example.org/test ver=0.0.1"


def windows_path(path, wine):
    path = str(path.resolve())
    return "Z:" + path.replace("/", "\\") if wine else path


def wait_for(callback, message, timeout=35):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        try:
            result = callback()
            if result:
                return result
        except (OSError, ValueError):
            pass
        time.sleep(0.1)
    raise AssertionError(message)


def listeners(port):
    with socket.create_connection(("127.0.0.1", port), timeout=0.2):
        return True


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def run(args):
    prefix = ["wine"] if args.wine else []
    app_exe = args.app.resolve() / "EasyTor.exe"
    test_exe = args.fixture.resolve()
    prefix_name = "EasyTor Test " if args.wine else "EasyTor Test "
    with tempfile.TemporaryDirectory(prefix=prefix_name) as name:
        root = Path(name)
        state = root / ("Состояние с пробелами" if args.wine else "State with spaces")
        state.mkdir()
        bundle = root / "Комплект Tor" / "tor"
        bundle.mkdir(parents=True)
        shutil.copyfile(test_exe, bundle / "tor.exe")
        qr = root / "Код.png"
        qr.write_bytes(base64.b64decode(QR_PNG))
        probe = args.app.resolve() / "curl.exe"
        if probe.exists():
            raise AssertionError("Run fixtures in an app directory without a bundled curl.exe")
        shutil.copyfile(test_exe, probe)
        env = dict(os.environ, EASYTOR_FIXTURE=windows_path(state, args.wine),
                   HTTPS_PROXY="http://127.0.0.1:1", TOR_PT_PROXY="socks5://127.0.0.1:1",
                   NO_PROXY="*",
                   GIO_USE_NETWORK_MONITOR="base")
        inspect = prefix + [str(args.app.resolve() / "easytor-qr.exe")]
        command = prefix + [str(app_exe)]
        port = free_port()
        options = ["--headless", "--mode", "direct", "--check-interval", "1",
                   "--bundle", windows_path(bundle.parent, args.wine), "--state",
                   windows_path(state, args.wine), "--port", str(port)]
        try:
            image = subprocess.run([*inspect, "image", windows_path(qr, args.wine)],
                                   env=env, capture_output=True, check=True, timeout=35)
            assert image.stdout.decode().strip() == BRIDGE, image.stdout
            print("QR PNG decoded from a path with Unicode and spaces", flush=True)
            with (root / "easytor.log").open("wb") as log:
                process = subprocess.Popen(command + options, env=env, stdout=log, stderr=log)
                try:
                    pid_file = state / "tor-pid"
                    initial = wait_for(lambda: int(pid_file.read_text()), "Tor never started")
                    wait_for(lambda: listeners(port), "SOCKS port did not open")
                    same_profile = subprocess.run(command + options, env=env, capture_output=True, timeout=12)
                    assert same_profile.returncode == 2, same_profile.returncode
                    alternate = root / "Other state"
                    alternate.mkdir()
                    busy = options.copy()
                    busy[busy.index("--state") + 1] = windows_path(alternate, args.wine)
                    taken = subprocess.run(command + busy, env=env, capture_output=True, timeout=12)
                    assert taken.returncode == 1 and not (alternate / "torrc").exists(), taken.returncode
                    print("Profile lock and occupied SOCKS port rejected", flush=True)
                    wait_for(lambda: (state / "probe-passed").exists(), "Initial HTTPS probe did not pass")
                    (state / "fail-pid").write_text(str(initial))
                    wait_for(lambda: (state / "renewed").exists(), "ControlPort did not receive NEWNYM")
                    assert listeners(port) and int(pid_file.read_text()) == initial
                    wait_for(lambda: int(pid_file.read_text()) not in (0, initial), "Tor was not restarted")
                    wait_for(lambda: listeners(port), "SOCKS port did not recover")
                    print("Live Tor with failed HTTPS renewed, restarted and kept the SOCKS port", flush=True)
                finally:
                    if args.wine and process.poll() is None:
                        subprocess.run(["wine", "taskkill", "/IM", "EasyTor.exe", "/F"],
                                       env=env, capture_output=True, timeout=15)
                    else:
                        process.kill()
                    process.wait(timeout=15)
                def port_closed():
                    try:
                        return not listeners(port)
                    except OSError:
                        return True
                wait_for(port_closed, "Tor survived forced GUI termination", timeout=15)
                print("Forced GUI termination released the SOCKS port", flush=True)
        except Exception:
            logfile = root / "easytor.log"
            if logfile.exists():
                print(logfile.read_text(errors="replace"))
            raise
        finally:
            probe.unlink(missing_ok=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--app", type=Path, default=Path(__file__).resolve().parent)
    parser.add_argument("--fixture", type=Path, default=Path(__file__).with_name("test-windows-fixture.exe"))
    parser.add_argument("--wine", action="store_true")
    run(parser.parse_args())
