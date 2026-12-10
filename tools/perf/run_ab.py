#!/usr/bin/env python3
"""Build and compare the pipeline performance of two revisions.

This is the orchestrator behind the pull-request performance job (and the
same script works locally). It:

1. copies the harness (this directory) into the baseline tree, so both
   revisions are measured by *identical* code - the baseline commit usually
   predates the harness;
2. configures and builds ``dsp_bench`` and/or ``pipeline_bench`` in each tree
   with the same flags (Release, no ``-march``: the flags the plugin ships);
3. runs the two binaries round-robin, alternating which one goes first, so
   machine drift affects both sides of a pair;
4. pairs the JSON reports and asks ``compare.py`` for the median ratio and its
   confidence interval, failing only on a confirmed gated regression.

There are no checked-in absolute budgets: the baseline is built and measured
in the same job, on the same machine, which is what makes the result
independent of the commit (and of the runner's speed).

Typical local use::

    git worktree add /tmp/gm-base $(git merge-base origin/master HEAD)
    python3 tools/perf/run_ab.py --base-dir /tmp/gm-base --head-dir . --bench dsp

The two build directories are kept between runs, so a second invocation only
rebuilds what changed.
"""

from __future__ import annotations

import argparse
import json
import os
import platform
import shutil
import subprocess
import sys
import time
from pathlib import Path

BENCH_TARGETS = {"dsp": "dsp_bench", "pipeline": "pipeline_bench"}


def log(message: str) -> None:
    print(message, flush=True)


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base-dir", required=True, help="baseline source tree")
    parser.add_argument("--head-dir", required=True, help="pull-request source tree")
    parser.add_argument(
        "--bench",
        choices=["dsp", "pipeline", "both"],
        default="both",
        help="which harness(es) to build and run (default both)",
    )
    parser.add_argument("--rounds", type=int, default=7, help="paired rounds per bench (default 7)")
    parser.add_argument("--out", default="perf-results", help="output directory")
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 2)
    parser.add_argument("--no-build", action="store_true", help="use existing build directories")
    parser.add_argument("--base-bin", default=None, help="baseline dsp_bench binary override")
    parser.add_argument("--head-bin", default=None, help="head dsp_bench binary override")
    parser.add_argument(
        "--pipeline-bin",
        default=None,
        help="binary override shared by both sides (single-binary A/B for debugging)",
    )
    parser.add_argument("--cmake-arg", action="append", default=[], help="extra -D argument")
    parser.add_argument("--pipeline-seconds", type=float, default=5.0)
    parser.add_argument("--pipeline-warmup", type=float, default=1.5)
    parser.add_argument(
        "--realistic-pace",
        action="store_true",
        help="pipeline bench: sleep to the block clock and leave threads unpinned "
        "(more realistic, much noisier) instead of the stable busy-pace + pin",
    )
    parser.add_argument("--dsp-hops", type=int, default=50000)
    parser.add_argument("--dsp-warmup-hops", type=int, default=8000)
    parser.add_argument("--skip-warmup", action="store_true", help="skip the discarded warm-up run")
    parser.add_argument(
        "--python",
        default=sys.executable,
        help="interpreter used for compare.py (default: this one)",
    )
    return parser.parse_args()


def run(cmd: list[str], cwd: Path | None = None, env: dict | None = None) -> int:
    log("+ " + " ".join(str(part) for part in cmd))
    return subprocess.call(
        [str(part) for part in cmd], cwd=str(cwd) if cwd else None, env=env
    )


def compiler_env(root: Path) -> dict:
    """ccache environment for one tree.

    The two checkouts live at different paths, and ccache hashes absolute
    paths unless a base directory is set. Anchoring the base directory at each
    tree's own root makes ``core/...`` and ``ext/...`` hash identically in the
    baseline and in the head, which is what lets the second TensorFlow build
    hit the cache.
    """
    env = dict(os.environ)
    env["CCACHE_BASEDIR"] = str(root)
    return env


def ensure_harness(base_dir: Path, head_dir: Path) -> None:
    """Puts the harness into both trees and wires it into their builds.

    The baseline always gets the *head's* copy, so both revisions are measured
    by identical code; the head only gets one if it does not already have it
    (the pull request that introduces the harness, or a local worktree being
    used as the head).
    """
    source = Path(__file__).resolve().parent
    for directory, overwrite in ((base_dir, True), (head_dir, False)):
        target = directory / "tools" / "perf"
        if target.resolve() == source.resolve():
            pass
        elif target.exists() and overwrite:
            shutil.rmtree(target)
            shutil.copytree(source, target, ignore=shutil.ignore_patterns("__pycache__", "*.pyc"))
        elif not target.exists():
            shutil.copytree(source, target, ignore=shutil.ignore_patterns("__pycache__", "*.pyc"))
        tools_cmake = directory / "tools" / "CMakeLists.txt"
        text = tools_cmake.read_text()
        if "add_subdirectory(perf)" not in text:
            tools_cmake.write_text(
                text.rstrip()
                + "\n\n# Baseline-vs-pull-request performance harnesses.\nadd_subdirectory(perf)\n"
            )


