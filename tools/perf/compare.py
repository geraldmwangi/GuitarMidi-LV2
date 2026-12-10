#!/usr/bin/env python3
"""Compare two sets of GuitarMidi performance measurements.

The inputs are JSON reports written by ``dsp_bench`` or ``pipeline_bench``.
Each set must contain the same number of runs (rounds); runs are paired by
sorted file name, so round N of the baseline is compared with round N of the
pull request. ``run_ab.py`` alternates the order in which the two binaries run
inside a round, so a slow drift of the machine (thermal, co-tenant, turbo)
affects both sides of every pair instead of one of them.

The comparison is deliberately relative: there is no checked-in microsecond
budget. The baseline revision is built and measured in the same job, which is
what makes the result independent of the commit (and of the runner): a ratio
of 1.00 means the pull request costs what the baseline costs on that machine,
whatever that number happens to be.

For every metric the script reports the median paired ratio (head / baseline)
and a bootstrap confidence interval over the rounds. A metric is a regression
only when the *lower* bound of the interval is above the threshold, not when a
noisy median happens to be: that keeps a shared CI runner from failing a pull
request on noise.

Exit status: 0 no gated regression, 1 gated regression, 2 usage/input error.
"""

from __future__ import annotations

import argparse
import json
import random
import re
import statistics
import sys
from pathlib import Path

# Metric definitions per benchmark.
#
#   key       JSON field written by the bench
#   label     human label
#   threshold relative change that counts as a regression (0.05 = 5 %)
#   gate      whether a confirmed regression fails the job
#   lower     "higher is worse" for every metric here, so ratios > 1 regress.
METRICS = {
    "dsp": [
        {
            "key": "block_cpu_us_p50",
            "label": "audio-thread block CPU, p50",
            "threshold": 0.05,
            "gate": True,
        },
        {
            "key": "block_cpu_us_p99",
            "label": "audio-thread block CPU, p99",
            "threshold": 0.10,
            "gate": True,
        },
        {
            "key": "block_wall_us_p99",
            "label": "audio-thread block wall, p99",
            "threshold": 0.20,
            "gate": False,
        },
        {
            "key": "deadline_fraction",
            "label": "mean CPU / block period",
            "threshold": 0.10,
            "gate": True,
        },
        {
            "key": "hop_cpu_us_p50",
            "label": "filter-bank hop CPU, p50",
            "threshold": 0.05,
            "gate": True,
        },
    ],
    "pipeline": [
        {
            "key": "block_cpu_us_p50",
            "label": "audio-thread block CPU, p50",
            "threshold": 0.05,
            "gate": True,
        },
        {
            "key": "block_cpu_us_p99",
            "label": "audio-thread block CPU, p99",
            "threshold": 0.10,
            "gate": True,
        },
        {
            "key": "block_wall_us_p99",
            "label": "audio-thread block wall, p99",
            "threshold": 0.20,
            "gate": False,
        },
        {
            "key": "rt_fraction",
            "label": "mean wall / block period",
            "threshold": 0.10,
            "gate": True,
        },
        {
            "key": "inference_ms_mean",
            "label": "worker inference mean",
            "threshold": 0.15,
            "gate": False,
        },
        {
            "key": "late_per_hop",
            "label": "late results per hop",
            "threshold": 0.25,
            "gate": False,
        },
    ],
}

# Metrics that may legitimately be zero (a run with no drops, a very fast
# block). A zero baseline cannot produce a ratio, so it is reported as n/a.
ALLOWED_ZERO = {"late_per_hop", "inference_ms_mean"}


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base-dir", required=True, help="baseline JSON directory")
    parser.add_argument("--head-dir", required=True, help="pull-request JSON directory")
    parser.add_argument("--bench", choices=sorted(METRICS), default=None)
    parser.add_argument("--title", default="GuitarMidi performance")
    parser.add_argument("--meta", default=None, help="JSON file with extra run metadata")
    parser.add_argument("--markdown-out", default=None)
    parser.add_argument("--json-out", default=None)
    parser.add_argument(
        "--threshold",
        action="append",
        default=[],
        metavar="METRIC=VALUE",
        help="override a relative threshold, e.g. block_cpu_us_p50=0.08",
    )
    parser.add_argument(
        "--no-gate",
        action="append",
        default=[],
        metavar="METRIC",
        help="report a metric but never fail the job on it",
    )
    parser.add_argument("--iterations", type=int, default=10000)
    parser.add_argument(
        "--aggregate",
        choices=["min", "mean", "median"],
        default="min",
        help="how to combine the runs of one side within a round (default min)",
    )
    parser.add_argument("--confidence", type=float, default=0.95)
    parser.add_argument(
        "--fail-on-regression",
        dest="fail",
        action="store_true",
        default=True,
        help="exit 1 on a confirmed gated regression (default)",
    )
    parser.add_argument("--no-fail", dest="fail", action="store_false")
    return parser.parse_args()


