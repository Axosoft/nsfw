const { describe } = require('node:test');
const assert = require('assert');
const fs = require('fs');
const fsp = require('fs/promises');
const path = require('path');

const {
  DEBOUNCE, QUEUE_OVERFLOW, WORKDIR: workDir, afterEach, barrier, beforeEach, blockThread, it, sleep, waitForEvent,
  waitUntil
} = require('./common');

const nsfw = require('../dist');

const { CREATED, MODIFIED, RENAMED } = nsfw.actions;
const ACTIONS = ['CREATED', 'DELETED', 'MODIFIED', 'RENAMED'];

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

  // FSEvents can assign IDs to fixture writes after a watcher has started. A marker outside the measured
  // directory puts those writes before its stream starts, including when its queue has a small capacity.
  async function flushFixture() {
    if (process.platform !== 'darwin') return;
    const events = [];
    const setup = await nsfw(workDir, batch => events.push(...batch), { debounceMS: DEBOUNCE });
    await setup.start();
    try {
      await barrier(events, await fsp.realpath(workDir));
    } finally {
      await setup.stop();
    }
  }

  // Both watchers must deliver the primer before the measured writes. The coalescing watcher must then deliver
  // those writes in one native batch. Some cases also need an entry's creation observed before the first write.
  async function observe(steps, { on = {}, off = {}, setup } = {}) {
    await flushFixture();
    const isMarker = (event, name) => event.file === name && event.directory === watched;
    const watchers = [];
    try {
      for (const options of [{ ...on, coalesceEvents: true }, off]) {
        const batches = [];
        const errors = [];
        const watcher = await nsfw(watched, batch => batches.push(batch),
          { debounceMS: WINDOW_MS, errorCallback: error => errors.push(error), ...options });
        watchers.push({ watcher, batches, errors });
      }
      const instances = watchers.map(({ watcher }) => watcher);
      await Promise.all(instances.map(watcher => watcher.start()));
      if (setup) {
        const created = await setup();
        for (const { batches } of watchers) {
          await waitUntil(() => batches.flat().some(e => e.action === CREATED && e.file === created),
            { message: `Missing setup creation of ${created}` });
        }
      }
      async function mark(name) {
        await fsp.writeFile(at(name), '');
        await Promise.all(watchers.map(async ({ batches, errors }) => {
          await waitUntil(() => errors.length || batches.some(batch => batch.some(e => isMarker(e, name))),
            { timeout: WINDOW_MS * 5, message: `Missing ${name} marker` });
          assert.deepStrictEqual(errors, []);
        }));
      }
      await mark('primer');
      const starts = watchers.map(({ batches }) => batches.length);
      for (const step of steps) {
        await step(instances);
        await sleep(STEP_MS);
      }
      await mark('end');
      assert.strictEqual(watchers[0].batches.length - starts[0], 1, 'Expected one native batch after the primer');
      const [enabled, disabled] = watchers.map(({ batches }, i) =>
        batches.slice(starts[i]).flat().filter(event => !isMarker(event, 'primer') && !isMarker(event, 'end')));
      return { on: enabled, off: disabled };
    } finally {
      await Promise.all(watchers.map(({ watcher }) => watcher.stop().catch(() => {})));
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
    const name = 'recreated';
    const { on } = await observe([append(name), unlink(name), write(name), append(name)], {
      setup: async () => { await fsp.writeFile(at(name), ''); return name; }
    });
    assert.deepStrictEqual(about(on, name), ['MODIFIED recreated', 'DELETED recreated', 'CREATED recreated']);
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

  for (const method of ['updateExcludedPatterns', 'updateExcludedPaths', 'reloadGitignore', '.gitignore']) {
    it(`starts a new match when ${method} makes a replaced file visible again`, async function(t) {
      // Linux restores the watches on an included subtree. These updates also drain earlier kernel events.
      if (process.platform !== 'linux') return t.skip();
      const options = { respectGitignore: method === 'reloadGitignore' || method === '.gitignore' };
      if (options.respectGitignore) {
        await fsp.mkdir(at('.git'));
        await fsp.writeFile(at('.gitignore'), '');
      }
      const update = exclude => async watchers => {
        if (options.respectGitignore) {
          // A file rule takes effect on the next event without waiting for a subtree to be watched again.
          await fsp.writeFile(at('.gitignore'), exclude ? 'd/f\n' : '');
          if (method === 'reloadGitignore') await Promise.all(watchers.map(watcher => watcher.reloadGitignore()));
        } else {
          const rule = method === 'updateExcludedPaths' ? at('d') : 'd/';
          await Promise.all(watchers.map(watcher => watcher[method](exclude ? [rule] : [])));
        }
      };
      const { on, off } = await observe([
        append('d', 'f'), update(true), unlink('d', 'f'), write('d', 'f'), update(false),
        append('d', 'f'), append('d', 'f')
      ], { on: options, off: options });
      assert.deepStrictEqual(about(off, 'd/f'), Array(3).fill('MODIFIED d/f'));
      assert.deepStrictEqual(about(on, 'd/f'), Array(2).fill('MODIFIED d/f'));
    });
  }

  it('preserves a file symlink notification when a rename replaces its target', async function(t) {
    if (process.platform !== 'linux') return t.skip();
    await fsp.symlink('a', at('alias'));
    const { on, off } = await observe([append('a'), rename('renamed-in', 'a'), append('a'), append('a')]);
    assert.deepStrictEqual(about(off, 'alias'), Array(4).fill('MODIFIED alias'));
    assert.deepStrictEqual(about(on, 'alias'), Array(2).fill('MODIFIED alias'));
    assert.deepStrictEqual(about(on, 'alias', 'renamed-in'),
      ['MODIFIED alias', 'RENAMED renamed-in -> a', 'MODIFIED alias']);
  });

  it('invalidates children when a directory symlink is removed and recreated', async function(t) {
    if (process.platform !== 'linux') return t.skip();
    const target = path.join(workDir, 'outside');
    await fsp.mkdir(target);
    await fsp.writeFile(path.join(target, 'f'), '');
    await fsp.symlink(target, at('link'));
    const { on, off } = await observe([
      append('link', 'f'), unlink('link'), () => fsp.symlink(target, at('link')), append('link', 'f')
    ]);
    const expected = ['MODIFIED link/f', 'DELETED link', 'CREATED link', 'MODIFIED link/f'];
    assert.deepStrictEqual(about(off, 'link'), expected);
    assert.deepStrictEqual(about(on, 'link'), expected);
  });

  it('reports both writes through a directory symlink whose target was replaced while excluded', async function(t) {
    if (process.platform !== 'linux') return t.skip();
    const target = path.join(workDir, 'target');
    const replacement = path.join(workDir, 'replacement');
    for (const directory of [target, replacement]) {
      await fsp.mkdir(directory);
      await fsp.writeFile(path.join(directory, 'f'), '');
    }
    await fsp.symlink(target, at('link'));
    // Re-inclusion scans the link again, so both kernel streams actually observe the new directory's file.
    const setExcluded = paths => watchers => Promise.all(watchers.map(w => w.updateExcludedPaths(paths)));
    const { on, off } = await observe([
      append('link', 'f'), setExcluded([at('link')]), () => fsp.rename(target, path.join(workDir, 'old')),
      () => fsp.rename(replacement, target), setExcluded([]), append('link', 'f')
    ]);
    assert.deepStrictEqual(about(off, 'link/f'), ['MODIFIED link/f', 'MODIFIED link/f']);
    assert.deepStrictEqual(about(on, 'link/f'), ['MODIFIED link/f', 'MODIFIED link/f']);
  });

  it('keeps both reported paths when a directory symlink is redirected outside the watched tree', async function(t) {
    if (process.platform !== 'linux') return t.skip();
    const first = path.join(workDir, 'first');
    const route = path.join(workDir, 'route');
    const redirect = path.join(workDir, 'redirect');
    await fsp.mkdir(first);
    await fsp.writeFile(path.join(first, 'f'), '');
    await fsp.symlink(first, route);
    await fsp.symlink(route, at('link'));
    // d/f is already watched by its physical path. No event about the external redirect reaches either watcher.
    await fsp.symlink(at('d'), redirect);
    const { on, off } = await observe([append('link', 'f'), () => fsp.rename(redirect, route), append('link', 'f')]);
    const expected = ['MODIFIED link/f', 'MODIFIED d/f'];
    assert.deepStrictEqual(about(off, 'link', 'd'), expected);
    assert.deepStrictEqual(about(on, 'link', 'd'), expected);
  });

  async function overflows(coalesceEvents, change, expectOverflow) {
    await flushFixture();
    const events = [];
    const errors = [];
    const watcher = await nsfw(watched, batch => events.push(...batch), {
      debounceMS: WINDOW_MS,
      // Enough for the active paths and both markers, below the number of uncoalesced writes.
      maxQueuedEvents: 96,
      coalesceEvents,
      errorCallback: (error, details) => errors.push({ message: error.message, details })
    });
    try {
      await watcher.start();
      await barrier(events, watched);
      change();
      fs.writeFileSync(at('burst-end'), '');
      blockThread(1000);
      await waitUntil(() => errors.length || events.some(e => e.file === 'burst-end'),
        { message: 'Neither a completed burst nor an overflow was delivered' });
      assert.deepStrictEqual(errors, expectOverflow ?
        [{ message: QUEUE_OVERFLOW, details: { reason: 'events-lost', lossSource: 'delivery-queue' } }] : []);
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
    await overflows(true, writeRepeatedly, false);
    if (reportsEveryWrite) {
      await overflows(false, writeRepeatedly, true);
    }
  });

  it('still overflows maxQueuedEvents with changes at as many paths', async function() {
    await overflows(true, () => {
      for (let i = 0; i < 200; i++) fs.writeFileSync(at(`unique-${i}`), 'unique');
    }, true);
  });

  it('reports a modification after a pause that dropped the one it would have been folded into', async function() {
    const events = [];
    await flushFixture();
    const watcher = await nsfw(watched, batch => events.push(...batch),
      { debounceMS: WINDOW_MS, coalesceEvents: true });
    try {
      await watcher.start();
      await barrier(events, watched);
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

    it('reports each file lifecycle transition with the option on and off', async function() {
      await flushFixture();
      const reported = [[], []];
      const watchers = await Promise.all([true, false].map((coalesceEvents, i) => nsfw(at('a'),
        batch => reported[i].push(...batch.map(describeEvent)), { debounceMS: DEBOUNCE, coalesceEvents })));
      try {
        await Promise.all(watchers.map(watcher => watcher.start()));
        const observeFileChange = async (step, expected) => {
          const cursors = reported.map(events => events.length);
          step();
          await waitUntil(() => reported.every((events, i) => events.slice(cursors[i]).includes(expected)),
            { message: () => `Missing ${expected}: ${JSON.stringify(reported)}` });
        };
        await observeFileChange(append('a'), 'MODIFIED a');
        await observeFileChange(unlink('a'), 'DELETED a');
        await observeFileChange(write('a'), 'CREATED a');
        await observeFileChange(append('a'), 'MODIFIED a');
        write('tmp')();
        await observeFileChange(rename('tmp', 'a'), 'MODIFIED a');
        await observeFileChange(unlink('a'), 'DELETED a');
      } finally {
        await Promise.all(watchers.map(watcher => watcher.stop()));
      }
    });
  });
});
