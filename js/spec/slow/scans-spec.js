const { describe } = require('node:test');
const assert = require('assert');
const fs = require('fs');
const fsp = require('fs/promises');
const path = require('path');
const nsfw = require('../../dist');
const { eventually, it, mkdirp, remove, waitUntil } = require('../common');
const fixture = require('./fixture');

describe('inotify scans (slow)', { skip: process.platform !== 'linux' }, function() {
  const {
    watchedPath, outsidePath, touch, watchWhile, waitFor,
    waitingPath, untilWaiting, untilLoopWaits, whileHeld, barrier, expectWatched
  } = fixture();


  it('watches a directory a move includes again once a later move in the same read takes its parent on',
    async function() {
      await mkdirp(path.join(watchedPath, 'A', 'child'));

      await watchWhile(async events => {
        await whileHeld(async () => {
          // When the first move is handled, B, where child is included again, is gone already.
          await fsp.rename(path.join(watchedPath, 'A'), path.join(watchedPath, 'B'));
          await fsp.rename(path.join(watchedPath, 'B'), path.join(watchedPath, 'C'));
        });
        await barrier(events);
        await expectWatched(events, ['C', 'child']);
      }, [path.join(watchedPath, 'A', 'child')]);
    });

  it('reports what was created in a directory a move includes again once a later move in the same read took it on',
    async function() {
      await mkdirp(path.join(watchedPath, 'source', 'blocked'));
      const includedPath = path.join(watchedPath, 'moved', 'blocked');

      await watchWhile(async events => {
        await whileHeld(async () => {
          // The first move excludes blocked and drops its watch, which has this creation queued.
          await fsp.rename(path.join(watchedPath, 'source'), path.join(watchedPath, 'target'));
          await fsp.rename(path.join(watchedPath, 'target'), path.join(watchedPath, 'moved'));
          await fsp.writeFile(path.join(includedPath, 'inside.file'), 'Inside');
        });
        await waitFor(events, event => event.action === nsfw.actions.CREATED && event.directory === includedPath &&
          event.file === 'inside.file', 'creation in the directory included again');
      }, [path.join(watchedPath, 'target', 'blocked')]);
    });

  it('does not watch the subtree of a directory that took the place where a move includes a directory again',
    async function() {
      await mkdirp(path.join(watchedPath, 'A', 'child'));
      await mkdirp(path.join(outsidePath, 'X', 'child'));

      await watchWhile(async events => {
        await whileHeld(async () => {
          await fsp.rename(path.join(watchedPath, 'A'), path.join(watchedPath, 'B'));
          await fsp.rename(path.join(watchedPath, 'B'), path.join(watchedPath, 'C'));
          // When the first move is handled, B/child is X's.
          await fsp.rename(path.join(outsidePath, 'X'), path.join(watchedPath, 'B'));
        });
        await barrier(events);
        await expectWatched(events, ['C', 'child'], ['B', 'child']);
        assert.deepStrictEqual(events.filter(event => event.directory === path.join(watchedPath, 'C', 'child') &&
          event.file.startsWith('in-B-')), []);
      }, [path.join(watchedPath, 'A', 'child')]);
    });

  it('does not watch the subtree of a directory that took the old place of a parent updateExcludedPaths() includes',
    async function() {
      await mkdirp(path.join(watchedPath, 'O', 'child'));
      await mkdirp(path.join(outsidePath, 'Y', 'child'));

      await watchWhile(async (events, watch) => {
        // The loop waits after reading the pause file, without its lock.
        await untilLoopWaits('nsfw-test-pause-after-read', 'nsfw-test-resume-event-loop');
        // On disk P is O's directory, whose node's path is still O, which Y holds by then.
        await fsp.rename(path.join(watchedPath, 'O'), path.join(watchedPath, 'P'));
        await fsp.rename(path.join(outsidePath, 'Y'), path.join(watchedPath, 'O'));
        await watch.updateExcludedPaths([]);
        touch('nsfw-test-resume-event-loop');

        await barrier(events);
        await expectWatched(events, ['P', 'child'], ['O', 'child']);
        assert.deepStrictEqual(events.filter(event => event.directory === path.join(watchedPath, 'P', 'child') &&
          event.file.startsWith('in-O-')), []);
      }, [path.join(watchedPath, 'P', 'child')]);
    });

  for (const [description, before, after] of [
    ['its parent', ['P'], ['Q']],
    ['an ancestor of its parent', ['A', 'P'], ['B', 'P']]
  ]) {
    it(`watches a directory updateExcludedPaths() includes again once a rename of ${description} still queued then ` +
      'is handled', async function() {
      await mkdirp(path.join(watchedPath, ...before, 'child'));

      await watchWhile(async (events, watch) => {
        await untilLoopWaits('nsfw-test-pause-after-read', 'nsfw-test-resume-event-loop');
        // The tree still has the parent at its old path, where nothing is on disk by then.
        await fsp.rename(path.join(watchedPath, before[0]), path.join(watchedPath, after[0]));
        await watch.updateExcludedPaths([]);
        touch('nsfw-test-resume-event-loop');

        await barrier(events);
        await expectWatched(events, [...after, 'child']);
      }, [path.join(watchedPath, ...before, 'child')]);
    });
  }

  it('watches a directory updateExcludedPaths() includes again under a parent whose old place another took',
    async function() {
      await mkdirp(path.join(watchedPath, 'O', 'child'));
      await mkdirp(path.join(outsidePath, 'Y', 'child'));

      await watchWhile(async (events, watch) => {
        await untilLoopWaits('nsfw-test-pause-after-read', 'nsfw-test-resume-event-loop');
        // The tree still has O's node at O, which Y holds on disk by then.
        await fsp.rename(path.join(watchedPath, 'O'), path.join(watchedPath, 'P'));
        await fsp.rename(path.join(outsidePath, 'Y'), path.join(watchedPath, 'O'));
        await watch.updateExcludedPaths([]);
        touch('nsfw-test-resume-event-loop');

        await barrier(events);
        await expectWatched(events, ['P', 'child'], ['O', 'child']);
        assert.deepStrictEqual(events.filter(event => event.directory === path.join(watchedPath, 'P', 'child') &&
          event.file.startsWith('in-O-')), []);
      }, [path.join(watchedPath, 'O', 'child')]);
    });

  it('judges a removal still queued when updateExcludedPatterns() starts by the patterns in force before',
    async function() {
      const file = path.join(watchedPath, 'late.log');
      await watchWhile(async (events, watch) => {
        await fsp.writeFile(file, 'Late');
        await waitFor(events, event => event.action === nsfw.actions.CREATED && event.file === 'late.log',
          'creation of late.log');
        await untilLoopWaits('nsfw-test-pause-after-read', 'nsfw-test-resume-event-loop');
        await remove(file);
        await watch.updateExcludedPatterns(['*.log']);
        touch('nsfw-test-resume-event-loop');

        await barrier(events);
        assert.strictEqual(events.filter(event => event.action === nsfw.actions.DELETED &&
          event.file === 'late.log').length, 1);
      });
    });

  it('watches a directory a move includes again once its parent is renamed while its node is built',
    async function() {
      await mkdirp(path.join(watchedPath, 'A', 'child'));

      await watchWhile(async events => {
        await fsp.rename(path.join(watchedPath, 'A'), path.join(watchedPath, 'B'));
        // The rename is reported just before B/child's node is built, which the slow build takes 500 ms to do before
        // adding its watch, by then at a path that is gone. Reported later, B/child is watched already, and the
        // rename to C takes it along: the test passes without telling anything.
        await waitFor(events, event => event.action === nsfw.actions.RENAMED && event.newFile === 'B', 'rename');
        await fsp.rename(path.join(watchedPath, 'B'), path.join(watchedPath, 'C'));

        await barrier(events);
        await expectWatched(events, ['C', 'child']);
      }, [path.join(watchedPath, 'A', 'child')]);
    });

  it('watches a directory created in one that is renamed before its creation is handled', async function() {
    await mkdirp(path.join(watchedPath, 'parent'));

    await watchWhile(async events => {
      await whileHeld(async () => {
        await mkdirp(path.join(watchedPath, 'parent', 'created'));
        await fsp.rename(path.join(watchedPath, 'parent'), path.join(watchedPath, 'renamed'));
      });
      const insidePath = path.join(watchedPath, 'renamed', 'created', 'inside.file');
      // Until the rescan after the rename watches it.
      const reported = () => events.some(event => event.action === nsfw.actions.CREATED &&
        event.directory === path.dirname(insidePath) && event.file.startsWith('inside'));
      for (let i = 0; i < 20 && !reported(); ++i) {
        await fsp.writeFile(`${insidePath}.${i}`, 'Inside');
        await eventually(reported, { timeout: 500 });
      }
      assert.ok(reported(), `No creation inside in ${JSON.stringify(events)}`);
    });
  });

  it('rescans a renamed directory only at its own path', async function() {
    await mkdirp(path.join(watchedPath, 'A', 'm'));
    await mkdirp(path.join(watchedPath, 'W', 'c'));

    await watchWhile(async events => {
      await whileHeld(async () => {
        // m's handling of the creation of x misses it, which marks m for a rescan.
        await mkdirp(path.join(watchedPath, 'A', 'm', 'x'));
        await fsp.rename(path.join(watchedPath, 'A', 'm', 'x'), path.join(watchedPath, 'A', 'x'));
        // When A's rename is handled, A/m on disk is W.
        await fsp.rename(path.join(watchedPath, 'A'), path.join(watchedPath, 'B'));
        await fsp.rename(path.join(watchedPath, 'B', 'm'), path.join(watchedPath, 'B', 'old'));
        await fsp.rename(path.join(watchedPath, 'W'), path.join(watchedPath, 'B', 'm'));
      });
      await barrier(events);
      const insidePath = path.join(watchedPath, 'B', 'm', 'c', 'inside.file');
      await fsp.writeFile(insidePath, 'Inside');
      await waitFor(events, event => event.action === nsfw.actions.CREATED &&
        event.directory === path.dirname(insidePath) && event.file === 'inside.file', 'creation inside');
      assert.deepStrictEqual(events.filter(event => event.directory.startsWith(path.join(watchedPath, 'B', 'old'))),
        []);
    });
  });
  it('keeps a directory where it is when a renamed one takes its parent\'s place before its creation is handled',
    async function() {
      await mkdirp(path.join(watchedPath, 'A'));
      await mkdirp(path.join(watchedPath, 'B', 'x'));

      await watchWhile(async events => {
        await whileHeld(async () => {
          await mkdirp(path.join(watchedPath, 'A', 'x'));
          await fsp.rename(path.join(watchedPath, 'A'), path.join(watchedPath, 'old'));
          await fsp.rename(path.join(watchedPath, 'B'), path.join(watchedPath, 'A'));
        });
        await barrier(events);
        await expectWatched(events, ['A', 'x'], ['old', 'x']);
      });
    });

  it('does not rescan, for a later rename, a directory whose earlier scan lost something', async function() {
    await mkdirp(path.join(watchedPath, 'ancestor', 'node', 'child'));
    touch(path.join('ancestor', 'node', 'child', 'held.file'));

    await watchWhile(async events => {
      await whileHeld(async () => {
        // node's handling of the creation of gone misses it, which marks node for a rescan.
        await mkdirp(path.join(watchedPath, 'ancestor', 'node', 'gone'));
        await fsp.rename(path.join(watchedPath, 'ancestor', 'node', 'gone'),
          path.join(watchedPath, 'ancestor', 'gone'));
      });
      // Once nothing is queued, no rename can have taken gone from node anymore.
      await barrier(events);
      await whileHeld(async () => {
        await fsp.rename(path.join(watchedPath, 'ancestor'), path.join(watchedPath, 'moved'));
        await fsp.rename(path.join(watchedPath, 'moved', 'node', 'child'),
          path.join(watchedPath, 'moved', 'node', 'renamed'));
      });
      await waitFor(events, event => event.action === nsfw.actions.RENAMED && event.newFile === 'renamed', 'rename');
      await barrier(events);
      // A rescan of node would have taken child over and reported what it holds as created.
      assert.deepStrictEqual(events.filter(event => event.file === 'held.file'), []);
    });
  });

  it('reports a directory moved out of an excluded path even when its old parent moves into it', async function() {
    // Excluded, so the move scans it in again at its new path, and finds its old parent there.
    const excludedPath = path.join(watchedPath, 'parent', 'moving');
    await mkdirp(excludedPath);

    await watchWhile(async events => {
      await whileHeld(async () => {
        await fsp.rename(path.join(watchedPath, 'parent', 'moving'), path.join(watchedPath, 'moved'));
        await fsp.rename(path.join(watchedPath, 'parent'), path.join(watchedPath, 'moved', 'parent'));
      });
      await waitFor(events, event => event.action === nsfw.actions.CREATED &&
        event.directory === watchedPath && event.file === 'moved', 'creation at the included path');
      const insidePath = path.join(watchedPath, 'moved', 'parent', 'inside.file');
      await fsp.writeFile(insidePath, 'Inside');
      await waitFor(events, event => event.action === nsfw.actions.CREATED &&
        event.directory === path.dirname(insidePath) && event.file === 'inside.file', 'creation inside');
    }, [excludedPath]);
  });

  it('keeps watching a directory moved in the same read as a symlink to it shows up', async function() {
    await mkdirp(path.join(watchedPath, 'real'));

    await watchWhile(async events => {
      await whileHeld(async () => {
        await mkdirp(path.join(watchedPath, 'links'));
        await fsp.rename(path.join(watchedPath, 'real'), path.join(watchedPath, 'moved'));
        await fsp.symlink(path.join('..', 'moved'), path.join(watchedPath, 'links', 'link'));
      });
      const insidePath = path.join(watchedPath, 'moved', 'inside.file');
      await fsp.writeFile(insidePath, 'Inside');
      await waitFor(events, event => event.action === nsfw.actions.CREATED &&
        event.directory === path.dirname(insidePath) && event.file === 'inside.file', 'creation inside');
    });
  });

  it('stops watching a directory moved into a directory that left in the same read', async function() {
    await mkdirp(path.join(watchedPath, 'leaving'));
    await mkdirp(path.join(watchedPath, 'following'));

    await watchWhile(async events => {
      await whileHeld(async () => {
        await fsp.rename(path.join(watchedPath, 'leaving'), path.join(outsidePath, 'leaving'));
        await fsp.rename(path.join(watchedPath, 'following'), path.join(outsidePath, 'leaving', 'following'));
      });
      await waitFor(events, event => event.action === nsfw.actions.DELETED && event.directory === watchedPath &&
        event.file === 'following', 'deletion of the directory that followed');
      await fsp.writeFile(path.join(outsidePath, 'leaving', 'following', 'outside.file'), 'Outside');
      await barrier(events);

      assert.deepStrictEqual(events.filter(event => event.file === 'outside.file'), []);
    });
  });

  it('pairs the halves of a directory move that a read splits', async function() {
    await mkdirp(path.join(watchedPath, 'moving'));

    await watchWhile(async events => {
      await whileHeld(async () => {
        // inotify pads names this short to 32-byte events, so the 256th, the move's IN_MOVED_FROM, ends the 8 KB
        // read and its IN_MOVED_TO starts the next one.
        for (let i = 0; i < 255; ++i) {
          touch(`f${i}`);
        }
        await fsp.rename(path.join(watchedPath, 'moving'), path.join(watchedPath, 'moved'));
      });
      await waitFor(events, event => event.action === nsfw.actions.RENAMED &&
        event.oldFile === 'moving' && event.newFile === 'moved', 'rename');

      const insidePath = path.join(watchedPath, 'moved', 'inside.file');
      await fsp.writeFile(insidePath, 'Inside');
      await waitFor(events, event => event.action === nsfw.actions.CREATED &&
        event.directory === path.dirname(insidePath) && event.file === 'inside.file', 'creation inside');
      assert.deepStrictEqual(events.filter(event => event.directory === path.join(watchedPath, 'moving')), []);
    });
  });

  it('reports a file moved in over one a scan reported while the events queued before that scan are read',
    async function() {
      await mkdirp(path.join(outsidePath, 'moved'));
      await fsp.writeFile(path.join(outsidePath, 'moved', 'f.file'), 'Listed');
      await fsp.writeFile(path.join(outsidePath, 'g.file'), 'Moved in');
      await mkdirp(path.join(watchedPath, 'held'));
      const movedPath = path.join(watchedPath, 'moved');

      await watchWhile(async events => {
        await whileHeld(async () => {
          await fsp.rename(path.join(outsidePath, 'moved'), movedPath);
          await remove(waitingPath);
          touch(path.join('held', 'nsfw-test-hold-event-loop'));
          // More than one read takes, 48 bytes each: the scan of moved leaves some queued, which its report outlives.
          for (let i = 0; i < 250; ++i) {
            touch(`padding-${String(i).padStart(3, '0')}.file`);
          }
        });
        await untilWaiting('The event loop never waited in held');
        // Read with the rest of the padding, while what the scan of moved reported still holds.
        await fsp.rename(path.join(outsidePath, 'g.file'), path.join(movedPath, 'f.file'));
        touch(path.join('held', 'nsfw-test-release-event-loop'));
        await barrier(events);

        const created = events.filter(event => event.action === nsfw.actions.CREATED &&
          event.directory === movedPath && event.file === 'f.file');
        assert.strictEqual(created.length, 2, JSON.stringify(events.filter(event => event.directory === movedPath)));
      });
    });

  it('drops a directory that a .gitignore created after its parent was listed ignores', async function() {
    const parent = path.join(watchedPath, 'parent');
    const hold = watchedPath + '.nsfw-test-scan-listed-parent';
    await mkdirp(path.join(watchedPath, '.git'));
    await mkdirp(path.join(parent, 'child'));
    await mkdirp(path.join(parent, 'kept'));
    await fsp.writeFile(hold, '');
    const events = [];
    const watcher = await nsfw(watchedPath, batch => events.push(...batch),
      { debounceMS: 100, respectGitignore: true });
    try {
      const started = watcher.start();
      await waitUntil(() => fs.existsSync(hold + '.ready'), { message: 'The parent was never listed' });
      // The listing named no .gitignore, which the scan then doesn't open: the creation's event has it read.
      await fsp.writeFile(path.join(parent, '.gitignore'), 'child/\n');
      await remove(hold);
      await started;

      await expectWatched(events, ['parent', 'kept']);
      // Watched until the new rules are applied, which drops it.
      let probes = 0;
      await waitUntil(async () => {
        await fsp.writeFile(path.join(parent, 'child', `probe-${probes++}.file`), 'Ignored');
        await barrier(events);
        const reported = events.some(event => event.directory === path.join(parent, 'child'));
        events.length = 0;
        return !reported;
      }, { interval: 100, message: 'The ignored directory stayed watched' });
      await fsp.writeFile(path.join(parent, 'child', 'late.file'), 'Ignored');
      await barrier(events);
      assert.ok(!events.some(event => event.directory === path.join(parent, 'child')), JSON.stringify(events));
    } finally {
      await remove(hold);
      await watcher.stop();
    }
  });
});
