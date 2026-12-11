const { describe } = require('node:test');
const assert = require('assert');

const { it } = require('../common');
const nsfw = require('../../dist');

// The table that tells which watchers get each event of the inotify instance they share, see InotifyDispatch. The
// kernel gives each watch the descriptor after the last one, so what happens when it gives one again, or when an
// IN_IGNORED is late or lost, can only be replayed on the table: the slow build runs these operations on one.
const inotifyBackend = process.platform === 'linux' || process.platform === 'freebsd';
describe('Inotify dispatch', { skip: !inotifyBackend }, function() {
  const IN_MODIFY = 0x2;
  const IN_CREATE = 0x100;
  const IN_DELETE_SELF = 0x400;
  const IN_MOVE_SELF = 0x800;
  const IN_UNMOUNT = 0x2000;
  const IN_Q_OVERFLOW = 0x4000;
  const IN_IGNORED = 0x8000;
  const IN_ISDIR = 0x40000000;
  const WATCH = IN_MODIFY | IN_CREATE | IN_DELETE_SELF;
  const ROOT_WATCH = WATCH | IN_MOVE_SELF;
  // The descriptors a subscriber gets for the watches it didn't add to the kernel.
  const FIRST = 1000;
  const LAST = 1003;

  // What each operation returned. The subscribers an event goes to come in no particular order, so by number here.
  const runWith = (first, last, operations) => nsfw._native.runInotifyDispatch(operations, first, last).map(result =>
    Array.isArray(result) ? result.sort(([subscriber], [other]) => subscriber - other) : result);
  const run = (...operations) => runWith(FIRST, LAST, operations);
  // What the last one did.
  const last = (...operations) => run(...operations).pop();
  const subscribers = count => Array.from({ length: count }, () => ['subscribe']);

  it('is built into the slow build', function() {
    assert.strictEqual(typeof nsfw._native.runInotifyDispatch, 'function');
    assert.deepStrictEqual(run(['subscribe'], ['subscribe'], ['subscribers']), [0, 1, 2]);
  });

  it('rejects invalid replay bounds and expired subscriber IDs', function() {
    assert.throws(() => runWith(2, 1, []), /Invalid inotify replay argument/);
    assert.throws(() => run(['subscribe'], ['unsubscribe', 0], ['add', 0, 7, WATCH]), /Unknown inotify replay/);
  });

  it('gives the subscriber that adds a kernel watch its descriptor, and the next ones one of their own', function() {
    assert.deepStrictEqual(run(...subscribers(3),
      ['add', 0, 7, WATCH],
      ['add', 1, 7, WATCH],
      ['add', 2, 7, WATCH],
      ['add', 1, 8, WATCH],
      ['route', 7, IN_MODIFY],
      ['route', 8, IN_CREATE | IN_ISDIR]
    ).slice(3), [7, FIRST, FIRST, 8, [[0, 7], [1, FIRST], [2, FIRST]], [[1, 8]]]);
  });

  it('keeps the descriptor of a directory the subscriber watches already, and adds up what it asks for', function() {
    assert.deepStrictEqual(run(...subscribers(2),
      ['add', 0, 7, WATCH],
      ['add', 1, 7, WATCH],
      ['route', 7, IN_MOVE_SELF],
      ['add', 1, 7, IN_MOVE_SELF],
      ['add', 0, 7, WATCH],
      ['route', 7, IN_MOVE_SELF],
      ['route', 7, IN_MODIFY]
    ).slice(2), [7, FIRST, [], FIRST, 7, [[1, FIRST]], [[0, 7], [1, FIRST]]]);
  });

  it('tells the move of a directory only to the subscriber that watches it as its root', function() {
    assert.deepStrictEqual(run(...subscribers(2),
      ['add', 0, 7, WATCH],
      ['add', 1, 7, ROOT_WATCH],
      ['route', 7, IN_MOVE_SELF],
      // The kernel keeps telling the move once the root's watcher is gone: its mask only grows.
      ['remove', 1, FIRST],
      ['route', 7, IN_MOVE_SELF],
      ['route', 7, IN_MODIFY]
    ).slice(2), [7, FIRST, [[1, FIRST]], { kernelDescriptor: 7, last: false }, [], [[0, 7]]]);
  });

  it('tells an unmount to every subscriber, whatever it asked for', function() {
    assert.deepStrictEqual(last(...subscribers(2),
      ['add', 0, 7, IN_CREATE],
      ['add', 1, 7, IN_MODIFY],
      ['route', 7, IN_UNMOUNT]
    ), [[0, 7], [1, FIRST]]);
  });

  it('gives another descriptor for a directory watched again while another subscriber kept its watch', function() {
    assert.deepStrictEqual(run(...subscribers(2),
      ['add', 0, 7, WATCH],
      ['add', 1, 7, WATCH],
      ['remove', 0, 7],
      ['route', 7, IN_MODIFY],
      // The kernel still has the watch, so it gives 7 again, which the subscriber had before.
      ['add', 0, 7, WATCH],
      ['route', 7, IN_MODIFY],
      ['remove', 0, 7],
      ['remove', 0, FIRST],
      ['remove', 1, FIRST]
    ).slice(2), [
      7, FIRST, { kernelDescriptor: 7, last: false }, [[1, FIRST]], FIRST, [[0, FIRST], [1, FIRST]], null,
      { kernelDescriptor: 7, last: false }, { kernelDescriptor: 7, last: true }
    ]);
  });

  it('gives its descriptors one after the other and around, skipping the ones a subscriber still holds', function() {
    assert.deepStrictEqual(run(...subscribers(2),
      ...[1, 2, 3, 4].map(watch => ['add', 0, watch, WATCH]),
      ['add', 1, 1, WATCH],
      ['add', 1, 2, WATCH],
      ['remove', 1, FIRST],
      // Not the one just removed: the kernel doesn't give that one again either.
      ['add', 1, 1, WATCH],
      ['add', 1, 3, WATCH],
      // Around, to the one removed long ago.
      ['add', 1, 4, WATCH],
      ['remove', 1, FIRST + 2],
      // The next one is still held.
      ['add', 1, 1, WATCH],
      ['route', 1, IN_MODIFY],
      ['route', 4, IN_MODIFY]
    ).slice(6), [
      FIRST, FIRST + 1, { kernelDescriptor: 1, last: false }, FIRST + 2, FIRST + 3, FIRST,
      { kernelDescriptor: 1, last: false }, FIRST + 2, [[0, 1], [1, FIRST + 2]], [[0, 4], [1, FIRST]]
    ]);
  });

  it('reports exhaustion of translated descriptors and can reuse a released one', function() {
    assert.deepStrictEqual(runWith(10, 11, [
      ['subscribe'], ['add', 0, 100, WATCH], ['add', 0, 101, WATCH], ['add', 0, 102, WATCH],
      ['remove', 0, 10], ['add', 0, 102, WATCH], ['route', 102, IN_MODIFY]
    ]), [0, 10, 11, -1, { kernelDescriptor: 100, last: true }, 10, [[0, 10]]]);
  });

  it('keeps the watch a subscriber added to the kernel, wherever its descriptor falls', function() {
    // Kept by descriptor, in pages of 64: both ends of two pages, some alone in theirs, and the last one taken.
    const first = 2 ** 30;
    const watches = [1, 63, 64, 127, 128, 100000, first - 1];
    const removed = [63, 64, 100000];
    const kept = watches.filter(watch => !removed.includes(watch));
    const results = runWith(first, 2 ** 31 - 1, [...subscribers(2),
      ...watches.map(watch => ['add', 0, watch, WATCH]),
      ...watches.map(watch => ['add', 1, watch, WATCH]),
      ...watches.map(watch => ['route', watch, IN_MODIFY]),
      ...removed.map(watch => ['remove', 0, watch]),
      ...removed.map(watch => ['remove', 0, watch]),
      ...watches.map(watch => ['route', watch, IN_MODIFY]),
      ['leave', 1, 100],
      ['leave', 0, 100]
    ]).slice(2);
    const take = count => results.splice(0, count);
    assert.deepStrictEqual(take(watches.length), watches);
    assert.deepStrictEqual(take(watches.length), watches.map((_, index) => first + index));
    assert.deepStrictEqual(take(watches.length), watches.map((watch, index) => [[0, watch], [1, first + index]]));
    assert.deepStrictEqual(take(removed.length), removed.map(watch => ({ kernelDescriptor: watch, last: false })));
    assert.deepStrictEqual(take(removed.length), removed.map(() => null));
    assert.deepStrictEqual(take(watches.length), watches.map((watch, index) =>
      [...(removed.includes(watch) ? [] : [[0, watch]]), [1, first + index]]));
    const [other, owner] = results;
    assert.deepStrictEqual({ ...other, unwatched: other.unwatched.sort((a, b) => a - b) },
      { more: false, unwatched: removed });
    assert.deepStrictEqual({ ...owner, unwatched: owner.unwatched.sort((a, b) => a - b) },
      { more: false, unwatched: kept });
  });

  it('never takes as its own a kernel descriptor among the ones it gives', function() {
    assert.deepStrictEqual(run(['subscribe'],
      ['add', 0, FIRST + 1, WATCH],
      ['add', 0, FIRST, WATCH],
      ['route', FIRST + 1, IN_MODIFY],
      ['route', FIRST, IN_MODIFY],
      ['remove', 0, FIRST],
      ['route', FIRST + 1, IN_MODIFY]
    ).slice(1), [FIRST, FIRST + 1, [[0, FIRST]], [[0, FIRST + 1]], { kernelDescriptor: FIRST + 1, last: true }, []]);
  });

  it('translates signed FreeBSD kernel descriptors into positive subscription descriptors', function() {
    assert.deepStrictEqual(runWith(1, 1000, [
      ['subscribe'], ['subscribe'], ['add', 0, -2147483648, WATCH], ['add', 1, -2147483648, ROOT_WATCH],
      ['route', -2147483648, IN_MOVE_SELF], ['remove', 0, 1], ['route', -2147483648, IN_IGNORED]
    ]), [0, 1, 1, 1, [[1, 1]], { kernelDescriptor: -2147483648, last: false }, [[1, 1]]]);
  });

  it('refuses to remove a watch the subscriber does not hold', function() {
    assert.deepStrictEqual(run(...subscribers(2),
      ['add', 0, 7, WATCH],
      ['add', 1, 7, WATCH],
      ['remove', 1, 7],
      ['remove', 0, FIRST],
      ['remove', 0, 8],
      ['remove', 0, 7],
      ['remove', 0, 7]
    ).slice(4), [null, null, null, { kernelDescriptor: 7, last: false }, null]);
  });

  it('tells the IN_IGNORED of a watch the kernel removed to every subscriber, whose watches are gone', function() {
    assert.deepStrictEqual(run(...subscribers(2),
      ['add', 0, 7, WATCH],
      ['add', 1, 7, WATCH],
      ['route', 7, IN_DELETE_SELF],
      ['route', 7, IN_IGNORED],
      ['remove', 0, 7],
      ['remove', 1, FIRST],
      ['route', 7, IN_MODIFY],
      // The descriptors it gives go on from the last one.
      ['add', 0, 9, WATCH],
      ['add', 1, 9, WATCH]
    ).slice(4), [[[0, 7], [1, FIRST]], [[0, 7], [1, FIRST]], null, null, [], 9, FIRST + 1]);
  });

  it('drops the IN_IGNORED of a watch it removed, and what the kernel queued before it', function() {
    assert.deepStrictEqual(run(['subscribe'],
      ['add', 0, 7, WATCH],
      ['remove', 0, 7],
      ['removalQueued', 7],
      ['route', 7, IN_MODIFY],
      ['route', 7, IN_IGNORED]
    ).slice(2), [{ kernelDescriptor: 7, last: true }, null, [], []]);
  });

  it('tells a watch that got the descriptor of one removed none of what that one still had queued', function() {
    assert.deepStrictEqual(run(...subscribers(2),
      ['add', 0, 7, WATCH],
      ['remove', 0, 7],
      ['removalQueued', 7],
      // The kernel gave 7 again before the IN_IGNORED of the watch removed was read.
      ['add', 1, 7, WATCH],
      ['route', 7, IN_MODIFY],
      ['route', 7, IN_DELETE_SELF],
      ['route', 7, IN_IGNORED],
      ['route', 7, IN_MODIFY],
      ['route', 7, IN_IGNORED],
      ['remove', 1, 7]
    ).slice(5), [7, [], [], [], [[1, 7]], [[1, 7]], null]);
  });

  it('waits for the IN_IGNORED of each removal of a descriptor', function() {
    assert.deepStrictEqual(run(['subscribe'],
      ['add', 0, 7, WATCH],
      ['remove', 0, 7],
      ['removalQueued', 7],
      ['add', 0, 7, WATCH],
      ['remove', 0, 7],
      ['removalQueued', 7],
      ['add', 0, 7, WATCH],
      ['route', 7, IN_IGNORED],
      ['route', 7, IN_MODIFY],
      ['route', 7, IN_IGNORED],
      ['route', 7, IN_MODIFY]
    ).slice(8), [[], [], [], [[0, 7]]]);
  });

  it('drops what the kernel tells about a watch it removed first', function() {
    assert.deepStrictEqual(run(['subscribe'],
      ['add', 0, 7, WATCH],
      // inotify_rm_watch() failed: the directory was deleted, so the kernel queued these on its own.
      ['remove', 0, 7],
      ['route', 7, IN_DELETE_SELF],
      ['route', 7, IN_IGNORED],
      // Nothing is left pending for a watch that gets the descriptor later.
      ['add', 0, 7, WATCH],
      ['route', 7, IN_MODIFY]
    ).slice(3), [[], [], 7, [[0, 7]]]);
  });

  it('tells an overflow to every subscriber that holds a watch', function() {
    assert.deepStrictEqual(run(...subscribers(4),
      ['add', 0, 7, WATCH],
      ['add', 1, 7, WATCH],
      ['add', 2, 8, WATCH],
      ['remove', 2, 8],
      ['route', -1, IN_Q_OVERFLOW],
      ['add', 3, 9, WATCH],
      ['route', -1, IN_Q_OVERFLOW]
    ).slice(8), [[[0, -1], [1, -1]], 9, [[0, -1], [1, -1], [3, -1]]]);
  });

  it('stops waiting for the IN_IGNORED the kernel dropped in an overflow', function() {
    assert.deepStrictEqual(run(['subscribe'],
      ['add', 0, 7, WATCH],
      ['add', 0, 8, WATCH],
      ['remove', 0, 7],
      ['removalQueued', 7],
      ['route', -1, IN_Q_OVERFLOW],
      // Its IN_IGNORED never comes, so a watch that gets the descriptor isn't kept waiting for it.
      ['add', 0, 7, WATCH],
      ['route', 7, IN_MODIFY]
    ).slice(5), [[[0, -1]], 7, [[0, 7]]]);
  });

  it('releases the watches of a subscriber that leaves, a few at a time', function() {
    const results = run(...subscribers(2),
      ...[1, 2, 3, 4, 5].map(watch => ['add', 0, watch, WATCH]),
      ['add', 1, 2, WATCH],
      ['add', 1, 4, ROOT_WATCH],
      ['leave', 0, 0],
      // Nothing more for it, though it still holds its watches.
      ['route', 1, IN_MODIFY],
      ['route', 2, IN_MODIFY],
      ['route', -1, IN_Q_OVERFLOW],
      // A watch the kernel removes meanwhile is none of the ones left to release.
      ['route', 3, IN_IGNORED],
      ['leave', 0, 2],
      ['leave', 0, 2],
      ['leave', 0, 2],
      ['unsubscribe', 0],
      ['subscribers'],
      ['route', 4, IN_MOVE_SELF]
    ).slice(9);
    assert.deepStrictEqual(results.slice(0, 5), [{ more: true, unwatched: [] }, [], [[1, FIRST]], [[1, -1]], []]);
    const batches = results.slice(5, 8);
    assert.deepStrictEqual(batches.map(batch => batch.more), [true, false, false]);
    // The other subscriber keeps the kernel's watches of the directories it watches too.
    assert.deepStrictEqual(batches.flatMap(batch => batch.unwatched).sort(), [1, 5]);
    assert.deepStrictEqual(results.slice(8), [null, 1, [[1, FIRST + 1]]]);
  });

  it('keeps track of who watches what through any sequence of changes', function() {
    // Reproducible: the same sequence on every run.
    let seed = 339;
    const random = below => {
      seed = (Math.imul(seed, 1664525) + 1013904223) >>> 0;
      return Math.floor(seed / 2 ** 32 * below);
    };
    const subscriberCount = 5;
    const masks = [WATCH, ROOT_WATCH, IN_CREATE];
    // By kernel descriptor: the descriptor and the events of each subscriber that watches it.
    const watched = new Map();
    const held = subscriber => [...watched.values()].flatMap(members => members.has(subscriber) ?
      [members.get(subscriber).descriptor] : []);
    const expected = (kernelDescriptor, mask) => [...(watched.get(kernelDescriptor) || [])]
      .filter(([, member]) => member.events & mask)
      .map(([subscriber, member]) => [subscriber, member.descriptor])
      .sort(([subscriber], [other]) => subscriber - other);
    const operations = subscribers(subscriberCount);
    // The table starts over on each call, so each step replays the ones before it.
    const step = operation => {
      operations.push(operation);
      return runWith(100, 2 ** 31 - 1, operations).pop();
    };

    for (let i = 0; i < 700; ++i) {
      const subscriber = random(subscriberCount);
      const kernelDescriptor = 1 + random(60);
      const members = watched.get(kernelDescriptor) || new Map();
      const choice = random(10);
      if (choice < 5) {
        const mask = masks[random(masks.length)];
        const descriptor = step(['add', subscriber, kernelDescriptor, mask]);
        const member = members.get(subscriber);
        if (member) {
          assert.strictEqual(descriptor, member.descriptor);
          member.events |= mask;
        } else {
          assert.ok(!held(subscriber).includes(descriptor), `${descriptor} given twice to ${subscriber}`);
          assert.ok(descriptor === kernelDescriptor ? members.size === 0 : descriptor >= 100);
          members.set(subscriber, { descriptor, events: mask });
          watched.set(kernelDescriptor, members);
        }
      } else if (choice < 8 && members.has(subscriber)) {
        const { descriptor } = members.get(subscriber);
        members.delete(subscriber);
        assert.deepStrictEqual(step(['remove', subscriber, descriptor]),
          { kernelDescriptor, last: members.size === 0 });
      } else if (choice === 8) {
        // Deleted: the kernel tells so without being asked.
        assert.deepStrictEqual(step(['route', kernelDescriptor, IN_IGNORED]), expected(kernelDescriptor, ~0));
        watched.delete(kernelDescriptor);
      } else {
        const mask = [IN_MODIFY, IN_CREATE, IN_MOVE_SELF, IN_DELETE_SELF][random(4)];
        assert.deepStrictEqual(step(['route', kernelDescriptor, mask]), expected(kernelDescriptor, mask));
      }
    }
    for (const kernelDescriptor of watched.keys()) {
      assert.deepStrictEqual(step(['route', kernelDescriptor, IN_MODIFY | IN_CREATE]),
        expected(kernelDescriptor, IN_MODIFY | IN_CREATE));
    }
  });

  it('tells a new subscriber nothing about the watches of the one that had its number', function() {
    assert.deepStrictEqual(run(...subscribers(2),
      ['add', 0, 7, WATCH],
      ['add', 1, 8, WATCH],
      // Without leaving first: its watches go with it.
      ['unsubscribe', 0],
      ['subscribe'],
      ['route', 7, IN_MODIFY],
      ['add', 0, 8, WATCH],
      ['route', 8, IN_MODIFY]
    ).slice(5), [0, [], FIRST, [[0, FIRST], [1, 8]]]);
  });
});
