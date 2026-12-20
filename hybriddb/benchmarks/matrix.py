import argparse
import csv
import fcntl
import hashlib
import html
import json
import os
import platform
import re
import signal
import subprocess
import sys
import time
from pathlib import Path
from statistics import median

PROJECT = Path(__file__).resolve().parents[1]
RESULTS = PROJECT / "results"
WORKLOADS = "read miss secondary name name-miss age range insert insert-bulk update delete-reinsert mixed50".split()
PROFILES = {"quick": ([100000], 5, 1), "standard": ([1000000], 15, 3),
            "full": ([10000, 100000, 500000, 1000000], 60, 3)}
EXPERIMENTS = {
    "bloom": ("BLOOM_MODE", ["0", "1", "2", "3"], ["miss", "name-miss", "name"]),
    "staging": ("ASYNC_RUNS", ["0", "1"], ["insert", "insert-bulk", "mixed50"]),
    "buffered": ("BUFFERED_BTREE", ["0", "1"], ["insert-bulk", "update", "mixed50"]),
    "writers": ("WRITER_LANES", ["off", "on", "auto"], ["insert", "insert-bulk", "mixed-write"]),
    "adaptive": ("ADAPTIVE_WRITES", ["0", "1"], ["insert-bulk", "mixed50"]),
}
BASELINE = "hybriddb-baseline:7b538b9f2c"


def command(*args, **kwargs):
    return subprocess.run(args, check=True, text=True, **kwargs)


def capture(*args):
    return command(*args, stdout=subprocess.PIPE).stdout.strip()


def save(path, value):
    temporary = path.with_suffix(".tmp")
    temporary.write_text(json.dumps(value, indent=2) + "\n")
    temporary.replace(path)


def parse(log, workloads, duration):
    signature = re.search(r"^Fixture signature: ([a-f0-9]{64})$", log, re.M)[1]
    chunks = re.split(r"^--- ([\w-]+) ---$", log, flags=re.M)
    if chunks[1::2] != workloads:
        raise ValueError("Incomplete workload list")
    metrics = []
    for name, body in zip(chunks[1::2], chunks[2::2]):
        def number(pattern):
            return float(re.search(pattern, body, re.M)[1])
        tx = int(number(r"^number of transactions actually processed: (\d+)$"))
        failures = int(number(r"^number of failed transactions: (\d+)"))
        tps = number(r"^tps = ([\d.]+)")
        valid = re.findall(r"^Validated window: requested=(\d+)s implied=([\d.]+)s wall=([\d.]+)s transactions=(\d+)$", body, re.M)
        if failures or not valid or int(valid[-1][0]) != duration or int(valid[-1][3]) != tx:
            raise ValueError(f"Invalid {name} transaction accounting")
        wal = number(r"^\s*wal_bytes\s*\n[-+]+\n\s*(\d+)")
        row = dict(workload=name, transactions=tx, failures=failures, tps=tps,
                   row_operations_per_second=tps * {"insert-bulk": 32, "delete-reinsert": 2}.get(name, 1)
                   if name in {"insert", "insert-bulk", "update", "delete-reinsert"} else None,
                   wal_bytes_per_tx=wal / tx, wall_seconds=float(valid[-1][2]),
                   cpu_seconds=number(r"^Container CPU seconds ([\d.]+)"),
                   memory_peak_bytes=int(number(r"^Container memory peak since start \(bytes\) (\d+)")))
        for percentile in (50, 95, 99):
            row[f"p{percentile}_ms"] = number(fr"^p{percentile} ([\d.]+) ms")
        metrics.append(row)
    sizes = re.search(r"^\s*count\s*\|\s*table_bytes\s*\|\s*index_bytes\s*\n[-+]+\n\s*(\d+)\s*\|\s*(\d+)\s*\|\s*(\d+)", log, re.M)
    summary = re.search(r"^Measured transactions: (\d+), workload seconds: ([\d.]+), maintenance seconds: ([\d.]+)", log, re.M)
    if sum(row["transactions"] for row in metrics) != int(summary[1]):
        raise ValueError("Trial transaction total mismatch")
    compact = re.search(r"Post-workload compaction time.*?^real\s+(\d+)m([\d.]+)s", log, re.M | re.S)
    return dict(signature=signature, metrics=metrics, table_bytes=int(sizes[2]),
                index_bytes=int(sizes[3]), maintenance_seconds=float(summary[3]),
                compaction_seconds=int(compact[1]) * 60 + float(compact[2]) if compact else None,
                maintenance_tps=float(re.search(r"^Maintenance-inclusive TPS: ([\d.]+)", log, re.M)[1]))


