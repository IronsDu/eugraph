#!/usr/bin/env python3
"""TCK test runner: start eugraph-server, run tck_tests, stop server.

Usage:
  run_tck.py --server-bin PATH --tck-bin PATH [OPTIONS] [--] [extra tck_tests args...]
"""

import argparse
import json
import os
import re
import resource
import shutil
import signal
import socket
import subprocess
import threading
import sys
import time
from collections import Counter


def default_feature_paths() -> list[str]:
    """Feature directories used when --features is not given.

    Resolved relative to the repository, not the process CWD: the old default
    ("features") did not exist at the repo root, so tck_tests ran 0 scenarios
    and still exited 0 (Issue #304).
    """
    repo_root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    return [
        os.path.join(repo_root, "tests", "tck", "features-eugraph"),
        os.path.join(repo_root, "third_party", "openCypher", "tck", "features"),
    ]


def raise_server_stack_limit() -> None:
    """ASan doubles coroutine frame size; Create4's 109 nested CREATE clauses
    need more than the default 8 MiB stack. Set the soft limit in the child
    before exec (the hard limit still applies)."""
    try:
        _, hard = resource.getrlimit(resource.RLIMIT_STACK)
        resource.setrlimit(resource.RLIMIT_STACK, (64 * 1024 * 1024, hard))
    except (ValueError, OSError):
        pass


def tcp_probe(host: str, port: int, timeout_s: float = 1.0) -> bool:
    """Check if a TCP port is accepting connections."""
    try:
        sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        sock.settimeout(timeout_s)
        result = sock.connect_ex((host, port))
        sock.close()
        return result == 0
    except OSError:
        return False


def wait_for_server(host: str, port: int, timeout: int, pid: int) -> bool:
    """Poll until server is ready or process dies or timeout expires."""
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            wpid, status = os.waitpid(pid, os.WNOHANG)
            if wpid == pid:
                if os.WIFEXITED(status):
                    print(f"[run_tck] Server exited early with code {os.WEXITSTATUS(status)}",
                          file=sys.stderr)
                elif os.WIFSIGNALED(status):
                    print(f"[run_tck] Server killed by signal {os.WTERMSIG(status)}",
                          file=sys.stderr)
                return False
        except ChildProcessError:
            return False

        if tcp_probe(host, port, timeout_s=1.0):
            return True

        time.sleep(0.2)

    print(f"[run_tck] Server startup timed out after {timeout}s", file=sys.stderr)
    return False


def stop_server(pid: int) -> int:
    """Stop server gracefully, return exit status or -signal."""
    try:
        os.kill(pid, signal.SIGTERM)
    except ProcessLookupError:
        return 0

    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        try:
            wpid, status = os.waitpid(pid, os.WNOHANG)
            if wpid == pid:
                if os.WIFEXITED(status):
                    print(f"[run_tck] Server exited with code {os.WEXITSTATUS(status)}",
                          file=sys.stderr)
                    return os.WEXITSTATUS(status)
                elif os.WIFSIGNALED(status):
                    sig = os.WTERMSIG(status)
                    if sig == signal.SIGTERM:
                        print(f"[run_tck] Server stopped (SIGTERM)", file=sys.stderr)
                        return 0
                    print(f"[run_tck] Server killed by signal {sig}",
                          file=sys.stderr)
                    return -sig
        except ChildProcessError:
            return 0
        time.sleep(0.1)

    print("[run_tck] Server did not stop, sending SIGKILL", file=sys.stderr)
    try:
        os.kill(pid, signal.SIGKILL)
        wpid, status = os.waitpid(pid, 0)
        return -signal.SIGKILL
    except ProcessLookupError:
        return 0


def strip_ansi(text: str) -> str:
    """Remove ANSI escape sequences from text."""
    return re.sub(r'\x1b\[[0-9;]*[a-zA-Z]', '', text)


def parse_skip_reasons(stderr_text: str) -> Counter:
    """Extract [TCK] skipping: reason counts from stderr."""
    counter = Counter()
    for line in stderr_text.splitlines():
        m = re.search(r'\[TCK\] skipping: (.+)$', line)
        if m:
            counter[m.group(1).strip()] += 1
    return counter


def parse_cucumber_summary(stdout_text: str):
    """Parse cucumber summary lines for scenarios and steps."""
    scenarios = None
    steps = None

    # Scenarios: "N scenarios X passed, Y undefined, Z failed"
    m = re.search(
        r'(\d+) scenarios\s+'
        r'(\d+) passed,?\s*'
        r'(?:(\d+) undefined,?\s*)?'
        r'(\d+) failed',
        stdout_text,
    )
    if m:
        scenarios = {
            'total': int(m.group(1)),
            'passed': int(m.group(2)),
            'undefined': int(m.group(3) or 0),
            'failed': int(m.group(4)),
        }
    else:
        # "N scenarios X passed" (all passed, no failures)
        m = re.search(r'(\d+) scenarios\s+(\d+) passed', stdout_text)
        if m:
            scenarios = {
                'total': int(m.group(1)),
                'passed': int(m.group(2)),
                'undefined': 0,
                'failed': 0,
            }

    # Steps: "N steps X passed, Y skipped, Z undefined, W failed"
    m = re.search(
        r'(\d+) steps\s+'
        r'(\d+) passed,?\s*'
        r'(?:(\d+) skipped,?\s*)?'
        r'(?:(\d+) undefined,?\s*)?'
        r'(\d+) failed',
        stdout_text,
    )
    if m:
        steps = {
            'total': int(m.group(1)),
            'passed': int(m.group(2)),
            'skipped': int(m.group(3) or 0),
            'undefined': int(m.group(4) or 0),
            'failed': int(m.group(5)),
        }

    if not scenarios:
        return None
    return {'scenarios': scenarios, 'steps': steps}


