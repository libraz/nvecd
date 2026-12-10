#!/usr/bin/env python3
"""Run the benchmark binaries one after another and summarize what they recorded.

Each binary runs with NVECD_BENCH_PROFILE set to the chosen profile and writes
its GoogleTest JSON report next to its stdout log in <build-dir>/benchmark-results/,
as <profile>-<run>.json and .log. <profile>-summary.txt holds one entry per
case: its seconds and the figures it recorded, leaving out the "detail." ones
(sizes and curve points), which only the JSON carries. <profile>-run.json records version, commit, build
type, profile and host.

The quick profile runs the stream benchmark at its default configuration; the
full profile runs it once per context_buffer_size 20/100 and retract_on_evict
0/1, the matrix docs/en/performance.md publishes.

Usage:
  run-benchmarks.py [--profile quick|full] [--build-dir DIR]

Exit status: 0 when every case passed, 1 when a case failed or a binary is missing.
"""

from __future__ import annotations

import argparse
import datetime
import json
import os
import platform
import subprocess
import sys
import textwrap
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

DETAIL_PREFIX = "detail."

# Keys of a gtest test case object the summary leaves out: gtest's own, and the profile its header states.
HIDDEN_KEYS = {"name", "file", "line", "status", "result", "timestamp", "time", "classname", "failures",
              "type_param", "value_param", "profile"}

STREAM_CASE = "StreamScaleBenchmark.DISABLED_StreamScale"


def runs(profile: str) -> list[tuple[str, str, dict[str, str], str]]:
    """(binary, label, extra environment, gtest filter) for each run, in order."""
    planned = [
        ("feed_benchmark", "feed", {}, "*"),
        ("similarity_benchmark", "similarity", {}, "*"),
        ("ann_recall_benchmark", "ann_recall", {}, "*"),
    ]
    if profile == "quick":
        planned.append(("stream_scale_benchmark", "stream", {}, STREAM_CASE))
    else:
        for buffer_size in ("20", "100"):
            for retract in ("0", "1"):
                planned.append((
                    "stream_scale_benchmark",
                    f"stream-buf{buffer_size}-retract{retract}",
                    {"NVECD_BENCH_CTX_BUFFER_SIZE": buffer_size, "NVECD_BENCH_RETRACT_ON_EVICT": retract},
                    STREAM_CASE,
                ))
    return planned


def cache_value(build_dir: Path, key: str) -> str:
    cache = build_dir / "CMakeCache.txt"
    if not cache.is_file():
        return "unknown"
    for line in cache.read_text(encoding="utf-8", errors="replace").splitlines():
        if line.startswith(key + ":"):
            return line.split("=", 1)[1] if "=" in line else "unknown"
    return "unknown"


def git_describe() -> str:
    try:
        return subprocess.run(["git", "-C", str(ROOT), "describe", "--tags", "--always", "--dirty"],
                              capture_output=True, text=True, check=True).stdout.strip()
    except (OSError, subprocess.CalledProcessError):
        return "unknown"


def cpu_name() -> str:
    if sys.platform == "darwin":
        try:
            return subprocess.run(["sysctl", "-n", "machdep.cpu.brand_string"], capture_output=True, text=True,
                                  check=True).stdout.strip()
        except (OSError, subprocess.CalledProcessError):
            return platform.processor() or "unknown"
    try:
        for line in Path("/proc/cpuinfo").read_text(encoding="utf-8").splitlines():
            if line.startswith("model name"):
                return line.split(":", 1)[1].strip()
    except OSError:
        pass
    return platform.processor() or "unknown"


