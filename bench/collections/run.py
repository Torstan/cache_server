"""Rebuild and measure the immutable collection storage benchmarks on macOS."""

import argparse
import concurrent.futures
import csv
import itertools
import re
import shutil
import statistics
import subprocess
import sys
from collections import defaultdict
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
BASELINE = "f06f525"
POLICY = re.compile(
    r"(using (Hash|Set|ZSet)CompactPolicy\s*=\s*immutable_container::CompactPolicy)"
    r"<[^;<>]*>"
)
FLAGS = ["c++", "-std=c++17", "-O3", "-DNDEBUG", "-pthread"]
METRICS = {
    "memory": ("live_bytes", "blocks", "bytes_per_element"),
    "timing": ("mean_ns", "p50_ns", "p99_ns", "ops_per_s"),
    "tiny": ("ns_per_lookup",),
}


def export(repository, revision, paths, target):
    target.mkdir(parents=True, exist_ok=True)
    archive = subprocess.check_output(["git", "-C", repository, "archive", revision, *paths])
    subprocess.run(["tar", "-xf", "-", "-C", target], input=archive, check=True)


def paired_sources(repo, work):
    """Reconstruct the baseline and its measured command-only change."""
    baseline = work / "baseline-src"
    export(REPO, BASELINE, ["src"], baseline)
    cpp_util = Path("thirdparty/cpp_util")
    tree = subprocess.check_output(
        ["git", "-C", REPO, "ls-tree", BASELINE, str(cpp_util)], text=True
    )
    dependency = tree.split()[2]
    export(REPO / cpp_util, dependency, ["redis/include", "immutable_container/include"],
           baseline / cpp_util)
    stage1 = work / "stage1-src"
    shutil.copytree(baseline, stage1)
    subprocess.run(["patch", "-p1", "-i", HERE / "stage1.patch"], cwd=stage1, check=True)
    return {"baseline": baseline, "stage1": stage1, "candidate": repo}


def build(source, target, policy_include=None):
    target.mkdir(parents=True)
    includes = [source / "src", source / "thirdparty/cpp_util/redis/include",
                source / "thirdparty/cpp_util/immutable_container/include"]
    if policy_include:
        includes.insert(0, policy_include)
    flags = FLAGS + ["-I" + str(path) for path in includes]
    sources = sorted(path for module in ("cache", "command", "common", "protocol")
                     for path in (source / "src" / module).glob("*.cpp"))

    def compile_object(path):
        obj = target / f"{path.parent.name}-{path.stem}.o"
        subprocess.run([*flags, "-c", path, "-o", obj], check=True)
        return obj

    with concurrent.futures.ThreadPoolExecutor(max_workers=6) as pool:
        objects = list(pool.map(compile_object, sources))
    for name, defines in (("timing", []), ("memory", ["-DMEASURE_HEAP"])):
        subprocess.run([*flags, *defines, HERE / "collection_bench.cpp", *objects,
                        "-o", target / name], check=True)


def configured_limits(repo, work):
    """Read each compiled policy's entry cap and its observed compact capacities."""
    includes = ["-I" + str(repo / p) for p in (
        "src", "thirdparty/cpp_util/redis/include", "thirdparty/cpp_util/immutable_container/include")]
    subprocess.run([*FLAGS, *includes, "-DMEASURE_LIMITS", "-DIMMUTABLE_CONTAINER_ENABLE_TEST_HELPERS",
                    HERE / "collection_bench.cpp", "-o", work / "limits"], check=True)
    return subprocess.check_output([work / "limits"], text=True).split()


def policy_builds(repo, work):
    header = (repo / "src/cache/redis_object.h").read_text()
    names = []
    for entries, size in itertools.product((16, 32, 64, 128), (1024, 2048, 4096)):
        name = f"p{entries}-{size}"
        includes = work / "include" / name
        (includes / "cache").mkdir(parents=True)
        replacement, count = POLICY.subn(rf"\g<1><{entries}, {size}>", header)
        if count != 3:
            raise ValueError("Expected one compact policy alias per collection type")
        (includes / "cache/redis_object.h").write_text(replacement)
        print("Building", name, flush=True)
        build(repo, work / name, includes)
        names.append(name)
    return names


def sample_orders(names, rounds):
    for i in range(rounds):
        if len(names) == 3:
            yield list(itertools.permutations(names))[i % 6]
        else:
            shift = (5 * i) % len(names)
            order = names[shift:] + names[:shift]
            yield list(reversed(order)) if len(names) > 2 and i % 2 else order


