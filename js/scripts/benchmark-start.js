/* eslint-disable no-console */
// Measures how long start() takes on a directory tree, how much memory the watcher holds once started and, on Linux,
// how many inotify watches it takes.
// Usage: node --expose-gc js/scripts/benchmark-start.js <path> [runs] [extra-root ...]
const fs = require('fs');
const path = require('path');
const { performance } = require('perf_hooks');
const nsfw = require('../dist');

const gc = global.gc || (() => {});

function fail(error) {
  console.error(error);
  process.exit(1);
}

function makeWatchers(roots) {
  return Promise.all(roots.map(root => nsfw(root, () => {}, { debounceMS: 500, errorCallback: fail })));
}

async function measure(roots) {
  const watchers = await makeWatchers(roots);
  gc();
  const rssBefore = process.memoryUsage().rss;
  const startedAt = performance.now();
  for (const watcher of watchers) await watcher.start();
  const startMS = performance.now() - startedAt;
  gc();
  const rssDelta = process.memoryUsage().rss - rssBefore;
  const stoppedAt = performance.now();
  for (const watcher of watchers.reverse()) await watcher.stop();
  const stopMS = performance.now() - stoppedAt;
  return { startMS, stopMS, rssDelta };
}

function peakRssKiB() {
  // On Linux getrusage can include memory used before exec(), when the shell was still running.
  if (process.platform === 'linux' && fs.existsSync('/proc/self/status')) {
    const status = fs.readFileSync('/proc/self/status', 'utf8');
    const peak = /^VmHWM:\s+(\d+) kB$/m.exec(status);
    if (peak) return Number(peak[1]);
  }
  return process.resourceUsage().maxRSS;
}

// Reading fdinfo for a large tree allocates several MiB. Take this sample after recording the timing and peak RSS.
async function watchCount(roots) {
  const { countInotifyWatches } = require('../spec/common');
  const watchers = await makeWatchers(roots);
  const before = countInotifyWatches();
  for (const watcher of watchers) await watcher.start();
  try {
    return countInotifyWatches() - before;
  } finally {
    for (const watcher of watchers.reverse()) await watcher.stop();
  }
}

async function main() {
  const [targetArg, runsArg = '5', ...extraRoots] = process.argv.slice(2);
  if (!targetArg) {
    throw new Error('Usage: node --expose-gc js/scripts/benchmark-start.js <path> [runs] [extra-root ...]');
  }
  const roots = [targetArg, ...extraRoots].map(root => path.resolve(root));
  const runs = Number(runsArg);
  if (!Number.isInteger(runs) || runs < 1) {
    throw new Error('runs must be a positive integer');
  }
  // Later runs can reuse memory and filesystem cache populated by the first start.
  const { rssDelta } = await measure(roots);
  const results = [];
  for (let i = 0; i < runs; ++i) {
    results.push(await measure(roots));
  }
  const median = (key) => results.map((result) => result[key]).sort((a, b) => a - b)[Math.floor(runs / 2)];
  console.log(`start_ms=${median('startMS').toFixed(1)}`);
  console.log(`stop_ms=${median('stopMS').toFixed(1)}`);
  console.log(`rss_delta_mb=${(rssDelta / 1024 / 1024).toFixed(1)}`);
  console.log(`max_rss_mb=${(peakRssKiB() / 1024).toFixed(1)}`);
  if (process.platform === 'linux' && fs.existsSync('/proc/self/fdinfo')) {
    console.log(`watches=${await watchCount(roots)}`);
  }
}

main().catch(fail);
