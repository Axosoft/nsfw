/* eslint-disable no-console */
// Compares a directory watcher with coalesceEvents and without it under three workloads: writes to a few files in
// turn, short-lived files coming and going beside a file written repeatedly, and a burst of files at unique paths. For
// each it measures the events delivered, the CPU the watching process used, its peak memory (VmHWM) and, for every
// write, the time until an event of its path is next delivered, at p50 and p99. Each run takes a fresh process, and
// the writes come from another one. Linux only: the latency compares CLOCK_MONOTONIC across processes.
// Usage: node js/scripts/benchmark-coalescing.js [runs] [baseline module]
// A baseline module, the js/dist directory of another checkout say, is also measured without the option.
const cp = require('child_process');
const fs = require('fs');
const os = require('os');
const path = require('path');

const WORKLOADS = {
  // Four files written in turn, so that inotify never merges two writes in a row.
  repeated: {
    setup: ['a', 'b', 'c', 'd'],
    *writes() {
      for (let i = 0; i < 25000; i++) {
        for (const file of ['a', 'b', 'c', 'd']) yield ['append', file];
      }
    }
  },
  // A database and its journal, as SQLite writes them.
  ephemeral: {
    setup: ['db'],
    *writes() {
      for (let i = 0; i < 10000; i++) {
        yield ['append', 'db'];
        yield ['write', 'journal'];
        yield ['append', 'journal'];
        yield ['append', 'db'];
        yield ['unlink', 'journal'];
      }
    }
  },
  // What the option can't fold: what it costs.
  unique: {
    setup: [],
    *writes() {
      for (let i = 0; i < 20000; i++) yield ['write', `unique-${i}`];
    }
  }
};

const now = () => Number(process.hrtime.bigint());

// Writes the workload in directory and prints, for each write, its path and when it returned.
function writer(workload, directory) {
  const files = [];
  const indices = new Map();
  const writes = [];
  for (const [operation, file] of WORKLOADS[workload].writes()) {
    const filePath = path.join(directory, file);
    if (operation === 'append') fs.appendFileSync(filePath, 'x');
    else if (operation === 'write') fs.writeFileSync(filePath, 'x');
    else fs.unlinkSync(filePath);
    if (operation === 'unlink') continue;
    if (!indices.has(file)) indices.set(file, files.push(file) - 1);
    writes.push(indices.get(file), now());
  }
  fs.writeFileSync(path.join(directory, 'end'), '');
  process.stdout.write(JSON.stringify({ files, writes }));
}

function peakKiB() {
  return Number(/^VmHWM:\s+(\d+) kB$/m.exec(fs.readFileSync('/proc/self/status', 'utf8'))[1]);
}

function percentile(sorted, fraction) {
  return sorted.length === 0 ? NaN : sorted[Math.min(sorted.length - 1, Math.floor(sorted.length * fraction))];
}

// Watches a new directory while a writer process runs the workload, and prints what it measured.
async function watcher(workload, mode, modulePath) {
  const nsfw = require(modulePath);
  const directory = fs.mkdtempSync(path.join(os.tmpdir(), 'nsfw-coalescing-'));
  try {
    for (const file of WORKLOADS[workload].setup) fs.writeFileSync(path.join(directory, file), '');
    // When each path was delivered, in order.
    const deliveries = new Map();
    let events = 0;
    let ended = false;
    let error;
    const watch = await nsfw(directory, batch => {
      const delivered = now();
      events += batch.length;
      for (const event of batch) {
        const file = event.file ?? event.newFile;
        if (file === 'end') ended = true;
        let times = deliveries.get(file);
        if (!times) deliveries.set(file, times = []);
        if (times[times.length - 1] !== delivered) times.push(delivered);
      }
    }, { coalesceEvents: mode === 'on', errorCallback: failure => { error = failure.message; } });
    await watch.start();
    global.gc();
    const cpuBefore = process.cpuUsage();
    const output = await new Promise((resolve, reject) => {
      const child = cp.execFile(process.execPath, [__filename, '--writer', workload, directory],
        { maxBuffer: 1 << 30 }, (failure, stdout) => failure ? reject(failure) : resolve(stdout));
      child.stdin.end();
    });
    while (!ended && !error) await new Promise(resolve => setTimeout(resolve, 10));
    const cpu = process.cpuUsage(cpuBefore);
    await watch.stop();

    const { files, writes } = JSON.parse(output);
    const latencies = [];
    let missed = 0;
    for (let i = 0; i < writes.length; i += 2) {
      const times = deliveries.get(files[writes[i]]) || [];
      const written = writes[i + 1];
      let low = 0;
      let high = times.length;
      while (low < high) {
        const middle = (low + high) >> 1;
        if (times[middle] < written) low = middle + 1;
        else high = middle;
      }
      if (low === times.length) missed++;
      else latencies.push((times[low] - written) / 1e6);
    }
    latencies.sort((a, b) => a - b);
    process.stdout.write(JSON.stringify({
      events,
      cpuMs: (cpu.user + cpu.system) / 1000,
      peakMiB: peakKiB() / 1024,
      p50Ms: percentile(latencies, 0.5),
      p99Ms: percentile(latencies, 0.99),
      missed,
      error
    }));
  } finally {
    fs.rmSync(directory, { recursive: true, force: true });
  }
}

function measure(workload, mode, modulePath) {
  const output = cp.execFileSync(process.execPath,
    ['--expose-gc', __filename, '--watcher', workload, mode, modulePath], { maxBuffer: 1 << 20 });
  const result = JSON.parse(output);
  if (result.error) throw new Error(`${workload} ${mode}: ${result.error}`);
  return result;
}

function main() {
  const [runsArgument = '5', baseline] = process.argv.slice(2);
  const runs = Number(runsArgument);
  if (!Number.isInteger(runs) || runs < 1) {
    throw new Error('Usage: node js/scripts/benchmark-coalescing.js [runs] [baseline module]');
  }
  const modulePath = path.resolve(__dirname, '../dist');
  const configurations = [['off', modulePath, 'off'], ['on', modulePath, 'on']];
  if (baseline) configurations.unshift(['baseline', path.resolve(baseline), 'off']);
  // Unreported: the first run warms up the filesystem and the code it loads.
  measure('unique', 'off', modulePath);
  console.log('| Workload | Watcher | Events | CPU ms | Peak MiB | p50 ms | p99 ms |');
  console.log('| --- | --- | ---: | ---: | ---: | ---: | ---: |');
  for (const workload of Object.keys(WORKLOADS)) {
    const results = new Map(configurations.map(([name]) => [name, []]));
    for (let run = 0; run < runs; run++) {
      for (const [name, configurationModule, mode] of configurations) {
        results.get(name).push(measure(workload, mode, configurationModule));
      }
    }
    for (const [name, measured] of results) {
      const median = key => measured.map(result => result[key]).sort((a, b) => a - b)[Math.floor(runs / 2)];
      const missed = Math.max(...measured.map(result => result.missed));
      console.log(`| ${workload} | ${name} | ${median('events')} | ${median('cpuMs').toFixed(0)} | ` +
        `${median('peakMiB').toFixed(1)} | ${median('p50Ms').toFixed(0)} | ${median('p99Ms').toFixed(0)} |` +
        (missed > 0 ? ` ${missed} writes never reported` : ''));
    }
  }
}

const [role, ...rest] = process.argv.slice(2);
if (role === '--writer') {
  writer(...rest);
} else if (role === '--watcher') {
  watcher(...rest).catch(error => {
    console.error(error);
    process.exit(1);
  });
} else {
  main();
}