def write_samples(out, variant, rows):
    with (out / f"{variant}-rounds.csv").open("w", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=rows[0])
        writer.writeheader()
        writer.writerows(rows)
    metrics = METRICS[variant]
    fields = [f for f in rows[0] if f not in (*metrics, "round", "samples")]
    grouped = defaultdict(list)
    for row in rows:
        grouped[tuple(row[f] for f in fields)].append(row)
    with (out / f"{variant}-median.csv").open("w", newline="") as stream:
        writer = csv.writer(stream)
        writer.writerow([*fields, "n_rounds", *metrics])
        for key, records in sorted(grouped.items()):
            medians = [statistics.median(float(r[m]) for r in records) for m in metrics]
            writer.writerow([*key, len(records), *(round(value, 4) for value in medians)])


def policy_scores(out):
    """Weight widths and cardinalities equally within each operation class."""
    cells = defaultdict(dict)
    for variant, op_column, metric in (("timing", "operation", "mean_ns"),
                                       ("memory", "state", "live_bytes")):
        with (out / f"{variant}-median.csv").open() as stream:
            for row in csv.DictReader(stream):
                if row["kind"] == "string":
                    continue
                cell = (row["kind"], row["key_width"], row["n"], row[op_column])
                cells[cell][row["version"]] = float(row[metric])
    ratios = defaultdict(lambda: defaultdict(list))
    for (kind, _, _, operation), results in cells.items():
        if operation == "resident":
            group = "heap"
        elif operation in ("lookup_hit", "lookup_miss", "hmget8"):
            group = "lookup"
        elif operation == "enumerate":
            group = "walk"
        elif operation.endswith(("8", "64")):
            group = "batch"
        else:
            group = "single"
        best = min(results.values())
        for policy, value in results.items():
            ratios[kind, policy][group].append(value / best)
    groups = ("heap", "lookup", "single", "batch", "walk")
    with (out / "tradeoffs.csv").open("w", newline="") as stream:
        writer = csv.writer(stream)
        writer.writerow(["kind", "policy", *groups, "balanced_time", "balanced_memory_time"])
        for (kind, policy), values in sorted(ratios.items()):
            scores = [statistics.geometric_mean(values[group]) for group in groups]
            latency = statistics.geometric_mean(scores[1:])
            combined = statistics.geometric_mean((scores[0], latency))
            writer.writerow([kind, policy, *(round(s, 5) for s in (*scores, latency, combined))])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("paired", "sweep", "tiny"))
    parser.add_argument("output", type=Path, help="new directory for builds and CSVs")
    parser.add_argument("--candidate", type=Path, default=REPO, help="candidate source checkout")
    parser.add_argument("--rounds", type=int, default=6)
    args = parser.parse_args()
    if args.rounds < 1:
        parser.error("rounds must be positive")
    if args.mode != "tiny" and sys.platform != "darwin":
        parser.error("paired and sweep require macOS malloc_size")
    out = args.output.resolve()
    repo = args.candidate.resolve()
    out.mkdir(parents=True, exist_ok=False)
    work = out / "build"
    work.mkdir()
    argv_limits = configured_limits(repo, work) if args.mode != "tiny" else []
    if args.mode == "tiny":
        names = ["linear", "binary"]
        subprocess.run([*FLAGS, "-I" + str(repo / "thirdparty/cpp_util/immutable_container/include"),
                        HERE / "tiny_lookup.cpp", "-o", work / "tiny"], check=True)
    elif args.mode == "sweep":
        names = policy_builds(repo, work)
    else:
        sources = paired_sources(repo, work)
        names = list(sources)
        for name, source in sources.items():
            print("Building", name, flush=True)
            build(source, work / name)
            with (out / f"allocations-{name}.csv").open("w") as stream:
                subprocess.run([work / name / "memory", "allocs", *argv_limits],
                               stdout=stream, check=True)
    rows = defaultdict(list)
    for cycle, order in enumerate(sample_orders(names, args.rounds), 1):
        print(f"Round {cycle}", *order, flush=True)
        for name in order:
            for variant in (("tiny",) if args.mode == "tiny" else ("timing", "memory")):
                if variant == "tiny":
                    cmd = [work / "tiny", name]
                else:
                    cmd = [work / name / variant, args.mode, *argv_limits]
                result = subprocess.check_output(cmd, text=True)
                samples = list(csv.DictReader(result.splitlines()))
                if not samples:
                    raise RuntimeError(f"No samples from {cmd}")
                rows[variant].extend(dict(round=cycle, version=name, **sample)
                                     for sample in samples)
    for variant, samples in rows.items():
        write_samples(out, variant, samples)
    if args.mode == "sweep":
        policy_scores(out)


if __name__ == "__main__":
    main()
