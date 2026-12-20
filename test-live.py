"""Live Tor check. Run inside a graphical session, or pass --headless."""
import argparse
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import tempfile
import threading
import time

PROJECT = Path(__file__).resolve().parent
SCRATCH = Path(os.environ.get("MOSTIK_TEST_TMP", tempfile.gettempdir()))


def process_tree(pid):
    yield pid
    try:
        children = Path(f"/proc/{pid}/task/{pid}/children").read_text().split()
    except OSError:
        return
    for child in children:
        yield from process_tree(int(child))


def sample(pid):
    processes = {}
    for child in process_tree(pid):
        try:
            name = Path(f"/proc/{child}/comm").read_text().strip()
            rows = Path(f"/proc/{child}/smaps_rollup").read_text().splitlines()
        except OSError:
            continue
        processes[child] = (name, {line.split(":")[0]: int(line.split()[1])
                                  for line in rows if line.startswith(("Pss:", "Rss:"))})
    return processes


def wait_online(process, port, seconds):
    deadline = time.monotonic() + seconds
    while process.poll() is None and time.monotonic() < deadline:
        result = subprocess.run(
            ["curl", "-q", "--silent", "--fail", "--noproxy", "",
             "--proxy", f"socks5h://127.0.0.1:{port}", "--max-time", "7",
             "https://check.torproject.org/api/ip"], capture_output=True)
        try:
            if json.loads(result.stdout).get("IsTor") is True:
                return True
        except (ValueError, AttributeError):
            pass
        time.sleep(0.7)
    return False


def screenshot(pid, output):
    def window_info():
        windows = json.loads(subprocess.check_output(["hyprctl", "clients", "-j"]))
        return next(w for w in windows if w["pid"] == pid and w["mapped"])

    window = window_info()
    selector = json.dumps(f"address:{window['address']}")
    lua = (
        f"local w=hl.get_window({selector}); assert(w); "
        'hl.dispatch(hl.dsp.window.float({window=w,action="set"})); '
        "hl.dispatch(hl.dsp.window.resize({window=w,x=500,y=485,exact=true})); "
        "hl.dispatch(hl.dsp.focus({window=w}))"
    )
    subprocess.run(["hyprctl", "eval", lua], check=True, stdout=subprocess.DEVNULL)
    time.sleep(1.5)
    window = window_info()
    x, y = window["at"]
    w, h = window["size"]
    subprocess.run(["grim", "-g", f"{x},{y} {w}x{h}", output], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=9051)
    parser.add_argument("--headless", action="store_true")
    parser.add_argument("--report", type=Path)
    parser.add_argument("--timeout", type=int, default=150)
    parser.add_argument("--observe", type=int, default=0, help="Observe an established connection for this many seconds")
    parser.add_argument("--stall", action="store_true", help="Suspend Tor and wait for the SOCKS watchdog to replace it")
    parser.add_argument("--screenshot", type=Path)
    args = parser.parse_args()
    if args.port == 9050:
        parser.error("Choose an isolated test port other than 9050.")
    with socket.socket() as test:
        test.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        test.bind(("127.0.0.1", args.port))
    report = {"port": args.port, "headless": args.headless}
    with tempfile.TemporaryDirectory(dir=SCRATCH, prefix="mostik-gui-live-") as directory:
        process = subprocess.Popen([PROJECT / "mostik-gui", "--state", directory,
                                   "--port", str(args.port),
                                   "--headless" if args.headless else "--connect"])
        finished = threading.Event()
        maxima = {"Pss": 0, "Rss": 0}

        def poll_memory():
            while not finished.is_set():
                snapshot = sample(process.pid)
                for field in maxima:
                    maxima[field] = max(maxima[field], sum(row.get(field, 0) for _, row in snapshot.values()))
                finished.wait(0.25)

        monitor = threading.Thread(target=poll_memory)
        monitor.start()
        try:
            report["IsTor"] = wait_online(process, args.port, args.timeout)
            if report["IsTor"]:
                time.sleep(2)
                snapshot = sample(process.pid)
                report["connected_kib"] = {name: row for name, row in snapshot.values()}
                report["connected_total_kib"] = {
                    field: sum(row.get(field, 0) for _, row in snapshot.values())
                    for field in maxima}
                if args.screenshot:
                    screenshot(process.pid, args.screenshot)
                if args.observe:
                    started = time.monotonic()
                    checks = []
                    while time.monotonic() - started < args.observe:
                        checks.append(wait_online(process, args.port, 10))
                        time.sleep(5)
                    report["observation_seconds"] = round(time.monotonic() - started)
                    report["observation_checks"] = checks
                tor = next(pid for pid, (name, _) in sample(process.pid).items() if name == "tor")
                os.kill(tor, signal.SIGSTOP if args.stall else signal.SIGKILL)
                if args.stall:
                    report["watchdog_replaced_stalled_tor"] = False
                    deadline = time.monotonic() + 55
                    while time.monotonic() < deadline:
                        children = sample(process.pid)
                        if any(pid != tor and name == "tor" for pid, (name, _) in children.items()):
                            report["watchdog_replaced_stalled_tor"] = wait_online(process, args.port, 30)
                            break
                        time.sleep(1)
                    if tor in sample(process.pid):
                        os.kill(tor, signal.SIGCONT)
                else:
                    report["recovered_after_kill"] = wait_online(process, args.port, 50)
        finally:
            finished.set()
            monitor.join(timeout=3)
            process.terminate()
            try:
                process.wait(timeout=8)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait(timeout=3)
            report["peak_sampled_kib"] = maxima
            report["clean_exit"] = process.returncode == 0
            with socket.socket() as probe:
                probe.settimeout(1)
                report["port_closed"] = probe.connect_ex(("127.0.0.1", args.port)) != 0
            text = json.dumps(report, indent=2) + "\n"
            if args.report:
                args.report.write_text(text)
            print(text, end="")
    recovery = "watchdog_replaced_stalled_tor" if args.stall else "recovered_after_kill"
    good = all(report.get(key) for key in ("IsTor", recovery, "clean_exit", "port_closed"))
    return 0 if good and all(report.get("observation_checks", [])) else 1


if __name__ == "__main__":
    raise SystemExit(main())