def load_runs(directory: Path, aggregate: str = "min") -> list[dict]:
    """Loads one aggregate per round.

    A round may contain several runs per side (run_ab.py uses an ABBA
    crossover, so each side runs once in each position). Files are grouped by
    their ``round-NN`` prefix and numeric fields are combined, which makes the
    position effect cancel instead of biasing one side.

    The default aggregation is the minimum. On a machine whose CPU clock or
    cache sharing switches between two states, the minimum is the run that saw
    the code's intrinsic cost; contention and down-clocking only ever make a
    run slower, so a minimum is a more stable estimator than a mean and still
    moves when the code itself regresses. Use ``--aggregate mean`` when the
    runs are known to be clean.
    """
    files = sorted(p for p in directory.glob("round-*.json"))
    if not files:
        raise SystemExit(f"error: no round-*.json in {directory}")
    groups: dict[str, list[dict]] = {}
    for path in files:
        try:
            run = json.loads(path.read_text())
        except json.JSONDecodeError as exc:
            raise SystemExit(f"error: {path}: {exc}") from exc
        match = re.match(r"round-([0-9]+)", path.name)
        key = match.group(1) if match else path.stem
        groups.setdefault(key, []).append(run)

    rounds = []
    for key in sorted(groups):
        runs = groups[key]
        merged: dict = {}
        for field, value in runs[0].items():
            numeric = (
                isinstance(value, (int, float))
                and not isinstance(value, bool)
                and all(
                    isinstance(run.get(field), (int, float)) and not isinstance(run.get(field), bool)
                    for run in runs
                )
            )
            if numeric:
                values = [float(run[field]) for run in runs]
                if aggregate == "mean":
                    merged[field] = sum(values) / len(values)
                elif aggregate == "median":
                    merged[field] = statistics.median(values)
                else:
                    merged[field] = min(values)
            else:
                merged[field] = value
        rounds.append(merged)
    return rounds


def paired_ratio_ci(
    base: list[float], head: list[float], iterations: int, confidence: float
) -> tuple[float, float, float] | None:
    """Median head/base ratio and its bootstrap interval over paired rounds."""
    ratios = [h / b for b, h in zip(base, head) if b > 0.0]
    if not ratios:
        return None
    median = statistics.median(ratios)
    if len(ratios) == 1:
        return median, median, median
    rng = random.Random(0x67756974)  # "guit", fixed seed: reproducible reports
    boots = []
    count = len(ratios)
    for _ in range(iterations):
        sample = [ratios[rng.randrange(count)] for _ in range(count)]
        boots.append(statistics.median(sample))
    boots.sort()
    low_index = max(0, int((1.0 - confidence) / 2.0 * iterations) - 1)
    high_index = min(iterations - 1, int((1.0 + confidence) / 2.0 * iterations))
    return median, boots[low_index], boots[high_index]


def verdict(median: float, low: float, high: float, threshold: float) -> str:
    if low > 1.0 + threshold:
        return "regression"
    if high < 1.0 - threshold:
        return "improvement"
    if abs(median - 1.0) <= threshold:
        return "ok"
    return "inconclusive"


def fmt(value: float) -> str:
    if value is None:
        return "n/a"
    if abs(value) >= 1000.0:
        return f"{value:,.0f}"
    if abs(value) >= 100.0:
        return f"{value:,.1f}"
    return f"{value:.2f}"


def make_row(metric: dict, base_runs: list[dict], head_runs: list[dict], args) -> dict | None:
    key = metric["key"]
    base = [float(run.get(key, 0.0) or 0.0) for run in base_runs]
    head = [float(run.get(key, 0.0) or 0.0) for run in head_runs]
    if not any(base) and not any(head):
        return None
    if any(b <= 0.0 for b in base) and key not in ALLOWED_ZERO:
        return None
    if any(b <= 0.0 for b, h in zip(base, head) if h > 0.0) and key not in ALLOWED_ZERO:
        return None

    result = paired_ratio_ci(base, head, args.iterations, args.confidence)
    base_median = statistics.median(base)
    head_median = statistics.median(head)
    if result is None:
        return {
            "key": key,
            "label": metric["label"],
            "base": base_median,
            "head": head_median,
            "ratio": None,
            "ci_low": None,
            "ci_high": None,
            "verdict": "n/a",
            "threshold": metric["threshold"],
            "gate": metric["gate"],
        }
    ratio, low, high = result
    return {
        "key": key,
        "label": metric["label"],
        "base": base_median,
        "head": head_median,
        "ratio": ratio,
        "ci_low": low,
        "ci_high": high,
        "verdict": verdict(ratio, low, high, metric["threshold"]),
        "threshold": metric["threshold"],
        "gate": metric["gate"],
    }


