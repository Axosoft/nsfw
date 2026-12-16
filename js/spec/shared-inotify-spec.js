const { describe } = require('node:test');
const assert = require('assert');
const { once } = require('events');
const fs = require('fs');
const fsp = require('fs/promises');
const path = require('path');
const { Worker } = require('worker_threads');

const {
  DEBOUNCE, WORKDIR: workDir, after, afterEach, barrier, before, beforeEach, countInotifyWatches, it, mkdirp,
  readDescriptors, remove, waitForEvent, waitUntil, watchCountReaches
} = require('./common');

const nsfw = require('../dist');

const { CREATED, DELETED, RENAMED } = nsfw.actions;

// The watchers of a process share one inotify instance on Linux, which watches a directory once whichever of them
// watch it, see InotifyHub. Each one reports what a watcher alone in its instance would.
describe('Shared inotify watches', { skip: process.platform !== 'linux' }, function() {
  const DIRECTORIES = ['', 'lib', 'lib/c', 'src', 'src/a', 'src/a/b'];
  const BRANCH_DIRECTORIES = DIRECTORIES.filter(directory => directory.startsWith('src'));
  const root = path.join(workDir, 'tree');
  const branch = path.join(root, 'src');
  const inRoot = (...names) => path.join(root, ...names);

  const countInstances = () => readDescriptors(fd => fs.readlinkSync(`/proc/self/fd/${fd}`))
    .filter(target => target === 'anon_inode:inotify').length;

  const originalMode = process.env.NSFW_LINUX_SHARED_INOTIFY;
  before(() => { delete process.env.NSFW_LINUX_SHARED_INOTIFY; });
  after(() => {
    if (originalMode === undefined) delete process.env.NSFW_LINUX_SHARED_INOTIFY;
    else process.env.NSFW_LINUX_SHARED_INOTIFY = originalMode;
  });
  let started;

  beforeEach(async function() {
    await remove(workDir);
    await Promise.all(DIRECTORIES.map(directory => mkdirp(inRoot(directory))));
    started = [];
  });

  afterEach(async function() {
    await Promise.allSettled(started.map(({ watch }) => watch.stop()));
    try {
      // The last watcher of a directory releases its watch, and the last one of all, the instance.
      await watchCountReaches(0);
      assert.strictEqual(countInstances(), 0);
    } finally {
      await remove(workDir);
    }
  });

  // A started watcher of directory, with what it reported so far.
  async function watching(directory, options = {}) {
    const events = [];
    const errors = [];
    const watch = await nsfw(directory, batch => events.push(...batch),
      { debounceMS: DEBOUNCE, errorCallback: (error, details) => errors.push({ error, details }), ...options });
    const watcher = { watch, events, errors, directory };
    started.push(watcher);
    await watch.start();
    return watcher;
  }

  // The watcher of the tree and the one of its branch, started in either order: the first one adds the kernel's
  // watches of the directories they share.
  async function watchingBoth(branchFirst, treeOptions = {}, branchOptions = {}) {
    if (branchFirst) {
      const ofBranch = await watching(branch, branchOptions);
      return [await watching(root, treeOptions), ofBranch];
    }
    return [await watching(root, treeOptions), await watching(branch, branchOptions)];
  }
  const ORDERS = [['the tree first', false], ['the branch first', true]];

  const isCreation = (directory, file) => event =>
    event.action === CREATED && event.directory === directory && event.file === file;
  const isDeletion = (directory, file) => event =>
    event.action === DELETED && event.directory === directory && event.file === file;
  const isRename = (directory, oldFile, newDirectory, newFile) => event => event.action === RENAMED &&
    event.directory === directory && event.oldFile === oldFile && event.newDirectory === newDirectory &&
    event.newFile === newFile;

  // Events come in order, so once a watcher reports a file created later in its directory, it has reported all it
  // had to about file.
  async function reportsNothingOf(watcher, file) {
    await barrier(watcher.events, watcher.directory);
    assert.deepStrictEqual(watcher.events.filter(event => event.file === file), []);
  }

  // Creates a file in directory, which each of watchers reports and none of others does.
  let files = 0;
  async function createIn(directory, watchers, others = []) {
    const file = `created-${files++}.file`;
    await fsp.writeFile(path.join(directory, file), 'Created');
    await Promise.all(watchers.map(({ events }) =>
      waitForEvent(events, isCreation(directory, file), `creation of ${file} in ${directory}`)));
    for (const other of others) {
      await reportsNothingOf(other, file);
    }
  }

  const noErrors = (...watchers) => watchers.forEach(({ errors }) => assert.deepStrictEqual(errors, []));

  it('watches each directory once for the watchers of the same tree', async function() {
    // More than the watches a watcher that stops releases at a time.
    const many = Array.from({ length: 300 }, (_, index) => `many/sub-${index}`);
    await Promise.all(many.map(directory => mkdirp(inRoot(directory))));
    const directories = DIRECTORIES.length + 1 + many.length;

    const watchers = [];
    for (let count = 0; count < 4; count++) {
      watchers.push(await watching(root));
      assert.strictEqual(countInotifyWatches(), directories);
      assert.strictEqual(countInstances(), 1);
    }
    await createIn(inRoot('src/a/b'), watchers);
    await createIn(inRoot('many/sub-299'), watchers);

    // The one that added the kernel's watches goes first, then one in the middle.
    for (const index of [0, 1, 0]) {
      const [stopped] = watchers.splice(index, 1);
      await stopped.watch.stop();
      assert.strictEqual(countInotifyWatches(), directories);
      await createIn(inRoot('lib/c'), watchers);
      await createIn(inRoot('many/sub-0'), watchers);
    }
    noErrors(...watchers);
  });

  it('takes two eventfds for each watcher, and lets its reader sleep once woken', async function() {
    const kinds = () => readDescriptors(fd => fs.readlinkSync(`/proc/self/fd/${fd}`).replace(/:\[\d+\]$/, ''))
      .reduce((counts, kind) => counts.set(kind, (counts.get(kind) || 0) + 1), new Map());
    const before = kinds();
    const added = kind => (kinds().get(kind) || 0) - (before.get(kind) || 0);
    const [ofTree] = await watchingBoth(false, { respectGitignore: true });
    // The instance and the wakeup of the hub they share, and each watcher's readiness and the wakeup of its reader.
    assert.strictEqual(added('anon_inode:inotify'), 1);
    assert.strictEqual(added('anon_inode:[eventfd]'), 5);
    assert.strictEqual(added('pipe'), 0);

    // A reload wakes the reader. Without the wakeup, each one would wait for the reader's next check, once a second.
    const reloading = Date.now();
    for (let reload = 0; reload < 5; reload++) await ofTree.watch.reloadGitignore();
    assert.ok(Date.now() - reloading < 2000, `5 reloads took ${Date.now() - reloading} ms`);
    // The reader takes the wakeup instead of polling it again and again.
    const used = process.cpuUsage();
    await new Promise(resolve => setTimeout(resolve, 1000));
    const { user, system } = process.cpuUsage(used);
    assert.ok(user + system < 500000, `${(user + system) / 1000} ms of CPU in an idle second`);
  });

  it('adds IN_MOVE_SELF to a descendant when another subscription makes it a root', async function() {
    const rootMoveWatches = () => readDescriptors(fd => fs.readFileSync(`/proc/self/fdinfo/${fd}`, 'utf8'))
      .flatMap(info => [...info.matchAll(/^inotify wd:.*? mask:([\da-f]+)/gm)])
      .filter(match => (parseInt(match[1], 16) & 0x800) !== 0).length;
    await watching(root);
    assert.strictEqual(rootMoveWatches(), 1);
    await watching(branch);
    assert.strictEqual(rootMoveWatches(), 2);
    assert.strictEqual(countInotifyWatches(), DIRECTORIES.length);
  });

  for (const [order, branchFirst] of ORDERS) {
    describe(`with a watcher of a tree and one of a branch of it, ${order}`, function() {
      it('watches the branch once', async function() {
        const [ofTree, ofBranch] = await watchingBoth(branchFirst);
        assert.strictEqual(countInotifyWatches(), DIRECTORIES.length);
        assert.strictEqual(countInstances(), 1);

        await createIn(inRoot('src/a'), [ofTree, ofBranch]);
        await createIn(branch, [ofTree, ofBranch]);
        await createIn(inRoot('lib'), [ofTree], [ofBranch]);
        await createIn(root, [ofTree], [ofBranch]);
        noErrors(ofTree, ofBranch);
      });

      it('keeps the branch watched when the watcher of the tree stops', async function() {
        const [ofTree, ofBranch] = await watchingBoth(branchFirst);
        await ofTree.watch.stop();
        await watchCountReaches(BRANCH_DIRECTORIES.length);
        assert.strictEqual(countInstances(), 1);

        await createIn(inRoot('src/a/b'), [ofBranch]);
        await createIn(branch, [ofBranch]);
        noErrors(ofTree, ofBranch);
      });

      it('keeps the tree watched when the watcher of the branch stops', async function() {
        const [ofTree, ofBranch] = await watchingBoth(branchFirst);
        await ofBranch.watch.stop();
        assert.strictEqual(countInotifyWatches(), DIRECTORIES.length);

        await createIn(inRoot('src/a/b'), [ofTree]);
        await createIn(inRoot('lib/c'), [ofTree]);
        noErrors(ofTree, ofBranch);
      });

      it('watches the branch for its watcher when the one of the tree excludes it', async function() {
        const [ofTree, ofBranch] = await watchingBoth(branchFirst, { excludedPatterns: ['/src'] });
        assert.strictEqual(countInotifyWatches(), DIRECTORIES.length);

        await createIn(inRoot('src/a'), [ofBranch], [ofTree]);
        await createIn(inRoot('lib'), [ofTree], [ofBranch]);
        await ofBranch.watch.stop();
        await watchCountReaches(DIRECTORIES.length - BRANCH_DIRECTORIES.length);
        await createIn(inRoot('lib/c'), [ofTree]);
        noErrors(ofTree, ofBranch);
      });

      it('tells the move of the branch to its watcher as the end of its root, and to the other as a rename',
        async function() {
          const [ofTree, ofBranch] = await watchingBoth(branchFirst);
          await fsp.rename(branch, inRoot('moved'));
          await waitUntil(() => ofBranch.errors.length > 0, { message: 'No error for the root that moved' });
          assert.deepStrictEqual(ofBranch.errors.map(({ details }) => details), [{ reason: 'root-changed' }]);
          await assert.rejects(ofBranch.watch.stop(), /not running/);
          await waitForEvent(ofTree.events, isRename(root, 'src', root, 'moved'), 'rename of src');
          await watchCountReaches(DIRECTORIES.length);

          // The kernel's watch of the directory still tells when it moves, which only its root's watcher asked for.
          await fsp.rename(inRoot('moved'), inRoot('moved-again'));
          await waitForEvent(ofTree.events, isRename(root, 'moved', root, 'moved-again'), 'rename of moved');
          await createIn(inRoot('moved-again/a'), [ofTree]);
          noErrors(ofTree);
          assert.strictEqual(countInotifyWatches(), DIRECTORIES.length);
        });

      it('watches the directory that replaces the branch for both again', async function() {
        const [ofTree, ofBranch] = await watchingBoth(branchFirst);
        await remove(branch);
        await waitUntil(() => ofBranch.errors.length > 0, { message: 'No error for the root that is gone' });
        assert.deepStrictEqual(ofBranch.errors.map(({ details }) => details), [{ reason: 'root-changed' }]);
        await waitForEvent(ofTree.events, isDeletion(root, 'src'), 'deletion of src');
        await watchCountReaches(DIRECTORIES.length - BRANCH_DIRECTORIES.length);

        await mkdirp(inRoot('src/a'));
        await waitForEvent(ofTree.events, isCreation(inRoot('src'), 'a'), 'creation of src/a');
        const ofNewBranch = await watching(branch);
        assert.strictEqual(countInotifyWatches(), DIRECTORIES.length - 1);
        await createIn(inRoot('src/a'), [ofTree, ofNewBranch]);
        noErrors(ofTree, ofNewBranch);
      });

      it('tells each one what it sees of a directory that moves into the branch, and out of it', async function() {
        const [ofTree, ofBranch] = await watchingBoth(branchFirst);
        await fsp.rename(inRoot('lib/c'), inRoot('src/c'));
        await waitForEvent(ofTree.events, isRename(inRoot('lib'), 'c', branch, 'c'), 'rename of lib/c');
        await waitForEvent(ofBranch.events, isCreation(branch, 'c'), 'creation of src/c');
        await createIn(inRoot('src/c'), [ofTree, ofBranch]);
        assert.strictEqual(countInotifyWatches(), DIRECTORIES.length);

        await fsp.rename(inRoot('src/a'), inRoot('lib/a'));
        await waitForEvent(ofTree.events, isRename(branch, 'a', inRoot('lib'), 'a'), 'rename of src/a');
        await waitForEvent(ofBranch.events, isDeletion(branch, 'a'), 'deletion of src/a');
        await createIn(inRoot('lib/a/b'), [ofTree], [ofBranch]);
        await createIn(inRoot('src/c'), [ofTree, ofBranch]);
        assert.strictEqual(countInotifyWatches(), DIRECTORIES.length);
        noErrors(ofTree, ofBranch);
      });

      it('tells both that a directory of the branch is gone, and watches the one that takes its place',
        async function() {
          const [ofTree, ofBranch] = await watchingBoth(branchFirst);
          await remove(inRoot('src/a'));
          for (const { events } of [ofTree, ofBranch]) {
            await waitForEvent(events, isDeletion(branch, 'a'), 'deletion of src/a');
          }
          await watchCountReaches(DIRECTORIES.length - 2);

          await mkdirp(inRoot('src/a/b'));
          for (const { events } of [ofTree, ofBranch]) {
            await waitForEvent(events, isCreation(branch, 'a'), 'creation of src/a');
          }
          await watchCountReaches(DIRECTORIES.length);
          await createIn(inRoot('src/a/b'), [ofTree, ofBranch]);
          noErrors(ofTree, ofBranch);
        });
    });
  }

  describe('with watchers of the same tree that filter it differently', function() {
    it('tells each one what its patterns let through, also once they change', async function() {
      const filtered = await watching(root, { excludedPatterns: ['/lib'] });
      const whole = await watching(root);
      assert.strictEqual(countInotifyWatches(), DIRECTORIES.length);
      await createIn(inRoot('lib/c'), [whole], [filtered]);
      await createIn(inRoot('src/a'), [whole, filtered]);

      await filtered.watch.updateExcludedPatterns([]);
      await createIn(inRoot('lib/c'), [whole, filtered]);
      assert.strictEqual(countInotifyWatches(), DIRECTORIES.length);

      // What neither watches is released.
      await filtered.watch.updateExcludedPatterns(['/lib']);
      await whole.watch.updateExcludedPatterns(['c/', '/src/a']);
      await watchCountReaches(DIRECTORIES.length - 1);
      await createIn(inRoot('lib'), [whole], [filtered]);
      await createIn(inRoot('src/a'), [filtered], [whole]);
      await createIn(branch, [whole, filtered]);
      noErrors(whole, filtered);
    });

    it('tells each one what its excluded paths let through, also once they change', async function() {
      const filtered = await watching(root, { excludedPaths: [inRoot('src/a')] });
      const whole = await watching(root);
      assert.strictEqual(countInotifyWatches(), DIRECTORIES.length);
      await createIn(inRoot('src/a/b'), [whole], [filtered]);

      await filtered.watch.updateExcludedPaths([inRoot('lib')]);
      await createIn(inRoot('src/a/b'), [whole, filtered]);
      await createIn(inRoot('lib/c'), [whole], [filtered]);
      await whole.watch.updateExcludedPaths([inRoot('lib')]);
      await watchCountReaches(DIRECTORIES.length - 2);
      await createIn(branch, [whole, filtered]);
      noErrors(whole, filtered);
    });

    it('tells each one what its ignore files let through, also once they are read again', async function() {
      await fsp.mkdir(inRoot('.git'));
      await fsp.writeFile(inRoot('.gitignore'), 'lib/\n');
      const whole = await watching(root);
      const directories = countInotifyWatches();
      const filtered = await watching(root,
        { respectGitignore: true, gitignoreConfig: { infoExcludePath: null, excludesFilePath: null } });
      assert.strictEqual(countInotifyWatches(), directories);
      await createIn(inRoot('lib/c'), [whole], [filtered]);

      await fsp.writeFile(inRoot('.gitignore'), '');
      await filtered.watch.reloadGitignore();
      // The directory is watched again once the ignore files stayed unchanged for a moment.
      await waitUntil(async () => {
        const file = `included-${files++}.file`;
        await fsp.writeFile(inRoot('lib/c', file), 'Included');
        return filtered.events.some(isCreation(inRoot('lib/c'), file)) ||
          filtered.events.some(event => event.directory === inRoot('lib/c'));
      }, { interval: 100, message: 'Never watched what is no longer ignored' });
      await createIn(inRoot('lib/c'), [whole, filtered]);
      assert.strictEqual(countInotifyWatches(), directories);
      noErrors(whole, filtered);
    });
  });

  for (const [order, linkFirst] of [['its path first', false], ['the symlink first', true]]) {
    it(`watches once a directory one watcher reaches by a symlink and another by its path, ${order}`, async function() {
      const outside = path.join(workDir, 'outside');
      await mkdirp(path.join(outside, 'deeper'));
      await fsp.symlink(outside, inRoot('link'));
      const start = [() => watching(outside), () => watching(root)];
      const [first, second] = linkFirst ? start.reverse() : start;
      const watchers = [await first(), await second()];
      const [byPath, byLink] = linkFirst ? watchers.reverse() : watchers;
      assert.strictEqual(countInotifyWatches(), DIRECTORIES.length + 2);

      const file = 'aliased.file';
      await fsp.writeFile(path.join(outside, 'deeper', file), 'Created');
      await waitForEvent(byPath.events, isCreation(path.join(outside, 'deeper'), file), 'creation at its path');
      await waitForEvent(byLink.events, isCreation(inRoot('link/deeper'), file), 'creation at the symlink');

      await byLink.watch.stop();
      await watchCountReaches(2);
      await createIn(path.join(outside, 'deeper'), [byPath]);
      noErrors(byPath, byLink);
    });
  }

  it('watches a directory again right after its last watcher stopped, with changes coming', async function() {
    // Keeps the instance, which still has to tell that it dropped the watches of the one that stopped.
    const other = await watching(inRoot('lib'));
    let ofBranch = await watching(branch);
    let writing = true;
    const writes = (async () => {
      for (let count = 0; writing; count++) {
        await fsp.writeFile(inRoot('src/a', `traffic-${count % 50}.file`), 'Traffic');
      }
    })();
    try {
      for (let run = 0; run < 20; run++) {
        await ofBranch.watch.stop();
        ofBranch = await watching(branch);
        await createIn(inRoot('src/a/b'), [ofBranch]);
        noErrors(ofBranch);
      }
    } finally {
      writing = false;
      await writes;
    }
    await createIn(inRoot('lib/c'), [other]);
    assert.strictEqual(countInotifyWatches(), 2 + BRANCH_DIRECTORIES.length);
    noErrors(other);
  });

  it('stops a watcher while another one reports a burst of changes', async function() {
    const ofTree = await watching(root);
    const reported = new Set();
    let read = 0;
    for (let run = 0; run < 10; run++) {
      const ofBranch = await watching(branch);
      const burst = Array.from({ length: 200 }, (_, index) => `burst-${run}-${index}.file`);
      await Promise.all([
        ofBranch.watch.stop(), ...burst.map(file => fsp.writeFile(inRoot('src/a', file), 'Burst'))
      ]);
      await waitUntil(() => {
        for (; read < ofTree.events.length; read++) {
          if (ofTree.events[read].action === CREATED) reported.add(ofTree.events[read].file);
        }
        return burst.every(file => reported.has(file));
      }, { message: `The watcher left lost changes of run ${run}` });
      noErrors(ofTree, ofBranch);
    }
    assert.strictEqual(countInotifyWatches(), DIRECTORIES.length);
  });

  describe('with a watcher in a worker thread', function() {
    // Watches directory in a worker, and tells what it creates there.
    function watchingInWorker(directory) {
      const worker = new Worker(`
        const { parentPort, workerData } = require('worker_threads');
        const nsfw = require(workerData.modulePath);
        (async () => {
          const watch = await nsfw(workerData.directory, events => {
            for (const event of events) {
              if (event.action === nsfw.actions.CREATED) parentPort.postMessage(event.file);
            }
          }, { debounceMS: workerData.debounceMS });
          await watch.start();
          parentPort.postMessage('');
          parentPort.on('message', () => watch.stop().then(() => process.exit(0)));
        })();
      `, { eval: true, workerData: { modulePath: require.resolve('../dist'), directory, debounceMS: DEBOUNCE } });
      const created = [];
      worker.on('message', file => created.push(file));
      return { worker, created };
    }
    const untilStarted = ({ created }) => waitUntil(() => created.length > 0, { message: 'The worker never started' });

    for (const [order, workerFirst] of [['worker first', true], ['main thread first', false]]) {
      it(`shares the watches of the main thread's, ${order}, and leaves them when it is terminated`, async function() {
        let inWorker;
        let ofMain;
        try {
          if (workerFirst) {
            inWorker = watchingInWorker(root);
            await untilStarted(inWorker);
            ofMain = await watching(branch);
          } else {
            ofMain = await watching(branch);
            inWorker = watchingInWorker(root);
            await untilStarted(inWorker);
          }
          assert.strictEqual(countInotifyWatches(), DIRECTORIES.length);
          assert.strictEqual(countInstances(), 1);

          const file = 'shared.file';
          await fsp.writeFile(inRoot('src/a', file), 'Created');
          await waitForEvent(ofMain.events, isCreation(inRoot('src/a'), file), `creation of ${file}`);
          await waitUntil(() => inWorker.created.includes(file), { message: 'Nothing reported in the worker' });

          // With its watcher running.
          await inWorker.worker.terminate();
          await watchCountReaches(BRANCH_DIRECTORIES.length);
          await createIn(inRoot('src/a/b'), [ofMain]);
          await createIn(branch, [ofMain]);
          noErrors(ofMain);
        } finally {
          await inWorker?.worker.terminate();
        }
      });
    }

    it('keeps watching for the worker when the watcher of the main thread stops', async function() {
      const ofMain = await watching(root);
      const inWorker = watchingInWorker(branch);
      try {
        await untilStarted(inWorker);
        await ofMain.watch.stop();
        await watchCountReaches(BRANCH_DIRECTORIES.length);

        const file = 'kept.file';
        await fsp.writeFile(inRoot('src/a', file), 'Created');
        await waitUntil(() => inWorker.created.includes(file), { message: 'Nothing reported in the worker' });
        const exited = once(inWorker.worker, 'exit');
        inWorker.worker.postMessage('stop');
        assert.deepStrictEqual(await exited, [0]);
      } finally {
        await inWorker.worker.terminate();
      }
    });
  });

  describe('with NSFW_LINUX_SHARED_INOTIFY=0', function() {
    afterEach(function() {
      delete process.env.NSFW_LINUX_SHARED_INOTIFY;
    });

    for (const file of [false, true]) {
      it(`captures private mode at the call that creates a ${file ? 'file' : 'directory'} watcher`, async function() {
        const target = file ? inRoot('entry') : root;
        if (file) await fsp.writeFile(target, '');
        await watching(root);
        process.env.NSFW_LINUX_SHARED_INOTIFY = '0';
        const first = watching(target);
        delete process.env.NSFW_LINUX_SHARED_INOTIFY;
        const [privateWatcher] = await Promise.all([first, watching(target)]);
        assert.strictEqual(countInstances(), 2);
        await privateWatcher.watch.stop();
        assert.strictEqual(countInstances(), 1);
      });
    }

    it('gives each watcher created meanwhile an instance of its own', async function() {
      process.env.NSFW_LINUX_SHARED_INOTIFY = '0';
      const alone = [await watching(root), await watching(root)];
      assert.strictEqual(countInotifyWatches(), 2 * DIRECTORIES.length);
      assert.strictEqual(countInstances(), 2);
      await createIn(inRoot('src/a'), alone);

      // Read when a watcher is created: the next ones share an instance again.
      delete process.env.NSFW_LINUX_SHARED_INOTIFY;
      const sharing = [await watching(root), await watching(branch)];
      assert.strictEqual(countInotifyWatches(), 3 * DIRECTORIES.length);
      assert.strictEqual(countInstances(), 3);
      await createIn(inRoot('src/a'), [...alone, ...sharing]);

      await alone[0].watch.stop();
      await watchCountReaches(2 * DIRECTORIES.length);
      assert.strictEqual(countInstances(), 2);
      await createIn(inRoot('src/a/b'), [alone[1], ...sharing]);
      noErrors(...alone, ...sharing);
    });
  });

  describe('sharedInotify option', function() {
    afterEach(function() {
      delete process.env.NSFW_LINUX_SHARED_INOTIFY;
    });

    for (const file of [false, true]) {
      const kind = file ? 'file' : 'directory';

      it(`shares the instance of a ${kind} watcher with sharedInotify: true even under NSFW_LINUX_SHARED_INOTIFY=0`,
        async function() {
          const target = file ? inRoot('entry') : root;
          if (file) await fsp.writeFile(target, '');
          const first = await watching(root);
          process.env.NSFW_LINUX_SHARED_INOTIFY = '0';
          const second = await watching(target, { sharedInotify: true });
          assert.strictEqual(countInstances(), 1);
          await second.watch.stop();
          await first.watch.stop();
        });

      it(`isolates a ${kind} watcher with sharedInotify: false even without NSFW_LINUX_SHARED_INOTIFY=0`,
        async function() {
          const target = file ? inRoot('entry') : root;
          if (file) await fsp.writeFile(target, '');
          const first = await watching(root);
          const second = await watching(target, { sharedInotify: false });
          assert.strictEqual(countInstances(), 2);
          await second.watch.stop();
          await first.watch.stop();
        });
    }

    it('rejects a sharedInotify that is not a boolean', async function() {
      for (const target of [root, inRoot('entry')]) {
        if (target.endsWith('entry')) await fsp.writeFile(target, '');
        for (const sharedInotify of [1, 'true', null]) {
          await assert.rejects(() => nsfw(target, () => {}, { sharedInotify }),
            /^TypeError: sharedInotify must be a boolean/, String(sharedInotify));
        }
      }
    });
  });
});
