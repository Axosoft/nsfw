const { describe } = require('node:test');
const assert = require('assert');
const fs = require('fs');
const fsp = require('fs/promises');
const path = require('path');

const { DEBOUNCE, WORKDIR: workDir, afterEach, beforeEach, it, sleep, waitForEvent, waitUntil } = require('./common');

const nsfw = require('../dist');

const { CREATED, MODIFIED, RENAMED } = nsfw.actions;
const ACTIONS = ['CREATED', 'DELETED', 'MODIFIED', 'RENAMED'];
const QUEUE_OVERFLOW = 'Event queue exceeded maxQueuedEvents, events were lost';

// The debounce of the watchers that compare: every change a test makes waits it out in one batch, the one after the
// batch of a primer file.
const WINDOW_MS = 4000;
// Between two changes, so that every backend tells them apart: FSEvents merges changes of a path made close together.
const STEP_MS = 100;

// FSEvents merges the changes of a path itself, so it may report fewer modifications than were made.
const reportsEveryWrite = process.platform !== 'darwin';

describe('Coalescing events', function() {
  let watched;

  beforeEach(async function() {
    await fsp.rm(workDir, { recursive: true, force: true });
    await fsp.mkdir(path.join(workDir, 'watched'), { recursive: true });
    watched = await fsp.realpath(path.join(workDir, 'watched'));
    for (const file of ['a', 'b', 'db', 'renamed-in']) {
      await fsp.writeFile(path.join(watched, file), file);
    }
    for (const directory of ['d', 'e']) {
      await fsp.mkdir(path.join(watched, directory));
      await fsp.writeFile(path.join(watched, directory, 'f'), directory);
    }
  });

  afterEach(function() {
    return fsp.rm(workDir, { recursive: true, force: true });
  });

  const at = (...names) => path.join(watched, ...names);
  const append = (...names) => () => fs.appendFileSync(at(...names), 'x');
  const write = (...names) => () => fs.writeFileSync(at(...names), 'new');
  const unlink = (...names) => () => fs.unlinkSync(at(...names));
  const rename = (from, to) => () => fs.renameSync(at(...from.split('/')), at(...to.split('/')));

  // Where an event happened, relative to the watched directory and '/' separated.
  const relative = (directory, file) => path.relative(watched, path.join(directory, file)).split(path.sep).join('/');
  const describeEvent = event => event.action === RENAMED ?
    `RENAMED ${relative(event.directory, event.oldFile)} -> ${relative(event.newDirectory, event.newFile)}` :
    `${ACTIONS[event.action]} ${relative(event.directory, event.file)}`;
  const pathsOf = event => event.action === RENAMED ?
    [relative(event.directory, event.oldFile), relative(event.newDirectory, event.newFile)] :
    [relative(event.directory, event.file)];
  // The events about the given paths or what is below them, described. Windows also reports a directory as modified
  // when an entry in it changes, which no test here is about.
  const about = (events, ...names) => events
    .filter(event => !(event.action === MODIFIED && event.kind === nsfw.kinds.DIRECTORY))
    .filter(event => pathsOf(event).some(at => names.some(name => at === name || at.startsWith(name + '/'))))
    .map(describeEvent);
  const count = (events, description) => events.map(describeEvent).filter(event => event === description).length;

  // The rules of the README, applied to the events of one batch: what a watcher with the option has left to drop.
  function coalesce(events) {
    const queued = new Map();
    const forget = at => {
      for (const key of [...queued.keys()]) {
        if (key === at || key.startsWith(at + '/')) queued.delete(key);
      }
    };
    return events.filter(event => {
      const [from, to] = pathsOf(event);
      if (event.action === MODIFIED) {
        if (queued.get(from) === event.kind) return false;
        queued.set(from, event.kind);
        return true;
      }
      forget(from);
      if (event.action === CREATED) queued.set(from, event.kind);
      if (to !== undefined) forget(to);
      return true;
    });
  }

  // Watches the directory with the option and without it, makes the changes of steps once the watcher with it has
  // delivered a first batch, and returns what each reported about them.
  async function observe(steps, { on: onOptions = {}, off: offOptions = {} } = {}) {
    let primed;
    const primedBatch = new Promise(resolve => { primed = resolve; });
    const isMarker = (event, name) => event.file === name && event.directory === watched;
    const watchers = {};
    for (const [name, options] of [['on', { ...onOptions, coalesceEvents: true }], ['off', offOptions]]) {
      const batches = [];
      const errors = [];
      watchers[name] = {
        batches,
        errors,
        watcher: await nsfw(watched, batch => {
          batches.push(batch);
          if (name === 'on' && batch.some(event => isMarker(event, 'primer'))) primed(batches.length);
        }, { debounceMS: WINDOW_MS, errorCallback: error => errors.push(error), ...options })
      };
    }
    try {
      await Promise.all(Object.values(watchers).map(({ watcher }) => watcher.start()));
      await fsp.writeFile(at('primer'), '');
      const primerBatches = await primedBatch;
      for (const step of steps) {
        await step();
        await sleep(STEP_MS);
      }
      await fsp.writeFile(at('end'), '');
      for (const { batches, errors } of Object.values(watchers)) {
        await waitUntil(() => errors.length > 0 || batches.flat().some(event => isMarker(event, 'end')),
          { timeout: WINDOW_MS * 5, message: 'The end of the changes was not reported' });
        assert.deepStrictEqual(errors, []);
      }

      const isChange = event => !isMarker(event, 'primer') && !isMarker(event, 'end');
      const window = watchers.on.batches.slice(primerBatches);
      // All of them in one batch, or the option had nothing to drop between the batches.
      assert.strictEqual(window.length, 1,
        `The changes took longer than debounceMS: ${JSON.stringify(window.map(batch => batch.map(describeEvent)))}`);
      const off = watchers.off.batches.flat();
      const primer = off.findIndex(event => isMarker(event, 'primer'));
      const end = off.findIndex(event => isMarker(event, 'end'));
      const on = window[0].filter(isChange);
      // Nothing it kept could have been dropped.
      assert.deepStrictEqual(coalesce(on).map(describeEvent), on.map(describeEvent));
      return { on, off: off.slice(primer + 1, end).filter(isChange) };
    } finally {
      await Promise.all(Object.values(watchers).map(({ watcher }) => watcher.stop().catch(() => {})));
    }
  }

  it('rejects a coalesceEvents that is not a boolean', async function() {
    for (const watchPath of [watched, at('a')]) {
      for (const coalesceEvents of [1, 'true', null]) {
        await assert.rejects(() => nsfw(watchPath, () => {}, { coalesceEvents }),
          /^TypeError: coalesceEvents must be a boolean/, String(coalesceEvents));
      }
    }
    for (const coalesceEvents of [1, 'true', null, undefined]) {
      // Also when the native watcher is built without the JavaScript layer.
      assert.throws(() => new nsfw._native(watched, () => {}, { coalesceEvents }),
        /^TypeError: options.coalesceEvents must be a boolean/, String(coalesceEvents));
    }
  });

  it('reports a file modified repeatedly within debounceMS as modified once, and every time without the option',
    async function() {
      const { on, off } = await observe(Array.from({ length: 5 }, () => () => {
        append('a')();
        append('b')();
      }));
      assert.deepStrictEqual(about(on, 'a', 'b'), ['MODIFIED a', 'MODIFIED b']);
      for (const file of ['a', 'b']) {
        const modifications = count(off, `MODIFIED ${file}`);
        assert.ok(reportsEveryWrite ? modifications >= 5 : modifications >= 1, about(off, 'a', 'b').join(', '));
      }
    });

  it('folds the modifications of a file into its creation', async function() {
    const { on } = await observe([write('c'), append('c'), append('c')]);
    assert.deepStrictEqual(about(on, 'c'), ['CREATED c']);
  });

  it('reports a file created, removed and created again as all three', async function() {
    const { on } = await observe([write('c'), unlink('c'), write('c'), append('c')]);
    assert.deepStrictEqual(about(on, 'c'), ['CREATED c', 'DELETED c', 'CREATED c']);
  });

  it('folds no modification into one of a file removed meanwhile', async function() {
    const { on } = await observe([append('a'), unlink('a'), write('a'), append('a')]);
    assert.deepStrictEqual(about(on, 'a'), ['MODIFIED a', 'DELETED a', 'CREATED a']);
  });

  it('folds no modification into one of a file renamed away or replaced meanwhile', async function() {
    const { on } = await observe([
      append('a'), rename('a', 'moved'), rename('renamed-in', 'a'), append('a'), append('moved'),
      append('b'), write('tmp'), rename('tmp', 'b'), append('b')
    ]);
    assert.deepStrictEqual(about(on, 'a', 'moved', 'renamed-in'),
      ['MODIFIED a', 'RENAMED a -> moved', 'RENAMED renamed-in -> a', 'MODIFIED a', 'MODIFIED moved']);
    // Windows can report the file replaced as removed first.
    const replaced = about(on, 'b', 'tmp');
    assert.deepStrictEqual(replaced.filter(event => event !== 'DELETED b'),
      ['MODIFIED b', 'CREATED tmp', 'RENAMED tmp -> b', 'MODIFIED b'], replaced.join(', '));
  });

  it('folds no modification across a rename of a directory above the file', async function() {
    const { on } = await observe([append('d', 'f'), rename('d', 'moved'), rename('e', 'd'), append('d', 'f')]);
    assert.deepStrictEqual(about(on, 'd', 'e', 'moved'),
      ['MODIFIED d/f', 'RENAMED d -> moved', 'RENAMED e -> d', 'MODIFIED d/f']);
  });

  it('keeps folding the modifications of a file while short-lived files come and go beside it', async function() {
    const steps = [];
    for (let i = 0; i < 3; i++) {
      steps.push(append('db'), write('journal'), append('journal'), append('db'), unlink('journal'));
    }
    const { on, off } = await observe(steps);
    assert.deepStrictEqual(about(on, 'db', 'journal'),
      ['MODIFIED db', ...Array.from({ length: 3 }, () => ['CREATED journal', 'DELETED journal']).flat()]);
    if (reportsEveryWrite) assert.ok(count(off, 'MODIFIED db') >= 6, about(off, 'db').join(', '));
  });

  it('delivers to each of two watchers of a tree what its own filters let through', async function() {
    for (const file of ['x.log', 'x.tmp']) await fsp.writeFile(at(file), file);
    const steps = Array.from({ length: 3 }, () => () => {
      append('x.log')();
      append('x.tmp')();
    });
    const { on, off } = await observe(steps,
      { on: { excludedPatterns: ['*.log'] }, off: { excludedPatterns: ['*.tmp'] } });
    assert.deepStrictEqual(about(on, 'x.log', 'x.tmp'), ['MODIFIED x.tmp']);
    assert.deepStrictEqual(about(off, 'x.tmp'), []);
    assert.ok(count(off, 'MODIFIED x.log') >= (reportsEveryWrite ? 3 : 1), about(off, 'x.log').join(', '));
  });

  it('folds no modification under a symlink across a change of the directory it leads to', async function(t) {
    // Elsewhere a symlink to a directory is not followed.
    if (process.platform !== 'linux') return t.skip();
    const outside = path.join(workDir, 'outside');
    await fsp.mkdir(path.join(outside, 'target'), { recursive: true });
    await fsp.writeFile(path.join(outside, 'target', 'f'), 'target');
    await fsp.mkdir(at('real'));
    await fsp.writeFile(at('real', 'f'), 'real');
    await fsp.symlink(path.join(outside, 'target'), at('outer'));
    await fsp.symlink('real', at('inner'));
    // A directory takes the place of the one a symlink leads to, the second time with the watcher's notice of it.
    const replace = target => async () => {
      await fsp.mkdir(path.join(outside, 'replacement'));
      await fsp.writeFile(path.join(outside, 'replacement', 'f'), 'replacement');
      await fsp.rename(target, path.join(outside, `replaced-${path.basename(target)}`));
      await fsp.rename(path.join(outside, 'replacement'), target);
    };
    const { on, off } = await observe([
      append('outer', 'f'), replace(path.join(outside, 'target')), append('outer', 'f'),
      append('inner', 'f'), replace(at('real')), () => sleep(500), append('inner', 'f')
    ]);
    for (const link of ['outer', 'inner']) {
      assert.strictEqual(count(on, `MODIFIED ${link}/f`), count(off, `MODIFIED ${link}/f`),
        `${about(on, link, 'real').join(', ')} / ${about(off, link, 'real').join(', ')}`);
    }
  });

  // Keeps the thread from taking anything meanwhile, as a busy application does.
  function blockThread(ms) {
    const until = Date.now() + ms;
    while (Date.now() < until) { /* blocks the thread */ }
  }

  // Whether the changes, made while the thread is busy, overflow a queue that 30 events fill: the first one is
  // delivered at once, and the others wait out debounceMS together.
  async function overflows(coalesceEvents, change) {
    const errors = [];
    const watcher = await nsfw(watched, () => {}, {
      debounceMS: 1000,
      maxQueuedEvents: 30,
      coalesceEvents,
      errorCallback: (error, details) => errors.push({ message: error.message, details })
    });
    try {
      await watcher.start();
      change();
      blockThread(1500);
      await sleep(1000);
      return errors;
    } finally {
      await watcher.stop().catch(() => {});
    }
  }

  it('does not count the modifications it drops towards maxQueuedEvents', async function() {
    const files = Array.from({ length: 10 }, (_, i) => `repeated-${i}`);
    for (const file of files) await fsp.writeFile(at(file), file);
    // Each file in turn, so that no system queue merges two writes in a row.
    const writeRepeatedly = () => {
      for (let round = 0; round < 30; round++) {
        for (const file of files) fs.appendFileSync(at(file), 'x');
      }
    };
    assert.deepStrictEqual(await overflows(true, writeRepeatedly), []);
    if (reportsEveryWrite) {
      assert.deepStrictEqual(await overflows(false, writeRepeatedly),
        [{ message: QUEUE_OVERFLOW, details: { reason: 'events-lost' } }]);
    }
  });

  it('still overflows maxQueuedEvents with changes at as many paths', async function() {
    const errors = await overflows(true, () => {
      for (let i = 0; i < 200; i++) fs.writeFileSync(at(`unique-${i}`), 'unique');
    });
    assert.deepStrictEqual(errors, [{ message: QUEUE_OVERFLOW, details: { reason: 'events-lost' } }]);
  });

  it('reports a modification after a pause that dropped the one it would have been folded into', async function() {
    const events = [];
    let primed;
    const primedBatch = new Promise(resolve => { primed = resolve; });
    const watcher = await nsfw(watched, batch => {
      events.push(...batch);
      if (batch.some(event => event.file === 'primer')) primed();
    }, { debounceMS: WINDOW_MS, coalesceEvents: true });
    try {
      await watcher.start();
      await fsp.writeFile(at('primer'), '');
      await primedBatch;
      append('a')();
      // Queued, waiting out debounceMS, when the pause drops it.
      await sleep(DEBOUNCE * 2);
      await watcher.pause();
      await watcher.resume();
      append('a')();
      await waitForEvent(events, event => describeEvent(event) === 'MODIFIED a', 'modification of a');
    } finally {
      await watcher.stop();
    }
  });

  describe('of a watched file', function() {
    it('is not asked of its native watcher', async function() {
      const options = [];
      class Recording extends nsfw._native {
        constructor(watchPath, callback, given) {
          super(watchPath, callback, given);
          options.push(given);
        }
      }
      for (const watchPath of [watched, at('a')]) {
        await nsfw(watchPath, () => {}, { coalesceEvents: true, nativeBinding: Recording });
      }
      assert.deepStrictEqual(options.map(given => given.coalesceEvents), [true, undefined]);
    });

    it('reports the same events with the option and without it', async function() {
      const reported = [[], []];
      const watchers = await Promise.all([true, false].map((coalesceEvents, i) => nsfw(at('a'),
        batch => reported[i].push(...batch.map(describeEvent)), { debounceMS: DEBOUNCE, coalesceEvents })));
      try {
        await Promise.all(watchers.map(watcher => watcher.start()));
        for (const step of [append('a'), append('a'), unlink('a'), write('a'), append('a'), write('tmp'),
          rename('tmp', 'a'), append('a'), unlink('a')]) {
          step();
          await sleep(DEBOUNCE * 2);
        }
        await sleep(DEBOUNCE * 3);
        await waitUntil(() => reported.every(events => events[events.length - 1] === 'DELETED a'),
          { message: () => JSON.stringify(reported) });
        assert.deepStrictEqual(reported[0], reported[1]);
      } finally {
        await Promise.all(watchers.map(watcher => watcher.stop()));
      }
    });
  });
});