def parse_report_metrics(text: str) -> dict | None:
    """Extract scenario and step metrics from a markdown TCK report."""
    metrics = {}
    section = None
    for line in text.splitlines():
        heading = re.match(r'####\s+(.+)', line)
        if heading:
            section = heading.group(1).strip().lower()
            continue
        m = re.match(r'\|\s*\*?\*?(.+?)\*?\*?\s*\|\s*\*?\*?(\d+)\*?\*?\s*\|', line)
        if m:
            key = m.group(1).strip()
            val = int(m.group(2))
            prefix = ''
            if section == 'scenarios':
                prefix = 'Scenarios '
            elif section == 'steps':
                prefix = 'Steps '
            metrics[f'{prefix}{key}'] = val
    if not metrics:
        return None
    return metrics


def generate_diff_section(baseline: dict, current: dict) -> str:
    """Generate a markdown table comparing current report against baseline."""
    rows = []
    comparisons = [
        ('Scenarios Passed', True),
        ('Scenarios Failed', False),
        ('Scenarios Undefined', False),
        ('Steps Passed', True),
        ('Steps Failed', False),
        ('Steps Skipped', False),
    ]
    for label, higher_is_better in comparisons:
        b = baseline.get(label)
        c = current.get(label)
        if b is None or c is None:
            continue
        delta = c - b
        sign = '+' if delta > 0 else ''
        emoji = ''
        if delta > 0:
            emoji = ' :white_check_mark:' if higher_is_better else ' :x:'
        elif delta < 0:
            emoji = ' :x:' if higher_is_better else ' :white_check_mark:'
        rows.append(f'| {label} | {b} | {c} | {sign}{delta}{emoji} |')

    # Pass rate
    b_total = baseline.get('Scenarios Total', 0)
    c_total = current.get('Scenarios Total', 0)
    b_passed = baseline.get('Scenarios Passed', 0)
    c_passed = current.get('Scenarios Passed', 0)
    if b_total > 0 and c_total > 0:
        b_rate = b_passed / b_total * 100
        c_rate = c_passed / c_total * 100
        delta = c_rate - b_rate
        sign = '+' if delta > 0 else ''
        emoji = ' :white_check_mark:' if delta > 0 else (' :x:' if delta < 0 else '')
        rows.append(f'| Pass Rate | {b_rate:.1f}% | {c_rate:.1f}% | {sign}{delta:.1f}%{emoji} |')

    if not rows:
        return ''

    warning = ''
    if b_total > 0 and c_total > 0 and c_rate < b_rate:
        warning = (f'> [!WARNING]\n'
                   f'> **TCK pass rate regressed**: '
                   f'{c_rate:.1f}% < {b_rate:.1f}% (main)\n\n')

    lines = ['### TCK Report vs main', '']
    if warning:
        lines.append(warning)
    lines.extend(['| Metric | main | This PR | Delta |',
                   '|--------|------|---------|-------|'])
    lines.extend(rows)
    lines.append('')
    return '\n'.join(lines)


def generate_report(summary, skip_reasons: Counter, elapsed_s: float) -> str:
    """Generate a markdown report string."""
    lines = []
    lines.append('### TCK Test Report')
    lines.append('')
    lines.append('#### Scenarios')
    lines.append('')
    lines.append('| Metric | Value |')
    lines.append('|--------|-------|')
    lines.append(f'| Total | {summary["scenarios"]["total"]} |')
    lines.append(f'| **Passed** | **{summary["scenarios"]["passed"]}** |')
    lines.append(f'| Undefined | {summary["scenarios"]["undefined"]} |')
    lines.append(f'| Failed | {summary["scenarios"]["failed"]} |')

    skipped_total = sum(skip_reasons.values())
    failed_no_skip = summary['scenarios']['failed'] - skipped_total
    lines.append(f'| AST skipped (unsupported syntax) | {skipped_total} |')
    lines.append(f'| Executed failures (query error / result mismatch) | {failed_no_skip} |')
    lines.append('')

    if summary.get('steps'):
        s = summary['steps']
        lines.append('#### Steps')
        lines.append('')
        lines.append('| Metric | Value |')
        lines.append('|--------|-------|')
        lines.append(f'| Total | {s["total"]} |')
        lines.append(f'| Passed | {s["passed"]} |')
        lines.append(f'| Skipped | {s["skipped"]} |')
        lines.append(f'| Undefined | {s["undefined"]} |')
        lines.append(f'| Failed | {s["failed"]} |')
        lines.append('')

    lines.append(f'Elapsed: {elapsed_s:.1f}s')
    lines.append('')

    if skip_reasons:
        lines.append('#### Skipped Scenarios by Reason')
        lines.append('')
        lines.append('| Reason | Count |')
        lines.append('|--------|-------|')
        for reason, count in skip_reasons.most_common():
            lines.append(f'| {reason} | {count} |')
        lines.append('')

    return '\n'.join(lines)


