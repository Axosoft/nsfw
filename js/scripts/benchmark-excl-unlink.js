/* eslint-disable no-console */
// Compares two builds of the Linux addon on writes through descriptors of removed files: another process opens
// files in a watched directory, removes them and writes to each in turn through its descriptor. Each sample runs in a
// fresh Node process, with one unreported warmup per build and the order alternated between rounds, and reports the
// events delivered and the CPU time the watching process took until the last of them.
// Usage: node js/scripts/benchmark-excl-unlink.js <base.node> <candidate.node> [--runs N] [--files N] [--writes N]
//   [--dir path]
// --writes is per file. --dir is where the watched directory is made, the system's temporary directory by default.
const cp = require('child_process');
const fs = require('fs');
const os = require('os');
const path = require('path');
const { parseArgs } = require('util');

const WORKER = String.raw`
const fs = require('node:fs');
const path = require('node:path');
const cp = require('node:child_process');
const { once } = require('node:events');
const [modulePath, root, files, writes, maxQueuedEvents] = process.argv.slice(1);
const nsfw = require(modulePath);

const WRITER = 'const fs = require("node:fs");' +
  'const [files, writes] = process.argv.slice(1, 3).map(Number);' +
  'const paths = process.argv.slice(3);' +
  'const fds = paths.map(file => fs.openSync(file, "a"));' +
  'paths.forEach(file => fs.unlinkSync(file));' +
  'for (let i = 0; i < writes; i++) for (const fd of fds) fs.writeSync(fd, "x");' +
  'fds.forEach(fd => fs.closeSync(fd));';

let writer;
let failed = false;
function fail(error) {
  if (failed) return;
  failed = true;
  console.error(error);
  if (writer) writer.kill('SIGKILL');
  else process.exit(1);
}
// execFileSync sends SIGTERM on timeout. Stop the writer and let main wait for its exit.
process.on('SIGTERM', () => fail(new Error('The benchmark worker was terminated.')));

async function main() {
  const paths = Array.from({ length: Number(files) }, (_, i) => path.join(root, 'file' + i));
  paths.forEach(file => fs.writeFileSync(file, ''));
  const counts = {};
  let delivered;
  const barrier = 'barrier.file';
  const watch = await nsfw(root, batch => {
    for (const event of batch) {
      if (event.file === barrier) {
        delivered();
      } else {
        const name = nsfw.ActionType[event.action];
        counts[name] = (counts[name] || 0) + 1;
      }
    }
  }, { debounceMS: 1, maxQueuedEvents: Number(maxQueuedEvents), errorCallback: fail });
  await watch.start();
  const done = new Promise(resolve => { delivered = resolve; });
  const cpu = process.cpuUsage();
  // Keep the watcher's event loop free to deliver events while the writer runs.
  writer = cp.spawn(process.execPath, ['-e', WRITER, files, writes, ...paths], { stdio: 'inherit' });
  try {
    const [status, signal] = await once(writer, 'exit');
    if (status !== 0) throw new Error('The writer exited with ' + (signal || 'status ' + status));
  } finally {
    writer = undefined;
    if (failed) process.exit(1);
  }
  fs.writeFileSync(path.join(root, barrier), '');
  await done;
  const { user, system } = process.cpuUsage(cpu);
  await watch.stop();
  console.log(JSON.stringify({ events: counts, cpu_ms: (user + system) / 1000 }));
}

main().catch(fail);
`;

function usage(message) {
  console.error(message);
  console.error('Usage: node js/scripts/benchmark-excl-unlink.js <base.node> <candidate.node> [--runs N] [--files N] ' +
    '[--writes N] [--dir path]');
  process.exit(2);
}

function parseArguments() {
  let parsed;
  try {
    parsed = parseArgs({
      allowPositionals: true,
      options: {
        runs: { type: 'string', default: '11' },
        files: { type: 'string', default: '32' },
        writes: { type: 'string', default: '100' },
        dir: { type: 'string', default: os.tmpdir() }
      }
    });
  } catch (error) {
    usage(error.message);
  }
  const { values, positionals } = parsed;
  const options = { dir: path.resolve(values.dir) };
  for (const key of ['runs', 'files', 'writes']) {
    options[key] = Number(values[key]);
    if (!Number.isSafeInteger(options[key]) || options[key] < 1) usage(`--${key} must be a positive integer`);
  }
  // The base can queue one deletion and every write per file, plus the barrier. Keep at least the default queue size.
  // The kernel's fs.inotify.max_queued_events still limits how far the native reader can fall behind.
  options.maxQueuedEvents = Math.max(1_000_000, options.files * (options.writes + 1) + 2);
  if (!Number.isSafeInteger(options.maxQueuedEvents)) usage('The event count for --files and --writes is too large.');
  if (positionals.length !== 2) usage('Give the base and candidate native bindings.');
  const bindings = positionals.map(binding => path.resolve(binding));
  for (const binding of bindings) {
    if (!fs.statSync(binding, { throwIfNoEntry: false })?.isFile()) usage(`Not a native binding file: ${binding}`);
  }
  return { ...options, bindings };
}

function sample(module, binding, { files, writes, dir, maxQueuedEvents }) {
  const root = fs.mkdtempSync(path.join(dir, 'nsfw-excl-unlink-'));
  try {
    const args = ['-e', WORKER, module, root, String(files), String(writes), String(maxQueuedEvents)];
    const output = cp.execFileSync(process.execPath, args, {
      env: { ...process.env, NSFW_NATIVE_BINDING: binding },
      encoding: 'utf8',
      stdio: ['ignore', 'pipe', 'inherit'],
      timeout: 120000
    });
    return JSON.parse(output.trim().split('\n').pop());
  } finally {
    fs.rmSync(root, { recursive: true, force: true });
  }
}

function main() {
  if (process.platform !== 'linux') usage('This benchmark needs Linux.');
  const options = parseArguments();
  const module = path.resolve(__dirname, '..', 'dist', 'index.js');
  if (!fs.existsSync(module)) usage('Build js/dist first with node js/scripts/build.js');
  const variants = [['base', options.bindings[0]], ['candidate', options.bindings[1]]];
  const results = { base: [], candidate: [] };
  for (let round = 0; round <= options.runs; round++) {
    const order = round % 2 ? variants : [...variants].reverse();
    for (const [variant, binding] of order) {
      const result = sample(module, binding, options);
      // Round 0 warms up the filesystem cache and the binary of each build.
      if (round === 0) continue;
      results[variant].push(result);
      console.log(JSON.stringify({ round, variant, ...result }));
    }
  }
  const median = values => {
    const sorted = [...values].sort((a, b) => a - b);
    const middle = Math.floor(sorted.length / 2);
    return sorted.length % 2 ? sorted[middle] : (sorted[middle - 1] + sorted[middle]) / 2;
  };
  for (const [variant] of variants) {
    const samples = results[variant];
    const actions = [...new Set(samples.flatMap(result => Object.keys(result.events)))].sort();
    const events = actions.map(action => `${action}=${median(samples.map(result => result.events[action] || 0))}`);
    console.log(`${variant}: median cpu_ms=${median(samples.map(result => result.cpu_ms)).toFixed(1)} ` +
      `events ${events.join(' ') || 'none'} (${options.files} files, ${options.files * options.writes} writes)`);
  }
}

main();
