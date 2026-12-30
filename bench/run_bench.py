#!/usr/bin/env python3
"""Runs loadgen against every echo server on this PC and prints a comparison table.

Python 3.7 or later, no other packages. See README.md.
"""
import argparse
import csv
import json
import os
import platform
import statistics
import subprocess
import sys
import threading

EXE = ".exe" if os.name == "nt" else ""


def parse_args():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--bin", required=True, help="folder of echo_asock, echo_asio and loadgen")
    p.add_argument("--udp", type=int, choices=[0, 1], default=0, help="1: UDP instead of TCP")
    p.add_argument("--servers", nargs="+", choices=["asock", "asock_batch", "asio", "asio_batch"],
                   help="write a name twice (asock asock) to see the measurement noise")
    p.add_argument("--sizes", nargs="+", type=int)
    p.add_argument("--conns", nargs="+", type=int)
    p.add_argument("--inflight", nargs="+", type=int)
    p.add_argument("--buffer", type=int, default=0,
                   help="receive buffer of the servers, 0 = default of ASock (1404)")
    p.add_argument("--nodelay", type=int, choices=[0, 1], default=1)
    p.add_argument("--warmup", type=int, default=3)
    p.add_argument("--secs", type=int, default=10)
    p.add_argument("--repeat", type=int, default=3)
    p.add_argument("--port", type=int, default=19990)
    p.add_argument("--asock-threads", type=int, default=0, help="0 = default of ASock")
    p.add_argument("--asio-threads", type=int, default=0, help="0 = same as ASock")
    p.add_argument("--server-cpus", help='for example "0-3", "" = no restriction')
    p.add_argument("--loadgen-cpus")
    p.add_argument("--loadgen-threads", type=int, default=0)
    p.add_argument("--spin", type=int, choices=[0, 1], default=1,
                   help="1: loadgen never sleeps, so that waking it up is not measured")
    p.add_argument("--csv", help="default: bench_results.csv in the --bin folder")
    args = p.parse_args()

    if args.udp:
        # Not more requests at once than the receive buffer of the server can hold.
        defaults = {"servers": ["asock", "asio"], "sizes": [64, 1024], "conns": [1, 16], "inflight": [1, 8]}
    else:
        defaults = {"servers": ["asock", "asock_batch", "asio", "asio_batch"],
                    "sizes": [64, 1024, 16384], "conns": [1, 100], "inflight": [1, 32]}
    for name, value in defaults.items():
        if getattr(args, name) is None:
            setattr(args, name, value)
    if args.udp and any(name.endswith("_batch") for name in args.servers):
        p.error("there is no batching for UDP")

    # By default the server gets the first half of the cpus, loadgen the rest.
    cpus = os.cpu_count() or 1
    can_pin = cpus >= 2 and platform.system() in ("Windows", "Linux")
    half = cpus // 2
    if args.server_cpus is None:
        args.server_cpus = "0-%d" % (half - 1) if can_pin else ""
    if args.loadgen_cpus is None:
        args.loadgen_cpus = "%d-%d" % (half, cpus - 1) if can_pin else ""
    if args.loadgen_threads == 0:
        args.loadgen_threads = max(1, cpus - half)
    if args.csv is None:
        args.csv = os.path.join(args.bin, "bench_results.csv")
    for name in args.servers + ["loadgen"]:
        path = exe_path(args, name)
        if not os.path.isfile(path):
            p.error("not found: " + path)
    return args


def exe_path(args, name):
    files = {"asock": "echo_asock", "asock_batch": "echo_asock", "asio": "echo_asio", "asio_batch": "echo_asio"}
    return os.path.join(args.bin, files.get(name, name) + EXE)


def raise_file_limit():
    try:
        import resource
        soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
        wanted = 65536 if hard == resource.RLIM_INFINITY else min(hard, 65536)
        if soft != resource.RLIM_INFINITY and soft < wanted:
            resource.setrlimit(resource.RLIMIT_NOFILE, (wanted, hard))
    except (ImportError, ValueError, OSError):
        pass


class Server:
    def __init__(self, args, name):
        cmd = [exe_path(args, name), "--port", str(args.port), "--buffer", str(args.buffer),
               "--nodelay", str(args.nodelay)]
        if args.udp:
            cmd += ["--udp", "1"]
        if args.server_cpus:
            cmd += ["--cpus", args.server_cpus]
        if name.endswith("_batch"):
            cmd += ["--batch", "1"]
        if name.startswith("asock") and args.asock_threads:
            cmd += ["--threads", str(args.asock_threads)]
        if name.startswith("asio") and args.asio_threads:
            cmd += ["--threads", str(args.asio_threads)]
        self.proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        self.ready = self.read("READY")

    def read(self, prefix):
        line = self.proc.stdout.readline().strip()
        if not line.startswith(prefix):
            self.stop()
            raise RuntimeError("the server did not answer %s: '%s'" % (prefix, line))
        return line

    def stat(self):
        self.proc.stdin.write("stat\n")
        self.proc.stdin.flush()
        _, cpu_ns, peak = self.read("STAT").split()
        return int(cpu_ns), int(peak)

    def stop(self):
        try:
            self.proc.stdin.close()
        except OSError:
            pass
        try:
            self.proc.wait(timeout=20)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
            raise RuntimeError("the server did not stop")