def _status_counts(data: dict) -> dict:
    """Count steps by status."""
    counts = {}
    for info in data.values():
        s = info['status']
        counts[s] = counts.get(s, 0) + 1
    return counts


def _status_summary(title: str, data: dict) -> str:
    """One-line status summary for a step results dict."""
    counts = _status_counts(data)
    parts = ', '.join(f'{k}={v}' for k, v in sorted(counts.items()))
    return f'{title}: {len(data)} entries ({parts})'


def parse_step_results(json_path: str) -> dict | None:
    """Parse step-level results JSON into {(scenario, step_index): {'step': step_text, 'status': status}}."""
    if not json_path or not os.path.isfile(json_path):
        print(f"[run_tck] Step results file not found: {json_path}", file=sys.stderr, flush=True)
        return None
    try:
        with open(json_path) as f:
            data = json.load(f)
        result = {}
        for entry in data:
            key = (entry.get('scenario', ''), entry.get('index', -1))
            result[key] = {
                'step': entry.get('step', ''),
                'status': entry.get('status', 'UNKNOWN'),
            }
        print(f"[run_tck] Step results: {_status_summary(json_path, result)}", flush=True)
        return result
    except (json.JSONDecodeError, OSError) as e:
        print(f"[run_tck] Could not parse step results: {e}", file=sys.stderr, flush=True)
        return None


def generate_step_diff(baseline: dict, current: dict) -> tuple[str, int]:
    """Compare step-level results and generate regression markdown.

    Always produces a section with diagnostic stats. When regressions are
    found, lists them with scenario + step detail.
    """
    if not baseline or not current:
        return '', 0

    regressions = []
    improvements = []

    baseline_keys = set(baseline.keys())
    current_keys = set(current.keys())
    common_keys = baseline_keys & current_keys
    only_baseline = baseline_keys - current_keys
    only_current = current_keys - baseline_keys

    for key in common_keys:
        b_info = baseline[key]
        c_info = current[key]
        scenario_name, step_idx = key
        step_text = b_info['step']
        b_status = b_info['status']
        c_status = c_info['status']

        if b_status == 'PASSED' and c_status != 'PASSED':
            regressions.append((scenario_name, step_idx, step_text, b_status, c_status))
        elif b_status != 'PASSED' and c_status == 'PASSED':
            improvements.append((scenario_name, step_idx, step_text, b_status, c_status))

    # Always build a section with stats
    lines = ['### Step-Level Regression', '']

    lines.append('#### Diagnostics')
    lines.append(f'- {_status_summary("Baseline", baseline)}')
    lines.append(f'- {_status_summary("Current", current)}')
    lines.append(f'- Common keys: {len(common_keys)}, '
                 f'only in baseline: {len(only_baseline)}, '
                 f'only in current: {len(only_current)}')
    lines.append('')

    # Count PASSED entries that disappeared from current as regressions
    missing_regressions = []
    for key in sorted(only_baseline):
        info = baseline[key]
        if info['status'] == 'PASSED':
            missing_regressions.append((key[0], key[1], info['step'], 'PASSED', 'MISSING'))

    if only_baseline:
        lines.append('<details>')
        lines.append('<summary>Keys only in baseline (first 10)</summary>')
        lines.append('')
        for key in sorted(only_baseline)[:10]:
            info = baseline[key]
            lines.append(f'- `[{info["status"]}] [{key[1]}] {info["step"]}` — *{key[0][:100]}*')
        if len(only_baseline) > 10:
            lines.append(f'- ... and {len(only_baseline) - 10} more')
        lines.append('')
        lines.append('</details>')
        lines.append('')

    regressions.extend(missing_regressions)

    if only_current:
        lines.append('<details>')
        lines.append('<summary>Keys only in current (first 10)</summary>')
        lines.append('')
        for key in sorted(only_current)[:10]:
            info = current[key]
            lines.append(f'- `[{info["status"]}] [{key[1]}] {info["step"]}` — *{key[0][:100]}*')
        if len(only_current) > 10:
            lines.append(f'- ... and {len(only_current) - 10} more')
        lines.append('')
        lines.append('</details>')
        lines.append('')

    if regressions:
        lines.append('> [!CAUTION]')
        lines.append(f'> **{len(regressions)} steps regressed** '
                      '(PASSED in baseline → FAILED/SKIPPED now)')
        lines.append('')
        lines.append('| Scenario | Step | Baseline | Current |')
        lines.append('|----------|------|----------|---------|')
        max_show = 50
        for scenario, idx, step, b_status, c_status in regressions[:max_show]:
            short_scenario = scenario[:80] + '...' if len(scenario) > 80 else scenario
            lines.append(f'| {short_scenario} | [{idx}] {step} | {b_status} | {c_status} |')
        if len(regressions) > max_show:
            lines.append(f'| ... | ... and {len(regressions) - max_show} more | ... | ... |')
        lines.append('')
    else:
        lines.append('> [!NOTE]')
        lines.append('> **No regressions detected** in the overlapping keys.')
        lines.append('')

    if improvements:
        lines.append('> [!TIP]')
        lines.append(f'> **{len(improvements)} steps improved** '
                      '(FAILED/SKIPPED in baseline → PASSED now)')
        lines.append('')
        lines.append('| Scenario | Step | Baseline | Current |')
        lines.append('|----------|------|----------|---------|')
        max_show = 20
        for scenario, idx, step, b_status, c_status in improvements[:max_show]:
            short_scenario = scenario[:80] + '...' if len(scenario) > 80 else scenario
            lines.append(f'| {short_scenario} | [{idx}] {step} | {b_status} | {c_status} |')
        if len(improvements) > max_show:
            lines.append(f'| ... | ... and {len(improvements) - max_show} more | ... | ... |')
        lines.append('')

    return '\n'.join(lines), len(regressions)