def markdown(rows: list[dict], args, meta: dict | None) -> str:
    lines = [f"## {args.title}", ""]
    if meta:
        for entry in meta.get("lines", []):
            lines.append(entry)
        if meta.get("lines"):
            lines.append("")
    lines.append(
        "Ratios are **head / baseline**, measured back-to-back on the same runner. "
        "A value above 1.00 is slower. Each round is an ABBA crossover (both sides "
        "run once in each position) and the interval is a 95 % bootstrap interval "
        "over the paired rounds; only a lower bound above the threshold counts "
        "as a regression."
    )
    lines.append("")
    header = "| metric | baseline | head | change | 95 % CI | verdict |"
    separator = "|---|---:|---:|---:|---|---|"
    lines += [header, separator]
    verdict_icon = {
        "regression": "**regression**",
        "improvement": "improvement",
        "ok": "ok",
        "inconclusive": "inconclusive",
        "n/a": "n/a",
    }
    for row in rows:
        if row["ratio"] is None:
            lines.append(
                f"| {row['label']} | {fmt(row['base'])} | {fmt(row['head'])} | n/a | n/a | n/a |"
            )
            continue
        change = (row["ratio"] - 1.0) * 100.0
        ci = f"{(row['ci_low'] - 1.0) * 100.0:+.1f} .. {(row['ci_high'] - 1.0) * 100.0:+.1f} %"
        label = row["label"]
        if not row["gate"]:
            label += " _(report only)_"
        lines.append(
            f"| {label} | {fmt(row['base'])} | {fmt(row['head'])} | "
            f"{change:+.1f} % | {ci} | {verdict_icon[row['verdict']]} |"
        )
    regressions = [row for row in rows if row["gate"] and row["verdict"] == "regression"]
    lines.append("")
    if regressions:
        names = ", ".join(row["label"] for row in regressions)
        lines.append(f"**Result: performance regression** in {names}.")
    else:
        lines.append("**Result: no gated performance regression.**")
    lines.append("")
    return "\n".join(lines)


def main() -> int:
    args = parse_args()

    thresholds = {}
    for item in args.threshold:
        if "=" not in item:
            raise SystemExit(f"error: --threshold expects METRIC=VALUE, got {item!r}")
        key, value = item.split("=", 1)
        thresholds[key] = float(value)
    no_gate = set(args.no_gate)

    base_runs = load_runs(Path(args.base_dir), args.aggregate)
    head_runs = load_runs(Path(args.head_dir), args.aggregate)
    if len(base_runs) != len(head_runs):
        raise SystemExit(
            f"error: {len(base_runs)} baseline rounds vs {len(head_runs)} head rounds"
        )
    bench = args.bench or base_runs[0].get("bench")
    if bench not in METRICS:
        raise SystemExit(f"error: unknown bench {bench!r}")

    # Keep the reports the harnesses wrote; the JSON files are the source of
    # truth, and every metric is a flat top-level field.
    base_flat = base_runs
    head_flat = head_runs

    rows = []
    seen = set()
    for metric in METRICS[bench]:
        key = metric["key"]
        seen.add(key)
        metric = dict(metric)
        metric["threshold"] = thresholds.get(key, metric["threshold"])
        if key in no_gate:
            metric["gate"] = False
        row = make_row(metric, base_flat, head_flat, args)
        if row is not None:
            rows.append(row)
    for key, value in thresholds.items():
        if key not in seen:
            print(f"warning: --threshold for unknown metric {key}", file=sys.stderr)

    meta = None
    if args.meta:
        meta = json.loads(Path(args.meta).read_text())

    report = {
        "bench": bench,
        "rounds": len(base_runs),
        "metrics": rows,
        "regressions": [r["key"] for r in rows if r["gate"] and r["verdict"] == "regression"],
    }
    text = markdown(rows, args, meta)
    print(text)
    if args.markdown_out:
        Path(args.markdown_out).write_text(text)
    if args.json_out:
        Path(args.json_out).write_text(json.dumps(report, indent=2) + "\n")

    if report["regressions"] and args.fail:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