def run_once(args, name, size, conns, inflight):
    server = Server(args, name)
    try:
        cmd = [exe_path(args, "loadgen"), "--port", str(args.port), "--size", str(size),
               "--conns", str(conns), "--inflight", str(inflight),
               "--threads", str(args.loadgen_threads), "--spin", str(args.spin),
               "--warmup", str(args.warmup), "--secs", str(args.secs)]
        if args.udp:
            cmd += ["--udp", "1"]
        if args.loadgen_cpus:
            cmd += ["--cpus", args.loadgen_cpus]
        load = subprocess.Popen(cmd, stdout=subprocess.PIPE, text=True)
        timer = threading.Timer(args.warmup + args.secs + 60, load.kill)
        timer.start()
        try:
            before = after = result = None
            for line in load.stdout:
                if line.startswith("MEASURE_START"):
                    before = server.stat()
                elif line.startswith("MEASURE_END"):
                    after = server.stat()
                elif line.startswith("RESULT "):
                    result = json.loads(line[7:])
            code = load.wait()
        finally:
            timer.cancel()
            if load.poll() is None:
                load.kill()
                load.wait()
        if not (before and after and result):
            raise RuntimeError("loadgen failed (exit code %d)" % code)
        # 100% : one cpu was fully busy
        result["server_cpu"] = (after[0] - before[0]) / 1e9 / result["elapsed"] * 100
        result["cpu_us_per_req"] = (after[0] - before[0]) / 1e3 / max(1, result["count"])
        result["server_peak_mb"] = after[1] / 1e6
        result["server_info"] = server.ready
        return result
    finally:
        server.stop()


def main():
    args = parse_args()
    raise_file_limit()
    cases = [(s, c, i) for s in args.sizes for c in args.conns for i in args.inflight]
    total = len(cases) * len(args.servers) * args.repeat
    print("%s, %s, %s cpus, server cpus [%s], loadgen cpus [%s] threads %d, buffer %s, nodelay %d, spin %d" % (
        "UDP" if args.udp else "TCP", platform.platform(), os.cpu_count(), args.server_cpus, args.loadgen_cpus,
        args.loadgen_threads, args.buffer or "default", args.nodelay, args.spin))
    print("%d runs, about %.0f minutes" % (total, total * (args.warmup + args.secs + 1) / 60))

    # a name written twice becomes asock, asock#2
    labels = []
    for name in args.servers:
        cnt = sum(1 for _, used in labels if used == name)
        labels.append((name if cnt == 0 else "%s#%d" % (name, cnt + 1), name))

    rows, failed, done = [], 0, 0
    for size, conns, inflight in cases:
        for rep in range(args.repeat):
            # Change the order every time, so that heat or background work hits all of them.
            for label, name in labels if rep % 2 == 0 else labels[::-1]:
                done += 1
                print("[%d/%d] %s size=%d conns=%d inflight=%d ... " % (
                    done, total, label, size, conns, inflight), end="", flush=True)
                try:
                    result = run_once(args, name, size, conns, inflight)
                except RuntimeError as error:
                    failed += 1
                    print("FAILED: %s" % error)
                    continue
                print("%.0f req/s%s" % (result["rps"],
                                        "  ERRORS: %d" % result["errors"] if result["errors"] else ""))
                rows.append(dict(server=label, size=size, conns=conns, inflight=inflight,
                                 repeat=rep + 1, **result))

    if rows:
        with open(args.csv, "w", newline="", encoding="utf-8") as f:
            writer = csv.DictWriter(f, fieldnames=list(rows[0]))
            writer.writeheader()
            writer.writerows(rows)

    print("\nmedian of %d runs (req/s: lowest-highest in brackets)\n" % args.repeat)
    print("| size | conns | inflight | server | req/s | MB/s | p50 us | p99 us | p99.9 us "
          "| server CPU | CPU us/req | peak MB | notes |")
    print("|" + "---|" * 13)
    for size, conns, inflight in cases:
        for label, _ in labels:
            group = [r for r in rows if (r["server"], r["size"], r["conns"], r["inflight"]) ==
                     (label, size, conns, inflight)]
            if not group:
                print("| %d | %d | %d | %s | FAILED |" % (size, conns, inflight, label) + " |" * 8)
                continue

            def mid(key):
                return statistics.median(r[key] for r in group)
            notes = []
            if len(group) < args.repeat:
                notes.append("%d runs failed" % (args.repeat - len(group)))
            if any(r["errors"] for r in group):
                notes.append("errors")
            if any(r["idle_conns"] for r in group):
                notes.append("some connections got no answer")
            lost = sum(r["lost"] for r in group)
            if lost:
                notes.append("lost %.4f%%" % (100 * lost / (lost + sum(r["count"] for r in group))))
            if mid("loadgen_busy") > 90:
                notes.append("loadgen busy (%.0f%%)" % mid("loadgen_busy"))
            rps = [r["rps"] for r in group]
            print("| %d | %d | %d | %s | %s (%s-%s) | %.1f | %.0f | %.0f | %.0f | %.0f%% | %.2f | %.0f | %s |" % (
                size, conns, inflight, label, format(mid("rps"), ",.0f"),
                format(min(rps), ",.0f"), format(max(rps), ",.0f"),
                mid("mbps"), mid("p50_us"), mid("p99_us"), mid("p999_us"),
                mid("server_cpu"), mid("cpu_us_per_req"), mid("server_peak_mb"), ", ".join(notes)))
    if rows:
        print("\nall runs: " + args.csv)
    return 1 if failed or any(r["errors"] for r in rows) else 0


if __name__ == "__main__":
    sys.exit(main())