def fail_on_regression_requested() -> bool:
    """Whether a new regression should fail the run.

    Read at call time, not at configure time: CMake bakes add_test's command line when
    it configures, but CI sets TCK_FAIL_ON_REGRESSION only for the step that runs ctest.
    A configure-time check therefore never sees it.
    """
    import os
    return os.environ.get("TCK_FAIL_ON_REGRESSION", "") not in ("", "0")


def main():
    parser = argparse.ArgumentParser(
        description="Run TCK tests with a managed eugraph-server instance")
    parser.add_argument("--server-bin", required=True,
                        help="Path to eugraph-server binary")
    parser.add_argument("--tck-bin", required=True,
                        help="Path to tck_tests binary")
    parser.add_argument("--port", type=int, default=9999,
                        help="Server port (default: 9999)")
    parser.add_argument("--host", default="127.0.0.1",
                        help="Server bind address (default: 127.0.0.1)")
    parser.add_argument("--data-dir", default="/tmp/eugraph_tck_data",
                        help="WiredTiger data directory (default: /tmp/eugraph_tck_data)")
    parser.add_argument("--features", action="append", default=None,
                        help="Feature file or directory；可重复指定多个（例如上游 TCK 目录 + 我们自己的目录）"
                             "（默认 features/）")
    parser.add_argument("--timeout", type=int, default=30,
                        help="Server startup timeout in seconds (default: 30). "
                             "It does not limit scenario execution; use --tck-timeout for that")
    parser.add_argument("--tck-timeout", type=int, default=0,
                        help="Wall-clock limit in seconds for tck_tests execution (default: 0 = unlimited). "
                             "On expiry the runner is killed, the last started scenario is reported, "
                             "and the run fails (Issue #304: a hung scenario otherwise never converges)")
    parser.add_argument("--keep-data", action="store_true",
                        help="Keep data directory after test")
    parser.add_argument("--report", default=None,
                        help="Write markdown report to this file path")
    parser.add_argument("--baseline-report", default=None,
                        help="Path to baseline TCK report for comparison")
    parser.add_argument("--step-results-file", default=None,
                        help="Path to step-level results JSON (generated by tck_tests)")
    parser.add_argument("--fail-on-regression", action="store_true",
                        help="与 --step-baseline-file 比对出新增回归时以非零码退出；"
                             "默认关闭（本地不传基线时行为不变）。"
                             "环境变量 TCK_FAIL_ON_REGRESSION 也能打开它——"
                             "CMake 在【配置期】就把 add_test 的命令行固化了，"
                             "而 CI 是在【运行 ctest 那一步】才设这个变量，"
                             "所以必须在这里于运行期读取，否则永远读不到")
    parser.add_argument("--step-baseline-file", default=None,
                        help="Path to step-level baseline JSON for comparison")
    parser.add_argument("extra", nargs=argparse.REMAINDER,
                        help="Extra arguments passed to tck_tests")

    args = parser.parse_args()
    fail_on_regression = False

    # ---- Validate binaries ----
    if not os.path.isfile(args.server_bin):
        print(f"[run_tck] Server binary not found: {args.server_bin}", file=sys.stderr)
        sys.exit(1)
    if not os.path.isfile(args.tck_bin):
        print(f"[run_tck] tck_tests binary not found: {args.tck_bin}", file=sys.stderr)
        sys.exit(1)

    # ---- Resolve TCK feature paths (fail fast, before starting the server) ----
    features = args.features if args.features else [p for p in default_feature_paths() if os.path.isdir(p)]
    if not features:
        print("[run_tck] ERROR: no --features given and no default TCK feature directory exists "
              "(expected tests/tck/features-eugraph or third_party/openCypher/tck/features); "
              "refusing to run 0 scenarios as a success", file=sys.stderr)
        sys.exit(2)
    missing = [f for f in features if not os.path.exists(f)]
    if missing:
        print(f"[run_tck] ERROR: feature path(s) not found: {', '.join(missing)}", file=sys.stderr)
        sys.exit(2)

    # ---- Prepare data directory ----
    if os.path.exists(args.data_dir):
        print(f"[run_tck] Cleaning data directory: {args.data_dir}")
        shutil.rmtree(args.data_dir)

    # ---- Start server ----
    server_cmd = [args.server_bin, "--thrift-port", str(args.port), "--bolt-port", "0",
                  "--data-dir", args.data_dir,
                  # TCK data is disposable and each scenario drops its graph;
                  # fsync per transaction only slows the suite down.
                  "--wt-txn-sync", "none"]
    print(f"[run_tck] Starting server: {' '.join(server_cmd)}", flush=True)

    server_log = open("/tmp/eugraph_tck_server.log", "w")
    server_proc = subprocess.Popen(
        server_cmd,
        stdin=subprocess.DEVNULL,
        stdout=server_log,
        stderr=subprocess.STDOUT,
        preexec_fn=raise_server_stack_limit,
    )

    # ---- Wait for server ----
    print(f"[run_tck] Waiting for server on {args.host}:{args.port} "
          f"(timeout={args.timeout}s)...", flush=True)
    if not wait_for_server(args.host, args.port, args.timeout, server_proc.pid):
        print("[run_tck] Server failed to start", file=sys.stderr, flush=True)
        stop_server(server_proc.pid)
        sys.exit(1)

    print(f"[run_tck] Server ready", flush=True)

    # ---- Diagnostic telemetry (Issue #464 Plan B: draft-only CI probe) ----
    def _diag_env() -> None:
        try:
            uname = " ".join(os.uname())
            asan_opt = os.environ.get("ASAN_OPTIONS", "(unset)")
            nproc = os.cpu_count()
            try:
                mmap_bits = open("/proc/sys/vm/mmap_rnd_bits").read().strip()
            except OSError:
                mmap_bits = "unreadable"
            ldd_asan = ""
            try:
                out = subprocess.check_output(["ldd", args.server_bin], text=True, timeout=5)
                ldd_asan = "; ".join(l.strip() for l in out.splitlines() if "asan" in l)
            except Exception:
                pass
            dpkg_asan = ""
            try:
                dpkg_asan = subprocess.check_output(
                    ["dpkg-query", "-W", "-f=${Package}=${Version}", "libasan8"],
                    text=True, stderr=subprocess.DEVNULL, timeout=5,
                ).strip()
            except Exception:
                pass
            df_out = ""
            try:
                df_out = subprocess.check_output(
                    ["df", "-Th", args.data_dir], text=True, stderr=subprocess.DEVNULL, timeout=5
                ).splitlines()[-1]
            except Exception:
                pass
            print(f"[DIAG-ENV] uname={uname} | nproc={nproc} | mmap_rnd_bits={mmap_bits}", flush=True)
            print(f"[DIAG-ENV] ASAN_OPTIONS={asan_opt} | {dpkg_asan} | {ldd_asan}", flush=True)
            print(f"[DIAG-ENV] data_dir_fs={df_out} | gdb={shutil.which('gdb')}", flush=True)
        except Exception as e:
            print(f"[DIAG-ENV] error: {e}", flush=True)

    _diag_env()

    clk_tck = float(os.sysconf(os.sysconf_names["SC_CLK_TCK"]))

    def _read_proc(pid: int) -> dict:
        info = {"rss": -1.0, "vsz": -1.0, "thr": -1, "vma": -1, "u": 0.0, "s": 0.0, "minflt": 0, "majflt": 0}
        try:
            with open(f"/proc/{pid}/status") as f:
                for line in f:
                    if line.startswith("VmRSS:"):
                        info["rss"] = int(line.split()[1]) / 1024.0
                    elif line.startswith("VmSize:"):
                        info["vsz"] = int(line.split()[1]) / 1024.0
                    elif line.startswith("Threads:"):
                        info["thr"] = int(line.split()[1])
            with open(f"/proc/{pid}/maps") as f:
                info["vma"] = sum(1 for _ in f)
            with open(f"/proc/{pid}/stat") as f:
                raw = f.read()
            rest = raw[raw.rfind(")") + 2:].split()
            info["minflt"] = int(rest[7])
            info["majflt"] = int(rest[9])
            info["u"] = int(rest[11]) / clk_tck
            info["s"] = int(rest[12]) / clk_tck
        except OSError:
            pass
        return info

    def _read_host() -> dict:
        h = {"mem_avail": -1.0, "swap_free": -1.0, "cpu": [0] * 8}
        try:
            with open("/proc/meminfo") as f:
                for line in f:
                    if line.startswith("MemAvailable:"):
                        h["mem_avail"] = int(line.split()[1]) / 1024.0
                    elif line.startswith("SwapFree:"):
                        h["swap_free"] = int(line.split()[1]) / 1024.0
            with open("/proc/stat") as f:
                parts = f.readline().split()
                if parts and parts[0] == "cpu":
                    h["cpu"] = [int(x) for x in parts[1:9]]
        except OSError:
            pass
        return h

    def _read_threads(pid: int) -> list[tuple[float, float, str, str]]:
        out = []
        try:
            for tid in os.listdir(f"/proc/{pid}/task"):
                try:
                    raw = open(f"/proc/{pid}/task/{tid}/stat").read()
                    lpar = raw.find("(")
                    rpar = raw.rfind(")")
                    comm = raw[lpar + 1:rpar]
                    rest = raw[rpar + 2:].split()
                    u = int(rest[11]) / clk_tck
                    s = int(rest[12]) / clk_tck
                    out.append((u + s, s, tid, comm))
                except OSError:
                    pass
        except OSError:
            pass
        out.sort(reverse=True)
        return out[:10]

    diag_state = {
        "srv_prev": _read_proc(server_proc.pid),
        "tck_prev": None,
        "host_prev": _read_host(),
        "srv_log_pos": 0,
        "lbl_client": [],
        "t_snap": None,
        "cur_s": 0,
        "snaps": 0,
        "last_wall": time.monotonic(),
    }

    def _drain_srv_took() -> list[int]:
        tooks = []
        try:
            with open("/tmp/eugraph_tck_server.log", "rb") as f:
                f.seek(diag_state["srv_log_pos"])
                chunk = f.read()
                diag_state["srv_log_pos"] = f.tell()
            is_lbl = False
            for line in chunk.decode("utf-8", errors="replace").splitlines():
                if "executeCypher start" in line:
                    is_lbl = "query='MATCH (n) RETURN labels(n)'" in line
                elif is_lbl and "executeCypher stream done" in line:
                    m = re.search(r"took=(\d+)ms", line)
                    if m:
                        tooks.append(int(m.group(1)))
                    is_lbl = False
        except OSError:
            pass
        return tooks

    def _emit_diag(cur_s: int, tck_pid: int) -> None:
        try:
            now = time.monotonic()
            dt = max(0.001, now - diag_state["last_wall"])
            diag_state["last_wall"] = now
            sp = _read_proc(server_proc.pid)
            tp = _read_proc(tck_pid)
            hp = _read_host()
            sp0 = diag_state["srv_prev"]
            tp0 = diag_state["tck_prev"] or tp
            hp0 = diag_state["host_prev"]
            du_s, ds_s = sp["u"] - sp0["u"], sp["s"] - sp0["s"]
            du_t, ds_t = tp["u"] - tp0["u"], tp["s"] - tp0["s"]
            dflt_s = sp["minflt"] - sp0["minflt"]
            dmaj_s = sp["majflt"] - sp0["majflt"]
            dflt_t = tp["minflt"] - tp0["minflt"]
            dcpu = [hp["cpu"][i] - hp0["cpu"][i] for i in range(len(hp["cpu"]))]
            steal = dcpu[7] / clk_tck if len(dcpu) > 7 else 0.0
            iow = dcpu[4] / clk_tck if len(dcpu) > 4 else 0.0
            diag_state["srv_prev"] = sp
            diag_state["tck_prev"] = tp
            diag_state["host_prev"] = hp

            cl = sorted(diag_state["lbl_client"])
            diag_state["lbl_client"] = []
            c_p50 = cl[len(cl) // 2] if cl else -1.0
            st = sorted(_drain_srv_took())
            s_p50 = st[len(st) // 2] if st else -1
            s_avg = (sum(st) / len(st)) if st else -1.0
            print(
                f"[DIAG] s={cur_s:4d} snaps={diag_state['snaps']:4d} dt={dt:5.1f}s | "
                f"lbl cli_p50={c_p50:5.2f}ms(n={len(cl)}) srv_took p50={s_p50}ms avg={s_avg:5.2f}ms(n={len(st)}) | "
                f"srv: rss={sp['rss']:.0f}MB vsz={sp['vsz']:.0f}MB thr={sp['thr']} vma={sp['vma']} du={du_s:.1f}s ds={ds_s:.1f}s flt={dflt_s}/{dmaj_s} | "
                f"tck: rss={tp['rss']:.0f}MB vma={tp['vma']} du={du_t:.1f}s ds={ds_t:.1f}s flt={dflt_t} | "
                f"host: memAvail={hp['mem_avail']:.0f}MB swapFree={hp['swap_free']:.0f}MB steal={steal:.1f}s iow={iow:.1f}s",
                flush=True,
            )
            if cur_s in (500, 2000, 3500):
                s_top = ", ".join(f"{c}({tid}):tot={tot:.1f}s/sys={sy:.1f}s" for tot, sy, tid, c in _read_threads(server_proc.pid)[:6])
                t_top = ", ".join(f"{c}({tid}):tot={tot:.1f}s/sys={sy:.1f}s" for tot, sy, tid, c in _read_threads(tck_pid)[:6])
                print(f"[DIAG-THR] s={cur_s} srv_top=[{s_top}]", flush=True)
                print(f"[DIAG-THR] s={cur_s} tck_top=[{t_top}]", flush=True)
            if cur_s == 2500 and shutil.which("gdb"):
                for label, pid in (("srv", server_proc.pid), ("tck", tck_pid)):
                    try:
                        cmd = ["gdb", "-batch", "-p", str(pid), "-ex", "thread apply all bt 12"]
                        if shutil.which("sudo"):
                            cmd = ["sudo", "-n"] + cmd
                        out = subprocess.check_output(cmd, text=True, stderr=subprocess.DEVNULL, timeout=20)
                        blocks = out.split("\nThread ")
                        print(f"[DIAG-GDB] {label} active threads:", flush=True)
                        shown = 0
                        for blk in blocks[1:]:
                            if any(idle in blk for idle in ("epoll_wait", "pthread_cond_wait", "pthread_cond_timedwait", "__wt_cond_wait", "poll (", "nanosleep")):
                                continue
                            print("  Thread " + blk.splitlines()[0], flush=True)
                            for fl in blk.splitlines()[1:13]:
                                print(f"    {fl}", flush=True)
                            shown += 1
                            if shown >= 8:
                                break
                        if shown == 0:
                            print("  (all threads idle at snapshot instant)", flush=True)
                    except Exception as ge:
                        print(f"[DIAG-GDB] {label} failed: {ge}", flush=True)
        except Exception as e:
            print(f"[DIAG] error: {e}", flush=True)

    # ---- Run tck_tests ----
    tck_cmd = [args.tck_bin] + features + args.extra
    env = os.environ.copy()
    env["EUGRAPH_HOST"] = args.host
    env["EUGRAPH_PORT"] = str(args.port)
    if args.step_results_file:
        env["TCK_STEP_RESULTS_PATH"] = args.step_results_file

    print(f"[run_tck] Running: {' '.join(tck_cmd)}", flush=True)
    sys.stdout.flush()
    tck_start = time.monotonic()

    class _Result:
        stdout = ""
        stderr = ""
        returncode = 0

    tck_result = _Result()
    tck_proc = subprocess.Popen(tck_cmd, env=env, stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, text=True, bufsize=1)

    # Stream the cucumber (stdout) and spdlog (stderr) output live. The old
    # code buffered both pipes and printed them only after the child exited, so
    # a runner shutdown (SIGTERM) lost every scenario/query line. The report
    # still uses the accumulated text; nothing is printed twice.
    out_chunks: list[str] = []
    err_chunks: list[str] = []
    last_scenario = [""]

    diag_points = {1, 250, 500, 750, 1000, 1250, 1500, 1750, 2000, 2250, 2500, 2750, 3000, 3250, 3500, 3750, 4000, 4050, 4065}
    diag_lock = threading.Lock()

    def _pump(stream, sink, chunks) -> None:
        try:
            for line in stream:
                chunks.append(line)
                clean = strip_ansi(line)
                # tck_tests logs scenario starts via spdlog (stdout/stderr) as
                # "=== Scenario N (graph: ...) ==="; the cucumber formatter may
                # also print "Scenario: ..." to stdout. Track either.
                if "=== Scenario " in clean or "Scenario:" in clean:
                    last_scenario[0] = clean.strip()
                if "=== Scenario " in clean or "snapshot: nodes=" in clean or "distinct labels:" in clean:
                    with diag_lock:
                        m = re.search(r"=== Scenario (\d+) ", clean)
                        if m:
                            cur_s = int(m.group(1))
                            diag_state["cur_s"] = cur_s
                            diag_state["t_snap"] = None
                            if cur_s in diag_points:
                                _emit_diag(cur_s, tck_proc.pid)
                        elif "snapshot: nodes=" in clean:
                            diag_state["t_snap"] = time.perf_counter()
                            diag_state["snaps"] += 1
                        elif "distinct labels:" in clean and diag_state["t_snap"] is not None:
                            diag_state["lbl_client"].append((time.perf_counter() - diag_state["t_snap"]) * 1000.0)
                            diag_state["t_snap"] = None
                sink.write(line)
                sink.flush()
        finally:
            try:
                stream.close()
            except Exception:
                pass

    out_thread = threading.Thread(target=_pump,
                                  args=(tck_proc.stdout, sys.stdout, out_chunks),
                                  daemon=True)
    err_thread = threading.Thread(target=_pump,
                                  args=(tck_proc.stderr, sys.stderr, err_chunks),
                                  daemon=True)
    stop_heartbeat = threading.Event()

    def _heartbeat() -> None:
        # Also emit a periodic elapsed-time line for runs whose scenario output
        # is sparse or still stuck in the child's stdio buffer.
        while not stop_heartbeat.wait(60):
            print(f"[run_tck] TCK still running ({time.monotonic() - tck_start:.0f}s)", flush=True)

    heartbeat = threading.Thread(target=_heartbeat, daemon=True)
    out_thread.start()
    err_thread.start()
    heartbeat.start()
    timed_out = False
    tck_deadline = tck_start + args.tck_timeout if args.tck_timeout > 0 else None
    try:
        while True:
            try:
                tck_result.returncode = tck_proc.wait(timeout=1.0)
                break
            except subprocess.TimeoutExpired:
                if tck_deadline is not None and time.monotonic() >= tck_deadline:
                    timed_out = True
                    print(f"[run_tck] TCK exceeded --tck-timeout {args.tck_timeout}s; terminating",
                          file=sys.stderr, flush=True)
                    tck_proc.terminate()
                    try:
                        tck_result.returncode = tck_proc.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        tck_proc.kill()
                        tck_result.returncode = tck_proc.wait()
                    break
    finally:
        stop_heartbeat.set()
        out_thread.join(timeout=5)
        err_thread.join(timeout=5)
    tck_result.stdout = ''.join(out_chunks)
    tck_result.stderr = ''.join(err_chunks)
    tck_elapsed = time.monotonic() - tck_start

    print(f"[run_tck] tck_tests finished in {tck_elapsed:.1f}s "
          f"(exit={tck_result.returncode})", flush=True)

    # A run that executed no scenario is not a pass: it means the feature paths
    # are wrong/missing (the old default "features" silently did exactly that).
    summary = parse_cucumber_summary(strip_ansi(tck_result.stdout or ''))
    scenarios_total = summary['scenarios']['total'] if summary else 0
    zero_scenarios = scenarios_total == 0
    if timed_out:
        print(f"[run_tck] Last started scenario: {last_scenario[0] or '(unknown)'}",
              file=sys.stderr, flush=True)
    elif zero_scenarios:
        print(f"[run_tck] ERROR: 0 TCK scenarios executed (features: {' '.join(features)}); "
              "treating the run as a failure", file=sys.stderr, flush=True)

    # ---- Generate report ----
    if args.report:
        skip_reasons = parse_skip_reasons(tck_result.stderr or '')
        if summary:
            report = generate_report(summary, skip_reasons, tck_elapsed)

            # Append baseline diff if available
            baseline_path = args.baseline_report or os.environ.get('TCK_BASELINE_REPORT_PATH')
            if baseline_path and os.path.isfile(baseline_path):
                try:
                    with open(baseline_path) as f:
                        baseline_text = f.read()
                    baseline_metrics = parse_report_metrics(baseline_text)
                    current_metrics = parse_report_metrics(report)
                    if baseline_metrics and current_metrics:
                        diff_section = generate_diff_section(baseline_metrics, current_metrics)
                        if diff_section:
                            report = report + '\n' + diff_section
                            print("[run_tck] Baseline comparison appended", flush=True)
                except OSError as e:
                    print(f"[run_tck] Could not read baseline report: {e}",
                          file=sys.stderr, flush=True)

            # Append step-level diff if available
            step_results_path = args.step_results_file or os.environ.get('TCK_STEP_RESULTS_PATH')
            step_baseline_path = args.step_baseline_file or os.environ.get('TCK_STEP_BASELINE_PATH')
            print(f"[run_tck] Step results file arg/env: {step_results_path or '(not set)'}", flush=True)
            print(f"[run_tck] Step baseline file arg/env: {step_baseline_path or '(not set)'}", flush=True)
            if step_results_path and os.path.isfile(step_results_path):
                print(f"[run_tck] Step results file exists (size={os.path.getsize(step_results_path)})", flush=True)
                current_steps = parse_step_results(step_results_path)
                baseline_steps = None
                if step_baseline_path:
                    if os.path.isfile(step_baseline_path):
                        print(f"[run_tck] Step baseline file exists (size={os.path.getsize(step_baseline_path)})", flush=True)
                        baseline_steps = parse_step_results(step_baseline_path)
                    else:
                        print(f"[run_tck] Step baseline file NOT FOUND: {step_baseline_path}", flush=True)
                else:
                    print(f"[run_tck] No step baseline path provided", flush=True)
                if current_steps and baseline_steps:
                    step_diff, regression_count = generate_step_diff(baseline_steps, current_steps)
                    if step_diff:
                        report = report + '\n' + step_diff
                        print(f"[run_tck] Step-level comparison appended", flush=True)
                    if regression_count:
                        print(f"[run_tck] {regression_count} step-level regression(s) vs baseline", flush=True)
                        if fail_on_regression_requested():
                            fail_on_regression = True
                elif current_steps:
                    print(f"[run_tck] Skipping step comparison (baseline has no entries or missing)", flush=True)
            else:
                if step_results_path:
                    print(f"[run_tck] Step results file NOT FOUND: {step_results_path}", flush=True)
                else:
                    print(f"[run_tck] No step results file path configured", flush=True)

            with open(args.report, 'w') as f:
                f.write(report + '\n')
            print(f"[run_tck] Report written to {args.report}", flush=True)
        else:
            print("[run_tck] WARNING: Could not parse cucumber summary, "
                  "report not generated", file=sys.stderr, flush=True)

    # ---- Stop server ----
    server_status = stop_server(server_proc.pid)

    server_log.close()

    # ---- Clean up ----
    if not args.keep_data and os.path.exists(args.data_dir):
        shutil.rmtree(args.data_dir)

    # ---- Report ----
    server_crashed = False
    if server_status < 0:
        print(f"[run_tck] WARNING: Server crashed (signal {abs(server_status)})",
              file=sys.stderr, flush=True)
        server_crashed = True
        server_log_path = "/tmp/eugraph_tck_server.log"
        try:
            with open(server_log_path) as f:
                lines = f.readlines()
                tail = lines[-100:] if len(lines) > 100 else lines
                print(f"[run_tck] Server log tail ({len(tail)} lines):",
                      file=sys.stderr, flush=True)
                for line in tail:
                    print(f"[server] {line.rstrip()}", file=sys.stderr, flush=True)
        except OSError as e:
            print(f"[run_tck] Could not read server log: {e}",
                  file=sys.stderr, flush=True)
    elif server_status != 0:
        print(f"[run_tck] WARNING: Server exited with non-zero code {server_status}",
              file=sys.stderr, flush=True)

    if server_crashed or server_status != 0:
        print("[run_tck] Failing due to server crash", file=sys.stderr, flush=True)
        sys.exit(1)

    if timed_out:
        print(f"[run_tck] Failing: tck_tests exceeded --tck-timeout {args.tck_timeout}s "
              f"(last scenario: {last_scenario[0] or 'unknown'})", file=sys.stderr, flush=True)
        sys.exit(1)
    if zero_scenarios:
        sys.exit(1)

    # 场景失败本身不改变退出码（项目有已知且容忍的偏差）；
    # 只有显式要求（CI）且相对基线出现新增回归时才失败。
    if fail_on_regression:
        print("[run_tck] Failing due to TCK step regressions vs baseline", file=sys.stderr, flush=True)
        sys.exit(1)

    print(f"[run_tck] tck_tests exit code: {tck_result.returncode} (ignored)", flush=True)
    sys.exit(0)


if __name__ == "__main__":
    main()