def configure(side: Path, build_dir: Path, extra_args: list[str]) -> bool:
    cmd = [
        "cmake",
        "-S",
        str(side),
        "-B",
        str(build_dir),
        "-G",
        "Ninja",
        "-DCMAKE_BUILD_TYPE=Release",
        "-DBUILD_UI=OFF",
        "-DBUILD_DEB=OFF",
        "-DBUILD_TESTS=OFF",
        "-DBUILD_TOOLS=ON",
    ]
    cmd += extra_args
    return run(cmd, env=compiler_env(side)) == 0


def build(build_dir: Path, targets: list[str], jobs: int) -> bool:
    cmd = ["cmake", "--build", str(build_dir), "--target", *targets, "-j", str(jobs)]
    return run(cmd, env=compiler_env(build_dir.parent)) == 0


def binary_path(build_dir: Path, target: str) -> Path:
    return build_dir / "tools" / "perf" / target


def bench_command(binary: Path, bench: str, side: Path, output: Path, args) -> list[str]:
    if bench == "dsp":
        return [
            str(binary),
            "--block",
            "256",
            "--hops",
            str(args.dsp_hops),
            "--warmup-hops",
            str(args.dsp_warmup_hops),
            "--json",
            str(output),
        ]
    model = side / "python" / "neuralnetmodelling"
    command = [
        str(binary),
        "--model",
        str(model),
        "--block",
        "256",
        "--seconds",
        str(args.pipeline_seconds),
        "--warmup",
        str(args.pipeline_warmup),
        "--paced",
        "1",
        "--json",
        str(output),
    ]
    # A host that sleeps to its clock lets the core drop out of its boost
    # state between blocks, which swings the measured per-block cost by up to
    # 2x on a desktop. Spinning to the deadline and reserving a core for the
    # audio thread measures the same code at a stable clock. --realistic-pace
    # selects the other configuration when that behaviour is the question.
    if not args.realistic_pace:
        command += ["--busy-pace", "--pin"]
    return command


def run_bench(binary: Path, bench: str, side: Path, output: Path, log_path: Path, args) -> bool:
    output.parent.mkdir(parents=True, exist_ok=True)
    with log_path.open("w") as handle:
        result = subprocess.run(
            bench_command(binary, bench, side, output, args),
            stdout=handle,
            stderr=subprocess.STDOUT,
        )
    if result.returncode != 0:
        log(f"!! benchmark failed (exit {result.returncode}); tail of {log_path}:")
        for line in log_path.read_text().splitlines()[-20:]:
            log("   " + line)
        return False
    return True


def git_revision(directory: Path) -> str:
    try:
        return subprocess.check_output(
            ["git", "-C", str(directory), "rev-parse", "--short=12", "HEAD"],
            text=True,
            stderr=subprocess.DEVNULL,
        ).strip()
    except (subprocess.CalledProcessError, FileNotFoundError, OSError):
        return "unknown"


def read_json(path: Path) -> dict:
    try:
        return json.loads(path.read_text())
    except (OSError, json.JSONDecodeError):
        return {}


def meta_lines(out_dir: Path, base_dir: Path, head_dir: Path, rounds: int) -> dict:
    sample = {}
    # The harness writes the environment into every report; reuse the first
    # one instead of asking the build system.
    for candidate in sorted(out_dir.glob("**/round-*.json")):
        sample = read_json(candidate)
        if sample:
            break
    cpu = sample.get("cpu_model", platform.processor() or "unknown")
    machine = sample.get("machine", platform.platform())
    compiler = sample.get("compiler", "unknown")
    threads = sample.get("hardware_threads", os.cpu_count())
    return {
        "lines": [
            f"- baseline: `{git_revision(base_dir)}`",
            f"- head: `{git_revision(head_dir)}`",
            f"- runner: {machine}, {threads} threads, {cpu}",
            f"- compiler: {compiler}",
            "- build: Release (`-O3`, no `-march`), identical flags on both sides",
            f"- rounds: {rounds} paired ABBA rounds (each side runs once in each position)",
        ]
    }


