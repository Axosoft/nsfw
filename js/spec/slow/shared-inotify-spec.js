const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const { describe } = require('node:test');
const nsfw = require('../../dist');
const {
  after, afterEach, barrier, before, countInotifyWatches, it, maxQueuedEventsOrSkip, mkdirp, waitForEvent, waitUntil
} = require('../common');
const fixture = require('./fixture');

describe('Shared inotify queues', { skip: process.platform !== 'linux' }, function() {
  const { watchedPath, outsidePath, markerSignal, touch, untilLoopWaits } = fixture();
  const watches = [];
  const originalMode = process.env.NSFW_LINUX_SHARED_INOTIFY;
  before(() => { delete process.env.NSFW_LINUX_SHARED_INOTIFY; });
  after(() => {
    if (originalMode === undefined) delete process.env.NSFW_LINUX_SHARED_INOTIFY;
    else process.env.NSFW_LINUX_SHARED_INOTIFY = originalMode;
  });

  async function start(directory, options = {}) {
    const events = [];
    const errors = [];
    const watch = await nsfw(directory, batch => events.push(...batch), {
      ...options, debounceMS: 5,
      errorCallback: (error, details) => errors.push([error.message, details.reason, details.lossSource])
    });
    watches.push(watch);
    await watch.start();
    return { watch, events, errors };
  }

  afterEach(async function() {
    await Promise.allSettled(watches.splice(0).map(watch => watch.stop()));
  });

  function createAndRemove(count, directory = watchedPath, name = 'transient') {
    const file = path.join(directory, name);
    for (let i = 0; i < count; ++i) {
      fs.closeSync(fs.openSync(file, 'w'));
      fs.unlinkSync(file);
    }
  }

  it('reports a kernel overflow to both current subscribers and admits a new watcher', async function(t) {
    const limit = maxQueuedEventsOrSkip(t);
    if (!limit) return;
    const active = await start(watchedPath);
    const quiet = await start(outsidePath);
    const held = path.join(watchedPath, 'nsfw-test-inotify-hub-held');
    const release = path.join(watchedPath, 'nsfw-test-release-inotify-hub');
    try {
      touch('nsfw-test-hold-inotify-hub');
      await waitUntil(() => fs.existsSync(held), { message: 'The hub never stopped reading' });
      createAndRemove(Math.ceil(limit / 2) + 1);
      fs.writeFileSync(release, '', { flag: 'wx' });
      const late = await start(outsidePath);
      await waitUntil(() => active.errors.length && quiet.errors.length, { message: 'Missing overflow callback' });
      const lost = [['Inotify event queue overflowed, events were lost', 'events-lost', 'shared-inotify-queue']];
      assert.deepEqual(active.errors, lost);
      assert.deepEqual(quiet.errors, lost);
      await barrier(late.events, outsidePath);
      assert.deepEqual(late.errors, []);
    } finally {
      if (!fs.existsSync(release)) fs.writeFileSync(release, '', { flag: 'wx' });
      await Promise.allSettled(watches.splice(0).map(watch => watch.stop()));
      for (const file of [release, held]) fs.rmSync(file, { force: true });
    }
  });

  it('reports a kernel overflow of a private instance with its own loss source', async function(t) {
    const limit = maxQueuedEventsOrSkip(t);
    if (!limit) return;
    process.env.NSFW_LINUX_SHARED_INOTIFY = '0';
    const held = path.join(watchedPath, 'nsfw-test-inotify-hub-held');
    const release = path.join(watchedPath, 'nsfw-test-release-inotify-hub');
    try {
      const solo = await start(watchedPath);
      touch('nsfw-test-hold-inotify-hub');
      await waitUntil(() => fs.existsSync(held), { message: 'The hub never stopped reading' });
      createAndRemove(Math.ceil(limit / 2) + 1);
      fs.writeFileSync(release, '', { flag: 'wx' });
      await waitUntil(() => solo.errors.length > 0, { message: 'Missing overflow callback' });
      assert.deepEqual(solo.errors,
        [['Inotify event queue overflowed, events were lost', 'events-lost', 'private-inotify-queue']]);
    } finally {
      if (!fs.existsSync(release)) fs.writeFileSync(release, '', { flag: 'wx' });
      await Promise.allSettled(watches.splice(0).map(watch => watch.stop()));
      for (const file of [release, held]) fs.rmSync(file, { force: true });
      delete process.env.NSFW_LINUX_SHARED_INOTIFY;
    }
  });

  async function overflowAtAdmission(t, phase) {
    const limit = maxQueuedEventsOrSkip(t);
    if (!limit) return;
    const peer = await start(watchedPath);
    const before = countInotifyWatches();
    const disjoint = path.join(outsidePath, `nsfw-test-pause-${phase}`);
    await mkdirp(disjoint);
    const starting = start(disjoint);
    try {
      await waitUntil(() => fs.existsSync(`${disjoint}.waiting`), { message: 'No pending registration' });
      assert.equal(countInotifyWatches(), before + (phase === 'after-add' ? 1 : 0));
      createAndRemove(Math.ceil(limit / 2) + 1);
      createAndRemove(1, disjoint, 'transient-at-overflow');
    } finally {
      fs.writeFileSync(`${disjoint}.release`, '', { flag: 'wx' });
    }
    const late = await starting;
    const lost = [['Inotify event queue overflowed, events were lost', 'events-lost', 'shared-inotify-queue']];
    await waitUntil(() => peer.errors.length > 0);
    assert.deepEqual(peer.errors, lost);
    if (phase === 'before-add') {
      await barrier(late.events, disjoint);
      assert.deepEqual(late.errors, []);
    } else {
      await waitUntil(() => late.errors.length > 0, { message: 'No loss callback for the starting watcher' });
      assert.deepEqual(late.errors, lost);
    }
  }

  it('starts a disjoint watcher after draining an earlier overflow', t => overflowAtAdmission(t, 'before-add'));
  it('reports loss to a new watcher when the queue fills between its last drain and the syscall',
    t => overflowAtAdmission(t, 'after-drain'));
  it('reports loss to a new watcher when every record for its installed watch was dropped',
    t => overflowAtAdmission(t, 'after-add'));

  it('delivers transient files from the first watch installed on a disjoint root', async function() {
    const peer = await start(watchedPath);
    const disjoint = path.join(outsidePath, 'nsfw-test-pause-after-add');
    await mkdirp(disjoint);
    const starting = start(disjoint);
    const transient = path.join(disjoint, 'transient');
    try {
      await waitUntil(() => fs.existsSync(`${disjoint}.waiting`), { message: 'No installed watch' });
      fs.writeFileSync(transient, '', { flag: 'wx' });
      fs.unlinkSync(transient);
    } finally {
      fs.writeFileSync(`${disjoint}.release`, '', { flag: 'wx' });
    }
    const late = await starting;
    await barrier(late.events, disjoint);
    assert.deepEqual(late.events.filter(event => event.file === 'transient').map(event => event.action),
      [nsfw.actions.CREATED, nsfw.actions.DELETED]);
    assert.ok(!peer.events.some(event => event.file === 'transient'));
    assert.deepEqual([...peer.errors, ...late.errors], []);
  });

  it('keeps events before a join with the peer that already watches the directory', async function() {
    const shared = path.join(watchedPath, 'nsfw-test-pause-before-add');
    await mkdirp(shared);
    const waiting = `${shared}.waiting`;
    fs.writeFileSync(waiting, '', { flag: 'wx' });
    const peer = await start(watchedPath);
    fs.unlinkSync(waiting);
    const joining = start(shared);
    try {
      await waitUntil(() => fs.existsSync(waiting), { message: 'No pending join' });
      const file = path.join(shared, 'before-join');
      fs.writeFileSync(file, '', { flag: 'wx' });
      fs.unlinkSync(file);
    } finally {
      fs.writeFileSync(`${shared}.release`, '', { flag: 'wx' });
    }
    const late = await joining;
    await Promise.all([peer, late].map(({ events }) => barrier(events, shared)));
    assert.deepEqual(peer.events.filter(event => event.file === 'before-join').map(event => event.action),
      [nsfw.actions.CREATED, nsfw.actions.DELETED]);
    assert.ok(!late.events.some(event => event.file === 'before-join'));
    assert.deepEqual([...peer.errors, ...late.errors], []);
  });

  it('preserves transient files and cross-directory moves when a running parent joins a child watch', async function() {
    const branch = path.join(watchedPath, 'branch');
    await mkdirp(branch);
    const child = await start(branch);
    const parent = await start(watchedPath);
    const directory = path.join(branch, 'nsfw-test-pause-after-join');
    await untilLoopWaits('nsfw-test-hold-event-loop', 'nsfw-test-release-event-loop');
    try {
      await mkdirp(directory);
      await barrier(child.events, directory);
      touch('nsfw-test-release-event-loop');
      await waitUntil(() => fs.existsSync(`${directory}.waiting`), { message: 'No installed parent watch' });
      const file = path.join(directory, 'transient');
      fs.writeFileSync(file, '', { flag: 'wx' });
      fs.unlinkSync(file);
      const source = path.join(directory, 'source');
      fs.writeFileSync(source, '', { flag: 'wx' });
      fs.renameSync(source, path.join(watchedPath, 'destination'));
    } finally {
      touch('nsfw-test-release-event-loop');
      if (fs.existsSync(directory)) fs.writeFileSync(`${directory}.release`, '', { flag: 'wx' });
    }
    await Promise.all([barrier(parent.events, watchedPath), barrier(child.events, directory)]);
    for (const { events } of [parent, child]) {
      assert.deepEqual(events.filter(event => event.file === 'transient').map(event => event.action),
        [nsfw.actions.CREATED, nsfw.actions.DELETED]);
    }
    const move = parent.events.filter(event => event.file === 'source' || event.oldFile === 'source');
    assert.deepEqual(move.map(event => event.action), [nsfw.actions.CREATED, nsfw.actions.RENAMED]);
    assert.equal(move[1].directory, directory);
    assert.equal(move[1].newDirectory, watchedPath);
    assert.equal(move[1].newFile, 'destination');
    assert.deepEqual([...child.errors, ...parent.errors], []);
  });

  it('rejects a reload when a neighbouring subscription discovers a terminal hub read error', async function() {
    const quiet = await start(watchedPath, { respectGitignore: true });
    const peer = await start(outsidePath);
    await untilLoopWaits('nsfw-test-pause-after-read', 'nsfw-test-resume-event-loop');
    try {
      fs.writeFileSync(path.join(outsidePath, 'nsfw-test-fail-hub-read'), '');
      await waitUntil(() => peer.errors.length > 0);
      await assert.rejects(quiet.watch.reloadGitignore(), /Inotify read failed/);
    } finally {
      touch('nsfw-test-resume-event-loop');
    }
    await waitUntil(() => quiet.errors.length > 0);
    assert.deepEqual(quiet.errors, peer.errors);
  });

  async function registerWithoutByteCount(t, exceedBudget) {
    const pairs = exceedBudget ? 200 : 32;
    const name = 'x'.repeat(240); // Each kernel read spans only part of the burst.
    const kernelLimit = Number(fs.readFileSync('/proc/sys/fs/inotify/max_queued_events', 'utf8'));
    if (kernelLimit < pairs * 4 + 8) {
      t.skip('Kernel queue is too small to hold both test bursts');
      return;
    }
    const cwd = process.cwd();
    const directories = [watchedPath, path.join(outsidePath, 'peer')];
    const joining = path.join(outsidePath, 'nsfw-test-pause-after-add');
    await mkdirp(directories[1]);
    await mkdirp(joining);
    fs.writeFileSync(path.join(outsidePath, 'nsfw-test-deny-fionread'), '');
    // The larger burst stays below each member's limit but fills the shared stream beyond one queue's budget.
    fs.writeFileSync(path.join(outsidePath, 'nsfw-test-inotify-limit'), '512');
    process.chdir(outsidePath);
    try {
      const peers = [];
      for (const directory of directories) peers.push(await start(directory));
      const before = countInotifyWatches();
      const starting = start(joining);
      try {
        await waitUntil(() => fs.existsSync(`${joining}.waiting`), { message: 'No pending registration' });
        assert.equal(countInotifyWatches(), before + 1);
        for (const directory of directories) createAndRemove(pairs, directory, name);
      } finally {
        fs.writeFileSync(`${joining}.release`, '', { flag: 'wx' });
      }
      if (exceedBudget) {
        await assert.rejects(starting, /unable to start watching/);
        assert.equal(countInotifyWatches(), before);
      } else {
        const late = await starting;
        await barrier(late.events, joining);
        assert.deepEqual(late.errors, []);
      }
      for (const [index, peer] of peers.entries()) {
        await barrier(peer.events, directories[index]);
        assert.equal(peer.events.filter(event => event.file === name).length, pairs * 2);
        assert.deepEqual(peer.errors, []);
      }
    } finally {
      process.chdir(cwd);
    }
  }
  it('drains a finite backlog for a new registration when FIONREAD is denied',
    t => registerWithoutByteCount(t, false));
  it('preserves current watchers when a registration cannot establish a bounded snapshot without FIONREAD',
    t => registerWithoutByteCount(t, true));

  async function overflowStalledSubscription(t, failPeer, limit = maxQueuedEventsOrSkip(t)) {
    if (!limit) return;
    const stalled = await start(watchedPath);
    const healthy = await start(outsidePath);
    await untilLoopWaits('nsfw-test-hold-event-loop', 'nsfw-test-release-event-loop');
    try {
      // Processing this creation will try to register the directory before the stalled loop reads its overflow.
      if (failPeer) await mkdirp(path.join(watchedPath, 'new-directory'));
      // The barrier forces a kernel read between bursts. Only the stalled subscription can accumulate them.
      const perBurst = Math.max(1, Math.min(256, Math.floor(limit / 8)));
      for (let pairs = 0; pairs <= limit / 2; pairs += perBurst) {
        createAndRemove(perBurst);
        await barrier(healthy.events, outsidePath);
      }
      if (failPeer) {
        fs.writeFileSync(path.join(outsidePath, 'nsfw-test-fail-hub-allocation'), '');
        await waitUntil(() => healthy.errors.length > 0);
        assert.match(healthy.errors[0][0], /^Inotify read failed:/);
        assert.equal(healthy.errors[0][1], 'backend-error');
        assert.equal(countInotifyWatches(), 0);
        const fresh = await start(outsidePath);
        await barrier(fresh.events, outsidePath);
      }
    } finally {
      touch('nsfw-test-release-event-loop');
    }
    await waitUntil(() => stalled.errors.length > 0);
    assert.deepEqual(stalled.errors,
      [['Inotify event queue overflowed, events were lost', 'events-lost', 'inotify-subscription-queue']]);
    if (!failPeer) {
      await barrier(healthy.events, outsidePath);
      assert.deepEqual(healthy.errors, []);
    }
  }
  it('overflows a stalled subscription while the other drains the shared instance',
    t => overflowStalledSubscription(t, false));
  it('bounds a stalled subscription at 16,384 events when the kernel limit is unreadable', async function(t) {
    const cwd = process.cwd();
    fs.symlinkSync('absent-inotify-sysctl', path.join(outsidePath, 'nsfw-test-inotify-limit'));
    try {
      process.chdir(outsidePath);
      await overflowStalledSubscription(t, false, 16384);
    } finally {
      process.chdir(cwd);
    }
  });
  it('settles a quiet filter change when a measured zero limit cannot retain its removal marker', async function() {
    const cwd = process.cwd();
    fs.writeFileSync(path.join(outsidePath, 'nsfw-test-inotify-limit'), '0');
    const child = path.join(watchedPath, 'nested');
    await mkdirp(child);
    try {
      process.chdir(outsidePath);
      const { watch, errors } = await start(watchedPath);
      const update = Promise.allSettled([(async () => {
        await watch.updateExcludedPaths([watchedPath]);
        await watch.updateExcludedPaths([]);
      })()]);
      await waitUntil(() => errors.length > 0, { message: 'No terminal event at zero queue capacity' });
      assert.equal(errors[0][1], 'events-lost');
      assert.equal(errors[0][2], 'inotify-subscription-queue');
      await update;
    } finally {
      process.chdir(cwd);
    }
  });
  it('reports a queued overflow and releases the watches when a peer later sees a read failure',
    t => overflowStalledSubscription(t, true));

  it('keeps delivering to an overlapping watcher if its peer cannot allocate a queued event', async function() {
    const branch = path.join(watchedPath, 'branch');
    await mkdirp(branch);
    const parent = await start(watchedPath);
    const nested = await start(branch);
    const trigger = 'nsfw-test-fail-queue-allocation';
    fs.closeSync(fs.openSync(path.join(watchedPath, trigger), 'wx'));
    await waitForEvent(parent.events, e => e.file === trigger && e.action === nsfw.actions.CREATED);
    await barrier(nested.events, branch);
    await waitUntil(() => parent.errors.length > 0);
    // An allocation failure is a synthetic marker, not a real kernel overflow: it stays unclassified.
    assert.deepEqual(parent.errors, [['Inotify event queue overflowed, events were lost', 'events-lost', undefined]]);
    await barrier(nested.events, branch);
    assert.deepEqual(nested.errors, []);
  });

  it('merges consecutive identical writes across kernel reads while a subscription is stalled', async function() {
    touch('busy');
    const stalled = await start(watchedPath);
    const healthy = await start(outsidePath);
    await untilLoopWaits('nsfw-test-hold-event-loop', 'nsfw-test-release-event-loop');
    const fd = fs.openSync(path.join(watchedPath, 'busy'), 'a');
    try {
      for (let batch = 0; batch < 12; ++batch) {
        for (let i = 0; i < 128; ++i) fs.writeSync(fd, 'x');
        await barrier(healthy.events, outsidePath);
      }
    } finally {
      fs.closeSync(fd);
      touch('nsfw-test-release-event-loop');
    }
    await barrier(stalled.events, watchedPath);
    const writes = stalled.events.filter(event => event.file === 'busy' && event.action === nsfw.actions.MODIFIED);
    assert.equal(writes.length, 1);
    assert.deepEqual(stalled.errors, []);
  });

  it('finishes re-inclusion behind virtual removal markers while another watcher keeps the kernel watches',
    async function() {
      fs.writeFileSync(markerSignal, '');
      const branch = path.join(watchedPath, 'branch');
      const children = ['first', 'second'].map(name => path.join(branch, name));
      for (const child of children) await mkdirp(child);
      const parent = await start(watchedPath);
      const nested = await start(branch);
      await untilLoopWaits('nsfw-test-pause-after-read', 'nsfw-test-resume-event-loop');
      let included;
      try {
        touch('before.file');
        await parent.watch.updateExcludedPaths([branch]);
        included = parent.watch.updateExcludedPaths([]);
        await waitUntil(() => fs.statSync(markerSignal).size > 0, { message: 'No scan waited for its marker' });
      } finally {
        touch('nsfw-test-resume-event-loop');
      }
      await included;
      for (const child of children) {
        fs.writeFileSync(path.join(child, 'after.file'), '');
        for (const { events } of [parent, nested]) {
          await waitForEvent(events, e => e.action === nsfw.actions.CREATED &&
            e.directory === child && e.file === 'after.file', 'creation after re-inclusion');
        }
      }
      assert.deepEqual([...parent.errors, ...nested.errors], []);
    });
});
