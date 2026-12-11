const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const { describe } = require('node:test');
const nsfw = require('../../dist');
const { after, afterEach, barrier, before, it, mkdirp, waitForEvent, waitUntil } = require('../common');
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
      ...options, debounceMS: 5, errorCallback: (error, details) => errors.push([error.message, details.reason])
    });
    watches.push(watch);
    await watch.start();
    return { watch, events, errors };
  }

  afterEach(async function() {
    await Promise.allSettled(watches.splice(0).map(watch => watch.stop()));
  });

  function queueLimit(test) {
    const limit = Number(fs.readFileSync('/proc/sys/fs/inotify/max_queued_events', 'utf8'));
    if (limit > 50000) {
      test.skip('Host queue exceeds the size of the test workload');
      return 0;
    }
    return limit;
  }

  function createAndRemove(count) {
    const file = path.join(watchedPath, 'transient');
    for (let i = 0; i < count; ++i) {
      fs.closeSync(fs.openSync(file, 'w'));
      fs.unlinkSync(file);
    }
  }

  it('reports a kernel overflow to both current subscribers and admits a new watcher', async function(t) {
    const limit = queueLimit(t);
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
      const lost = [['Inotify event queue overflowed, events were lost', 'events-lost']];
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

  it('overflows a stalled subscription while the other drains the shared instance', async function(t) {
    const limit = queueLimit(t);
    if (!limit) return;
    const stalled = await start(watchedPath);
    const healthy = await start(outsidePath);
    await untilLoopWaits('nsfw-test-hold-event-loop', 'nsfw-test-release-event-loop');
    try {
      // The barrier forces a kernel read between bursts. Only the stalled subscription can accumulate them.
      const perBurst = Math.max(1, Math.min(256, Math.floor(limit / 8)));
      for (let pairs = 0; pairs <= limit / 2; pairs += perBurst) {
        createAndRemove(perBurst);
        await barrier(healthy.events, outsidePath);
      }
    } finally {
      touch('nsfw-test-release-event-loop');
    }
    await waitUntil(() => stalled.errors.length > 0);
    assert.deepEqual(stalled.errors, [['Inotify event queue overflowed, events were lost', 'events-lost']]);
    await barrier(healthy.events, outsidePath);
    assert.deepEqual(healthy.errors, []);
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