def report(run):
    cfg = json.loads((run / "config.json").read_text())
    cases = [json.loads(file.read_text()) for file in sorted(run.glob("*/valid.json"))]
    rows = [dict(rows=case["rows"], round=case["round"], variant=case["variant"],
                 **{key: case[key] for key in ("table_bytes", "index_bytes", "maintenance_seconds",
                    "compaction_seconds", "maintenance_tps")}, **row)
            for case in cases for row in case["metrics"]]
    invalid = sorted(str(file.relative_to(run)) for file in run.glob("*/*.log")
                     if file.name.startswith("attempt-") and
                     not any(case["log"] == str(file.relative_to(run)) for case in cases))
    paired = []
    for size in cfg["sizes"]:
        for workload in cfg["workloads"]:
            groups = {variant: {r["round"]: r for r in rows if r["variant"] == variant
                      and r["rows"] == size and r["workload"] == workload} for variant in cfg["variants"]}
            reference = cfg["variants"][0]
            for variant in cfg["variants"][1:]:
                trials = sorted(groups[reference].keys() & groups[variant].keys())
                if not trials:
                    continue
                a, b = ([groups[v][i] for i in trials] for v in (reference, variant))
                changes = [100 * (y["tps"] / x["tps"] - 1) for x, y in zip(a, b)]
                paired.append(dict(rows=size, workload=workload, reference=reference, variant=variant,
                                   pairs=len(trials), baseline=median(x["tps"] for x in a),
                                   candidate=median(x["tps"] for x in b), paired_percent=median(changes),
                                   ratio_of_medians_percent=100 * (median(x["tps"] for x in b) / median(x["tps"] for x in a) - 1),
                                   min_percent=min(changes), max_percent=max(changes)))
    latest = RESULTS / "latest"
    latest.mkdir(exist_ok=True)
    save(latest / "results.json", dict(config=cfg, trials=cases, paired=paired, invalid_attempts=invalid))
    with (latest / "results.csv").open("w", newline="") as out:
        if rows:
            writer = csv.DictWriter(out, fieldnames=list(rows[0]))
            writer.writeheader()
            writer.writerows(rows)
    headings = ["Rows", "Workload", "Reference", "Variant", "Pairs", "Reference TPS", "Variant TPS", "Median TPS ratio", "Paired change", "Min / max"]
    data = [[p["rows"], p["workload"], p["reference"], p["variant"], p["pairs"],
             f'{p["baseline"]:,.1f}', f'{p["candidate"]:,.1f}', f'{p["ratio_of_medians_percent"]:+.1f}%',
             f'{p["paired_percent"]:+.1f}%',
             f'{p["min_percent"]:+.1f}% / {p["max_percent"]:+.1f}%'] for p in paired]
    metrics = ["TPS", "P50 ms", "P95 ms", "P99 ms", "WAL B/tx", "CPU cores", "Peak MiB"]
    detail = [[r["rows"], r["round"], r["variant"], r["workload"],
               *(f'{r[k]:,.3f}' for k in ("tps", "p50_ms", "p95_ms", "p99_ms", "wal_bytes_per_tx")),
               f'{r["cpu_seconds"]/r["wall_seconds"]:.2f}', f'{r["memory_peak_bytes"]/2**20:.1f}'] for r in rows]
    storage = [[c["rows"], c["round"], c["variant"], f'{c["table_bytes"]/2**20:.1f}',
                f'{c["index_bytes"]/2**20:.1f}', f'{c["maintenance_seconds"]:.3f}',
                c["compaction_seconds"] if c["compaction_seconds"] is not None else "—",
                f'{c["maintenance_tps"]:,.1f}'] for c in cases]
    sections = [
        ("Matched throughput", headings, data),
        ("Read and write measurements", ["Rows", "Round", "Variant", "Workload", *metrics], detail),
        ("Initial storage and end-of-trial maintenance",
         ["Rows", "Round", "Variant", "Table MiB", "Index MiB", "Maintenance s", "Compaction s", "Inclusive TPS"], storage),
    ]
    status = f'{len(cases)}/{cfg["total"]} completed trials, {len(invalid)} incomplete or invalid attempts.'
    note = ("Completed trials passed timing, transaction accounting and fixture checks. "
            "Paired change is the median of matched-round changes. "
            "A consistent direction across at least three pairs and a 5% median change controls chart color. "
            "Peak memory is the container high-water mark. CPU cores include server and client activity. "
            "Inclusive TPS includes measured windows and end maintenance, excluding setup and warmup.")
    md = ["# HybridDB benchmark", "", status, "", note, ""]
    page = ['<!doctype html><html lang="en"><meta charset="utf-8"><title>HybridDB benchmark</title>',
            '<meta name="viewport" content="width=device-width,initial-scale=1"><style>'
            'body{font:16px system-ui;max-width:1200px;margin:auto;padding:2rem;color:#172337;background:#f4f7fb}'
            'section{background:white;padding:1rem;margin:1rem 0;border-radius:12px;overflow:auto}'
            'table{border-collapse:collapse;width:100%;font-size:.88rem}td,th{padding:.45rem;border-bottom:1px solid #dde4ee;text-align:left}'
            '.bar{height:10px;border-radius:4px;margin-bottom:10px}pre{white-space:pre-wrap}</style><body>',
            f'<h1>HybridDB benchmark</h1><p><strong>{status}</strong></p><p>{note}</p>']
    if paired:
        page.append("<section><h2>Matched TPS change</h2>")
        scale = max(5, *(abs(p["paired_percent"]) for p in paired))
        for p in paired:
            change = p["paired_percent"]
            color = "#64748b"
            if p["pairs"] >= 3 and abs(change) >= 5:
                if p["min_percent"] > 0: color = "#16845b"
                if p["max_percent"] < 0: color = "#b83242"
            label = f'{p["rows"]:,} · {p["workload"]} · {p["variant"]} · {change:+.1f}%'
            page.append(f'<div>{html.escape(label)}</div><div aria-hidden="true" class="bar" '
                        f'style="background:{color};width:{100*abs(change)/scale:.1f}%"></div>')
        page.append("</section>")
    for title, cols, records in sections:
        md.extend([f"## {title}", "", "| " + " | ".join(cols) + " |",
                   "| " + " | ".join("---" for _ in cols) + " |"])
        md.extend("| " + " | ".join(map(str, r)) + " |" for r in records)
        md.append("")
        page.append(f"<section><h2>{title}</h2><table><thead><tr>" +
                    "".join(f"<th>{html.escape(c)}</th>" for c in cols) + "</tr></thead><tbody>")
        for record in records:
            page.append("<tr>" + "".join(f"<td>{html.escape(str(c))}</td>" for c in record) + "</tr>")
        page.append("</tbody></table></section>")
    diagnostics = json.dumps(dict(run=os.path.relpath(run, PROJECT.parent), config=cfg, incomplete_attempts=invalid), indent=2)
    md.extend(["## Environment and attempt provenance", "", "```json", diagnostics, "```"])
    page.append(f"<section><h2>Environment and attempt provenance</h2><pre>{html.escape(diagnostics)}</pre></section></body></html>")
    (latest / "report.md").write_text("\n".join(md) + "\n")
    (latest / "report.html").write_text("\n".join(page) + "\n")
    print(f"Reports: {latest} ({status})")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("profile", choices=(*PROFILES, "report"), nargs="?", default="quick")
    parser.add_argument("--rows", type=int, nargs="+")
    parser.add_argument("--seconds", type=int)
    parser.add_argument("--rounds", type=int)
    parser.add_argument("--clients", type=int, default=4)
    parser.add_argument("--warmup", type=int)
    parser.add_argument("--retries", type=int, default=1)
    parser.add_argument("--experiment", choices=EXPERIMENTS)
    parser.add_argument("--run-dir", type=Path)
    parser.add_argument("--plan", action="store_true")
    args = parser.parse_args()
    RESULTS.mkdir(exist_ok=True)
    with (RESULTS / ".benchmark.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        if args.profile == "report":
            run = args.run_dir or Path((RESULTS / "latest-run").read_text().strip())
            report(run)
        else:
            run_matrix(args)


def run_matrix(args):
    sizes, duration, rounds = PROFILES[args.profile]
    sizes, duration, rounds = args.rows or sizes, args.seconds or duration, args.rounds or rounds
    warmup = args.warmup if args.warmup is not None else {"quick": 2, "standard": 5, "full": 10}[args.profile]
    if (min(duration, rounds, args.clients) < 1 or min(warmup, args.retries) < 0
            or len(set(sizes)) != len(sizes) or any(s not in PROFILES["full"][0] for s in sizes)):
        raise ValueError("Invalid duration, rounds, clients, warmup, retries or dataset size")
    option, values, workloads = EXPERIMENTS.get(args.experiment, (None, [], WORKLOADS))
    variants = ["postgresql", "hybriddb"] if option is None else [f"{args.experiment}-{v}" for v in values]
    schedule = [(size, rnd, v) for size in sizes for rnd in range(1, rounds + 1)
                for v in (variants if rnd % 2 else variants[::-1])]
    if args.plan:
        for task in schedule:
            print(*task)
        print(f"{len(schedule)*len(workloads)*(duration+warmup)} seconds of workload and warmup")
        return
    images = {"postgresql": BASELINE,
              "hybriddb": os.environ.get("HYBRIDDB_MODIFIED_IMAGE", "hybriddb-modified:final-integrated")}
    image_ids = {k: capture("docker", "image", "inspect", v, "--format", "{{.Id}}") for k, v in images.items()}
    fingerprints = {}
    for size in sizes:
        dataset = PROJECT / "data" / f"users-{size}.csv"
        if not dataset.is_file():
            command(sys.executable, str(PROJECT / "scripts/generate_users.py"), str(dataset.parent), "--rows", str(size))
        with dataset.open("rb") as stream:
            fingerprints[str(size)] = hashlib.file_digest(stream, "sha256").hexdigest() if hasattr(hashlib, "file_digest") else hashlib.sha256(stream.read()).hexdigest()
    source_hash = hashlib.sha256()
    for path in sorted([*Path(__file__).parent.glob("*.sql"), Path(__file__), Path(__file__).with_name("run.sh")]):
        source_hash.update(path.read_bytes())
    cfg = dict(profile=args.profile, experiment=args.experiment, sizes=sizes, seconds=duration,
               rounds=rounds, clients=args.clients, warmup=warmup, seed_base=1729, variants=variants,
               workloads=workloads, images=image_ids, dataset_sha256=fingerprints,
               harness_sha256=source_hash.hexdigest(), total=len(schedule), host=platform.platform(),
               docker=capture("docker", "version", "--format", "{{.Server.Version}}"),
               resources=dict(cpus=4, memory="4g", shared_buffers="256MB", shm="512m"),
               durability=dict(fsync=True, synchronous_commit=True, full_page_writes=True, checksums=True))
    run = (args.run_dir or RESULTS / f'{args.profile}-{args.experiment or "comparison"}').resolve()
    run.mkdir(parents=True, exist_ok=True)
    config = run / "config.json"
    if config.exists() and json.loads(config.read_text()) != cfg:
        raise ValueError(f"Configuration changed for {run}. Choose a fresh --run-dir.")
    save(config, cfg)
    (RESULTS / "latest-run").write_text(str(run) + "\n")
    token = hashlib.sha256(str(run).encode()).hexdigest()[:16]
    containers = {}
    templates = set()
    started = time.monotonic()
    completed = sum((run / f"{s}-{r}-{v}/valid.json").is_file() for s, r, v in schedule)
    initial = completed
    try:
        for engine in images:
            name = f"hybriddb-bench-{token}-{engine}"
            conflicts = capture("docker", "ps", "-aq", "--filter", f"name=^{name}$",
                                "--filter", f"label=hybriddb.benchmark={token}")
            if conflicts:
                command("docker", "rm", "-f", name, stdout=subprocess.DEVNULL)
        for size, rnd, variant in schedule:
            case = run / f"{size}-{rnd}-{variant}"
            if (case / "valid.json").exists():
                continue
            case.mkdir(exist_ok=True)
            engine = "postgresql" if variant == "postgresql" else "hybriddb"
            name = f"hybriddb-bench-{token}-{engine}"
            if engine not in containers:
                command("docker", "run", "-d", "--init", "--pull=never", "--network", "none",
                        "--platform", "linux/arm64", "--cpus", "4", "--memory", "4g",
                        "--shm-size", "512m", "--name", name, "--label", f"hybriddb.benchmark={token}",
                        "-v", f"{PROJECT}:/project:ro", "-e", "PGDATA=/tmp/bench-data",
                        "-e", "PGHOST=/tmp/bench-socket", image_ids[engine], "sleep", "infinity",
                        stdout=subprocess.DEVNULL)
                containers[engine] = name
                start_server(name, engine, run)
            env = settings(engine, option, variant, warmup, rnd)
            previous = next(iter(run.glob(f"{size}-*/valid.json")), None)
            if previous:
                env["BENCH_EXPECTED_SIGNATURE"] = json.loads(previous.read_text())["signature"]
            template = f"bench_template_{size}_{variant.replace('-', '_')}"
            if (engine, template) not in templates:
                with (run / f"setup-{size}-{variant}.log").open("a") as out:
                    execute(name, dict(env, BENCH_CREATE_TEMPLATE=template), engine, size, duration,
                            args.clients, [], out)
                templates.add((engine, template))
            for number in range(args.retries + 1):
                log = case / f"attempt-{len(list(case.glob('attempt-*.log'))) + 1:03}.log"
                print(f"[{completed+1}/{len(schedule)}] {size:,} rows · round {rnd} · {variant} · "
                      f"attempt {number+1}", flush=True)
                status = execute(name, dict(env, BENCH_TEMPLATE=template), engine, size, duration,
                                 args.clients, workloads, log)
                raw = log.read_text()
                if status and "Invalid benchmark window" in raw and number < args.retries:
                    print(f"Timing check rejected {log}; retrying from template.", flush=True)
                    continue
                if status:
                    raise RuntimeError(f"Trial failed. See {log}")
                evidence = parse(raw, workloads, duration)
                for other in run.glob(f"{size}-*/valid.json"):
                    if json.loads(other.read_text())["signature"] != evidence["signature"]:
                        raise ValueError(f"Fixture results differ from {other}; see {log}")
                save(case / "valid.json", dict(rows=size, round=rnd, variant=variant,
                                             log=str(log.relative_to(run)), **evidence))
                completed += 1
                elapsed = time.monotonic() - started
                eta = elapsed / (completed - initial) * (len(schedule) - completed)
                print(f"Completed {completed}/{len(schedule)} · elapsed {elapsed/60:.1f} min · "
                      f"remaining ~{eta/60:.1f} min", flush=True)
                break
    finally:
        for engine, name in containers.items():
            with (run / f"server-{engine}.log").open("a") as out:
                subprocess.run(["docker", "exec", name, "pg_ctl", "-w", "-t", "120", "-m", "fast", "stop"],
                               stdout=out, stderr=subprocess.STDOUT)
                subprocess.run(["docker", "exec", name, "cat", "/tmp/bench-server.log"],
                               stdout=out, stderr=subprocess.STDOUT)
                subprocess.run(["docker", "rm", "-f", name], stdout=out, stderr=subprocess.STDOUT)
        report(run)


def settings(engine, option, variant, warmup, rnd):
    env = dict(HYBRIDDB_AGE_INDEX="1", HYBRIDDB_MEASURE_MAINTENANCE="1", HYBRIDDB_REPORT_WAL_STATS="1",
               HYBRIDDB_WARMUP=str(warmup), BENCH_SEED=str(1728 + rnd))
    if engine == "hybriddb":
        for key, value in dict(BUFFERED_BTREE="1", ADAPTIVE_WRITES="1", ASYNC_RUNS="1", BLOOM_MODE="3",
                               COMPACT_INSERTS="1", WRITER_LANES="off", STAGE_BATCHING="1").items():
            env[f"HYBRIDDB_{key}"] = value
        if option:
            env[f"HYBRIDDB_{option}"] = variant.split("-", 1)[1]
    return env


def start_server(name, engine, run):
    options = "-k /tmp/bench-socket -c listen_addresses= -c shared_buffers=256MB -c fsync=on -c synchronous_commit=on -c full_page_writes=on"
    if engine == "hybriddb":
        options += " -c lsm.pending_worker=on -c lsm.shared_bloom=on"
    with (run / f"startup-{engine}.log").open("a") as out:
        command("docker", "exec", name, "bash", "-ec",
                'mkdir "$PGHOST"; initdb --locale=C --encoding=UTF8 --data-checksums -A trust; '
                'pg_ctl -w -l /tmp/bench-server.log -o "$1" start', "bash", options,
                stdout=out, stderr=subprocess.STDOUT)
    durability = capture("docker", "exec", name, "psql", "-XAt", "-d", "postgres", "-c",
                         "SELECT current_setting('fsync'),current_setting('synchronous_commit'),"
                         "current_setting('full_page_writes'),current_setting('data_checksums')")
    if durability != "on|on|on|on":
        raise ValueError(f"Unexpected durability settings: {durability}")


def execute(name, env, engine, size, duration, clients, workloads, output):
    args = ["docker", "exec"]
    for key, value in env.items():
        args.extend(["-e", f"{key}={value}"])
    args.extend([name, "bash", "/project/benchmarks/run.sh", "heap" if engine == "postgresql" else "lsm",
                 str(size), str(duration), str(clients), *workloads])
    if not isinstance(output, Path):
        return command(*args, stdout=output, stderr=subprocess.STDOUT).returncode
    with output.open("x", buffering=1) as log:
        process = subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        try:
            for line in process.stdout:
                log.write(line)
                if line.startswith(("--- ", "Validated window:", "Invalid benchmark window")):
                    print(line.rstrip(), flush=True)
            return process.wait()
        except BaseException:
            process.terminate()
            process.wait()
            raise


def interrupted(signum, frame):
    raise KeyboardInterrupt(f"signal {signum}")


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, interrupted)
    try:
        main()
    except (ValueError, OSError, RuntimeError, subprocess.CalledProcessError, KeyboardInterrupt) as error:
        sys.exit(f"Benchmark stopped: {error}")
