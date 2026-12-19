"""Standalone Windows CI probes. Run each mode separately so one failure cannot hide another."""

import argparse
import difflib
import os
import re
import shutil
import socket
import subprocess
import tempfile
import time
from collections import Counter
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BUILD = ROOT / "build/windows-release"
LOGS = ROOT / "build/windows-repro-logs"


def wiredtiger(source):
    # Operate on copies of exactly the files consumed by the patch script.
    # In particular, don't poison the source used by the subsequent Release build.
    base = "cmake/configs/base.cmake"

    def patch(directory, config):
        subprocess.run(
            ["cmake", f"-DWT_SOURCE_DIR={directory}", f"-DWT_BUILD_TYPE={config}",
             "-P", ROOT / "scripts/patch-wiredtiger.cmake"], check=True, timeout=30,
        )
        text = (directory / base).read_text(encoding="utf-8")
        flags = re.findall(r"add_compile_options\(/M[DT]d?\)", text)
        print(directory.name, config, flags, flush=True)
        return text

    with tempfile.TemporaryDirectory() as tmp:
        clean, mixed = Path(tmp) / "clean", Path(tmp) / "mixed"
        for folder in (clean, mixed):
            for name in ("CMakeLists.txt", "ext/CMakeLists.txt", base):
                target = folder / name
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(source / name, target)

        release = patch(clean, "Release")
        repeated = patch(clean, "Release")
        patch(mixed, "Debug")
        after_debug = patch(mixed, "Release")
        errors = []
        for label, actual in [("Release twice", repeated), ("Debug then Release", after_debug)]:
            if actual != release:
                errors.append(label)
                print("".join(difflib.unified_diff(
                    release.splitlines(True), actual.splitlines(True), "clean Release", label,
                )))
        if errors:
            raise AssertionError("WiredTiger patch changed base.cmake: " + ", ".join(errors))


BOLT_51 = "00000105"
PROPOSALS = "00000105 00000005 00000404 00000000"
ONLY_51 = "00000105 00000000 00000000 00000000"


def handshake(address, versions):
    try:
        with socket.create_connection(address, timeout=5) as conn:
            conn.sendall(bytes.fromhex("6060b017 " + versions))
            with conn.makefile("rb") as stream:
                data = stream.read(4)
            return data.hex() if len(data) == 4 else f"short reply ({data.hex()})"
    except OSError as error:
        return f"{type(error).__name__}: {error}"


def probe(server, protocol, address, timeout=60):
    # Give each endpoint its own readiness deadline. An unreachable Thrift
    # address must never block a Bolt handshake on either address family.
    deadline = time.monotonic() + timeout
    while server.poll() is None:
        try:
            with socket.create_connection(address, timeout=1):
                break
        except OSError as error:
            if time.monotonic() >= deadline:
                return False, f"TCP unavailable after {timeout}s ({error})"
            time.sleep(0.25)
    else:
        return False, f"server exited with code {server.returncode}"

    if protocol == "Thrift":
        return True, "TCP connected (no RPC request)"

    # Keep the original strict assertion, but report connectivity, offered
    # versions and the single-version control separately for diagnosis.
    control = handshake(address, ONLY_51)
    with ThreadPoolExecutor(max_workers=8) as pool:
        replies = Counter(pool.map(lambda _: handshake(address, PROPOSALS), range(64)))
    passed = control == BOLT_51 and replies[BOLT_51] == 64
    return passed, (f"TCP connected, 5.1-only={control}, multi-version replies={dict(replies)}, "
                    f"5.1 selected {replies[BOLT_51]}/64")


def listeners(pid):
    # netstat includes IPv4 and IPv6. Keep only listening sockets of this child.
    if os.name != "nt":
        return []
    try:
        result = subprocess.run(["netstat", "-ano"], capture_output=True, text=True,
                                errors="replace", check=True, timeout=10)
    except (OSError, subprocess.SubprocessError) as error:
        return [f"Listener diagnostics unavailable: {error}"]
    rows = [line.strip() for line in result.stdout.splitlines()
            if line.strip().startswith("TCP") and "LISTENING" in line and line.split()[-1] == str(pid)]
    return rows or [f"No TCP LISTENING entries observed for PID {pid}"]


def probe_endpoints(server, threads, port, thrift_port):
    lines = [f"### Network probes with {threads} Bolt worker(s), PID {server.pid}"]
    failures = []
    with ThreadPoolExecutor(max_workers=4) as pool:
        tasks = {}
        for protocol, number in [("Bolt", port), ("Thrift", thrift_port)]:
            for family, host in [("IPv4", "127.0.0.1"), ("IPv6", "::1")]:
                task = pool.submit(probe, server, protocol, (host, number))
                tasks[task] = f"{protocol} {family} ({host}, port {number})"
        for task in as_completed(tasks):
            name = tasks[task]
            try:
                passed, detail = task.result()
            except Exception as error:
                passed, detail = False, repr(error)
            if not passed:
                failures.append(name)
            line = f"- {'PASS' if passed else 'FAIL'} {name}: {detail}"
            print(line, flush=True)
            lines.append(line)
    lines.extend(listeners(server.pid))
    if server.poll() is not None:
        failures.append(f"server exited with code {server.returncode}")
    return lines, failures


def bolt(threads):
    with socket.socket() as bolt_socket, socket.socket() as thrift_socket:
        bolt_socket.bind(("127.0.0.1", 0))
        thrift_socket.bind(("127.0.0.1", 0))
        port = bolt_socket.getsockname()[1]
        thrift_port = thrift_socket.getsockname()[1]

    log = LOGS / f"bolt-{threads}.log"
    with tempfile.TemporaryDirectory() as data, log.open("wb") as output:
        args = [BUILD / "eugraph-server.exe", "--data-dir", data, "--web-port", "0",
                "--thrift-port", str(thrift_port), "--bolt-port", str(port),
                "--bolt-io-threads", str(threads)]
        with subprocess.Popen(args, stdout=output, stderr=subprocess.STDOUT) as server:
            try:
                lines, failures = probe_endpoints(server, threads, port, thrift_port)
            finally:
                # Stop only this isolated child. This is not a graceful shutdown test.
                if server.poll() is None:
                    server.terminate()
                server.wait(timeout=10)

    text = log.read_text(encoding="utf-8", errors="replace")
    workers = Counter(re.findall(r"\[thread (\d+)\].*?\[bolt\] accepted connection", text))
    lines.append(f"Observed accepts per worker, including readiness connections: {dict(workers)}")
    report = "\n".join(lines) + "\n"
    print(report, flush=True)
    (LOGS / f"network-{threads}.log").write_text(report, encoding="utf-8")
    if os.environ.get("GITHUB_STEP_SUMMARY"):
        with open(os.environ["GITHUB_STEP_SUMMARY"], "a", encoding="utf-8") as summary:
            summary.write(report)
    if failures:
        raise AssertionError("Failed probes: " + ", ".join(failures))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("case", choices=["wiredtiger", "bolt-1", "bolt-4"])
    parser.add_argument("--wt-source", type=Path, default=ROOT / "third_party/wiredtiger")
    args = parser.parse_args()
    LOGS.mkdir(parents=True, exist_ok=True)
    if args.case == "wiredtiger":
        wiredtiger(args.wt_source)
    else:
        bolt(int(args.case[-1]))
