"""Compare builds in fresh Node processes, with one unreported warmup per build.

The before snapshot follows watcher creation and GC. The active snapshot follows
start() before another forced GC. The settled snapshot follows that GC.
"""

import argparse
import json
import os
from pathlib import Path
import select
import subprocess
import sys


NODE_WORKER = r"""
const { readSync, writeSync } = require('node:fs');
const { performance } = require('node:perf_hooks');
const [modulePath, ...roots] = process.argv.slice(1);
const nsfw = require(modulePath);
const ack = Buffer.alloc(1);

function fail(error) {
  console.error(error);
  process.exit(1);
}

function checkpoint(name, startMs = 0) {
  writeSync(1, `${name} ${startMs}\n`);
  if (readSync(0, ack, 0, ack.length, null) !== 1) {
    throw new Error('Benchmark controller closed the checkpoint pipe');
  }
}

async function main() {
  const watches = await Promise.all(roots.map(root => nsfw(root, () => {}, { errorCallback: fail })));
  checkpoint('ready');
  global.gc();
  checkpoint('before');
  const start = performance.now();
  for (const watch of watches) await watch.start();
  checkpoint('active', performance.now() - start);
  global.gc();
  checkpoint('settled');
  for (const watch of watches.reverse()) await watch.stop();
}

main().catch(fail);
"""

CHECKPOINT_TIMEOUT = 180
FIELDS = ("Rss", "Pss", "Anonymous")


def receive(process, expected):
    if not select.select([process.stdout], [], [], CHECKPOINT_TIMEOUT)[0]:
        raise TimeoutError(f"Node timed out before {expected}")
    message = process.stdout.readline().decode().split()
    if not message:
        raise RuntimeError(f"Node exited before {expected}")
    if len(message) != 2 or message[0] != expected:
        raise RuntimeError(f"Expected {expected}, received {message}")
    return float(message[1])


def memory_snapshot(proc):
    snapshot = {}
    with (proc / "smaps_rollup").open() as rollup:
        for line in rollup:
            key, _, value = line.partition(":")
            if key in FIELDS:
                snapshot[key] = int(value.split()[0])
    if len(snapshot) != len(FIELDS):
        raise RuntimeError(f"Missing memory fields in {proc / 'smaps_rollup'}")
    return snapshot


def count_watches(proc):
    watches = 0
    for descriptor in (proc / "fdinfo").iterdir():
        try:
            with descriptor.open("rb") as info:
                watches += sum(line.startswith(b"inotify wd:") for line in info)
        except FileNotFoundError:
            continue
    return watches


def sample(module, roots, binding, shared):
    env = {**os.environ, "NSFW_NATIVE_BINDING": str(binding)}
    if shared is not None:
        env["NSFW_LINUX_SHARED_INOTIFY"] = "1" if shared else "0"
    command = ["node", "--expose-gc", "-e", NODE_WORKER, str(module), *map(str, roots)]
    with subprocess.Popen(command, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
        proc = Path("/proc") / str(process.pid)
        result = {}
        try:
            for stage in ("ready", "before", "active", "settled"):
                start_ms = receive(process, stage)
                if stage != "ready":
                    result[stage] = memory_snapshot(proc)
                if stage == "before":
                    before_watches = count_watches(proc)
                elif stage == "active":
                    result["start_ms"] = start_ms
                    result["watches"] = count_watches(proc) - before_watches
                process.stdin.write(b"\n")
                process.stdin.flush()
            try:
                status = process.wait(CHECKPOINT_TIMEOUT)
            except subprocess.TimeoutExpired as error:
                raise TimeoutError("Node timed out stopping the watcher") from error
            if status != 0:
                raise RuntimeError(f"Node exited with status {status}")
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
        return result


def main():
    parser = argparse.ArgumentParser(
        description="Compare Linux watcher startup and memory. JSONL memory fields are in KiB."
    )
    parser.add_argument("tree", type=Path)
    parser.add_argument("base", type=Path)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--also", type=Path, action="append", default=[],
                        help="additional subscription root, repeatable (including the same path)")
    parser.add_argument("--compare-private", action="store_true",
                        help="also measure the candidate with NSFW_LINUX_SHARED_INOTIFY=0")
    parser.add_argument("--runs", type=int, default=5, help="number of measured pairs (default: 5)")
    args = parser.parse_args()
    if sys.platform != "linux" or not Path("/proc/self/smaps_rollup").is_file():
        parser.error("Linux with /proc/self/smaps_rollup is required")
    if args.runs < 1:
        parser.error("--runs must be positive")
    roots = [root.absolute() for root in [args.tree, *args.also]]
    for root in roots:
        if not root.is_dir():
            parser.error(f"not a directory: {root}")
    module = Path(__file__).resolve().parent.parent / "dist" / "index.js"
    if not module.is_file():
        parser.error("build js/dist first with node js/scripts/build.js")

    variants = [("base", args.base.absolute()), ("pr", args.candidate.absolute())]
    if args.compare_private:
        variants.append(("private", args.candidate.absolute()))
    for _, binding in variants:
        if not binding.is_file():
            parser.error(f"not a native binding file: {binding}")

    for round_number in range(args.runs + 1):
        order = variants if round_number % 2 else reversed(variants)
        for variant, binding in order:
            try:
                result = sample(module, roots, binding, variant != "private" if args.compare_private else None)
            except (OSError, ValueError, RuntimeError) as error:
                parser.exit(1, f"{variant} round {round_number}: {error}\n")
            if round_number:
                print(json.dumps({"round": round_number, "variant": variant, **result}), flush=True)


if __name__ == "__main__":
    main()