def cases(report: Path) -> list[dict]:
    """Every test case object in a gtest JSON report; empty when the binary wrote none."""
    try:
        data = json.loads(report.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return []
    return [case for suite in data.get("testsuites", []) for case in suite.get("testsuite", [])]


def summary_lines(label: str, case: dict, width: int = 110) -> list[str]:
    name = case["name"].removeprefix("DISABLED_")
    seconds = float(case.get("time", "0s").rstrip("s"))
    failed = bool(case.get("failures"))
    figures = [f"{key}={value}" for key, value in case.items()
               if key not in HIDDEN_KEYS and not key.startswith(DETAIL_PREFIX)]
    head = f"{label:<24} {name:<50} {seconds:7.1f}{'  FAILED' if failed else ''}"
    body = textwrap.wrap(" ".join(figures), width=width, initial_indent="    ", subsequent_indent="    ",
                         break_on_hyphens=False)
    return [head, *body]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--profile", choices=("quick", "full"), default="quick")
    parser.add_argument("--build-dir", default=str(ROOT / "build-release"))
    args = parser.parse_args()

    build_dir = Path(args.build_dir).resolve()
    out_dir = build_dir / "benchmark-results"
    out_dir.mkdir(parents=True, exist_ok=True)

    build_type = cache_value(build_dir, "CMAKE_BUILD_TYPE")
    meta = {
        "profile": args.profile,
        "version": cache_value(build_dir, "CMAKE_PROJECT_VERSION"),
        "commit": git_describe(),
        "build_type": build_type,
        "build_dir": str(build_dir),
        "host": f"{platform.system()} {platform.machine()} {cpu_name()}",
        "started": datetime.datetime.now().astimezone().isoformat(timespec="seconds"),
    }
    if build_type != "Release":
        print(f"warning: {build_dir} is configured as {build_type}, not Release; its figures compare to nothing",
              file=sys.stderr)

    status = 0
    lines: list[str] = []
    wall_start = time.monotonic()
    for binary, label, extra_env, gtest_filter in runs(args.profile):
        executable = build_dir / "bin" / binary
        stem = f"{args.profile}-{label}"
        report = out_dir / f"{stem}.json"
        log = out_dir / f"{stem}.log"
        if not executable.is_file():
            print(f"missing {executable}; build it first", file=sys.stderr)
            lines.append(f"{label:<24} binary missing")
            status = 1
            continue
        # A report left by an earlier run must not be read as this run's.
        report.write_text("", encoding="utf-8")
        env = dict(os.environ, NVECD_BENCH_PROFILE=args.profile, **extra_env)
        command = [str(executable), "--gtest_also_run_disabled_tests", f"--gtest_filter={gtest_filter}",
                   f"--gtest_output=json:{report}"]
        print(f"{label:<24} ...", end="", flush=True)
        started = time.monotonic()
        with log.open("w", encoding="utf-8") as handle:
            returncode = subprocess.run(command, env=env, stdout=handle, stderr=subprocess.STDOUT).returncode
        print(f" {time.monotonic() - started:6.1f} s{'' if returncode == 0 else '  FAILED, see ' + str(log)}")
        if returncode != 0:
            status = 1
        recorded = cases(report)
        if not recorded:
            lines.append(f"{label:<24} no report; see {log}")
            status = 1
        for case in recorded:
            lines.extend(summary_lines(label, case))
    meta["wall_seconds"] = round(time.monotonic() - wall_start, 1)

    header = [
        f"nvecd benchmarks  profile={meta['profile']}  version={meta['version']}  commit={meta['commit']}"
        f"  build={meta['build_type']}",
        f"host: {meta['host']}  started: {meta['started']}  wall: {meta['wall_seconds']} s",
        f"results: {out_dir}",
        "",
        f"{'binary':<24} {'case':<50} {'seconds':>7}",
    ]
    summary = "\n".join(header + lines) + "\n"
    (out_dir / f"{args.profile}-summary.txt").write_text(summary, encoding="utf-8")
    (out_dir / f"{args.profile}-run.json").write_text(json.dumps(meta, indent=2, sort_keys=True) + "\n",
                                                      encoding="utf-8")
    print()
    print(summary, end="")
    return status


if __name__ == "__main__":
    sys.exit(main())
