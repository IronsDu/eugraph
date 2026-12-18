"""Standalone Windows CI probes. Run each mode separately so one failure cannot hide another."""

import argparse
import difflib
import re
import shutil
import socket
import subprocess
import tempfile
import time
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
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


def handshake(port):
    with socket.create_connection(("127.0.0.1", port), timeout=5) as conn:
        # Bolt magic and four proposals, starting with 5.1.
        conn.sendall(bytes.fromhex("6060b017 00000105 00000005 00000404 00000000"))
        version = conn.makefile("rb").read(4)
        if version != bytes.fromhex("00000105"):
            raise AssertionError(f"Unexpected Bolt version: {version.hex()}")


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
                deadline = time.monotonic() + 60
                while True:
                    if server.poll() is not None:
                        raise RuntimeError(f"Server exited during startup: {server.returncode}")
                    try:
                        with socket.create_connection(("127.0.0.1", thrift_port), timeout=1):
                            break  # Thrift starts only after all Bolt listeners are bound.
                    except OSError:
                        if time.monotonic() >= deadline:
                            raise TimeoutError("Server startup exceeded 60 seconds")
                        time.sleep(0.25)

                with ThreadPoolExecutor(max_workers=8) as pool:
                    list(pool.map(handshake, [port] * 64))
                if server.poll() is not None:
                    raise RuntimeError(f"Server exited during handshakes: {server.returncode}")
                print(f"Bolt threads={threads}: 64/64 handshakes succeeded")
            finally:
                # Stop only this isolated child. This is not a graceful shutdown test.
                if server.poll() is None:
                    server.terminate()
                server.wait(timeout=10)

    text = log.read_text(encoding="utf-8", errors="replace")
    workers = Counter(re.findall(r"\[thread (\d+)\].*?\[bolt\] accepted connection", text))
    print("Observed accepts per worker (diagnostic only):", dict(workers))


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