def main() -> int:
    args = parse_args()
    base_dir = Path(args.base_dir).resolve()
    head_dir = Path(args.head_dir).resolve()
    out_dir = Path(args.out).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    if args.rounds < 1:
        log("error: --rounds must be at least 1")
        return 2
    benches = ["dsp", "pipeline"] if args.bench == "both" else [args.bench]

    log(f"baseline: {base_dir} ({git_revision(base_dir)})")
    log(f"head:     {head_dir} ({git_revision(head_dir)})")
    ensure_harness(base_dir, head_dir)

    sides = {"base": base_dir, "head": head_dir}
    binaries: dict[str, dict[str, Path]] = {"base": {}, "head": {}}
    for side_name, side_dir in sides.items():
        build_dir = side_dir / "build-perf"
        targets = [BENCH_TARGETS[bench] for bench in benches]
        if not args.no_build:
            if not configure(side_dir, build_dir, args.cmake_arg):
                log(f"error: configure failed for {side_name}")
                return 2
            if not build(build_dir, targets, args.jobs):
                log(f"error: build failed for {side_name}")
                return 2
        for bench in benches:
            override = args.pipeline_bin
            if override is None and bench == "dsp":
                override = args.base_bin if side_name == "base" else args.head_bin
            binary = Path(override) if override else binary_path(build_dir, BENCH_TARGETS[bench])
            if not binary.exists():
                log(f"error: {binary} not found (build it or pass an override)")
                return 2
            binaries[side_name][bench] = binary

    failures = 0
    summaries = []
    for bench in benches:
        bench_out = out_dir / bench
        base_out = bench_out / "base"
        head_out = bench_out / "head"
        for directory in (base_out, head_out):
            directory.mkdir(parents=True, exist_ok=True)
            for stale in directory.glob("round-*.json"):
                stale.unlink()

        if not args.skip_warmup:
            # Page in the binaries and the model, create the worker pools and
            # let the CPU governor settle before the measured rounds.
            for side_name in ("base", "head"):
                warm = bench_out / f"warmup-{side_name}.json"
                log(f"warm-up {bench} {side_name}")
                if not run_bench(
                    binaries[side_name][bench],
                    bench,
                    sides[side_name],
                    warm,
                    bench_out / f"warmup-{side_name}.log",
                    args,
                ):
                    log(f"error: warm-up failed for {side_name}")
                    return 2

        ok = True
        for round_index in range(args.rounds):
            # ABBA crossover: each side runs once in each position inside the
            # round, so a machine that changes speed between processes (boost,
            # thermal, a co-tenant) affects both sides the same way. Odd rounds
            # start with the other side, so a residual first/second effect does
            # not accumulate on one of them.
            if round_index % 2 == 0:
                sequence = [("base", "a"), ("head", "a"), ("head", "b"), ("base", "b")]
            else:
                sequence = [("head", "a"), ("base", "a"), ("base", "b"), ("head", "b")]
            for side_name, slot in sequence:
                output = (base_out if side_name == "base" else head_out) / (
                    f"round-{round_index + 1:02d}{slot}.json"
                )
                log(f"round {round_index + 1}/{args.rounds}: {bench} {side_name} ({slot})")
                if not run_bench(
                    binaries[side_name][bench],
                    bench,
                    sides[side_name],
                    output,
                    output.with_suffix(".log"),
                    args,
                ):
                    ok = False
                    break
            if not ok:
                break
            time.sleep(0.2)

        if not ok:
            log(f"error: {bench} measurement failed")
            failures += 1
            continue

        if bench == "dsp":
            # The dsp bench is unpaced, so a frame refusal means the worker
            # fell behind and the producer took a different path: the timing
            # is still a valid A/B, but say so instead of hiding it.
            for report_path in sorted(bench_out.glob("*/round-*.json")):
                report = read_json(report_path)
                if report.get("hops_refused", 0):
                    log(f"::warning::{report_path}: {report['hops_refused']} frames refused")

        meta_path = bench_out / "meta.json"
        meta_path.write_text(
            json.dumps(meta_lines(bench_out, base_dir, head_dir, args.rounds), indent=2) + "\n"
        )
        compare = Path(__file__).resolve().parent / "compare.py"
        markdown_path = bench_out / "summary.md"
        json_path = bench_out / "summary.json"
        code = subprocess.call(
            [
                args.python,
                str(compare),
                "--base-dir",
                str(base_out),
                "--head-dir",
                str(head_out),
                "--bench",
                bench,
                "--meta",
                str(meta_path),
                "--markdown-out",
                str(markdown_path),
                "--json-out",
                str(json_path),
                "--title",
                f"GuitarMidi performance - {bench}",
            ]
        )
        if markdown_path.exists():
            summaries.append(markdown_path.read_text())
        if code not in (0, 1):
            failures += 1
        elif code == 1:
            failures += 1

    summary_path = out_dir / "summary.md"
    summary_path.write_text("\n".join(summaries))
    log(f"summary written to {summary_path}")

    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
