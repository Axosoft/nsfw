const assert = require('assert');
const fs = require('fs');
const path = require('path');
const test = require('node:test');
const util = require('util');

/** @import { FileChangeEvent } from '../dist' */
/** @import { TestContext, TestFn, TestOptions } from 'node:test' */

exports.DEBOUNCE = 100;
exports.WORKDIR = path.resolve(__dirname, '../../mockfs');

exports.QUEUE_OVERFLOW = 'Event queue exceeded maxQueuedEvents, events were lost';

/**
 * Keeps JavaScript from taking a native batch while a test produces events.
 * @param {number} ms
 */
exports.blockThread = function(ms) {
  const until = Date.now() + ms;
  while (Date.now() < until) { /* blocks the thread */ }
};

exports.sleep = util.promisify(setTimeout);

// node:test's it() with a timeout of its own, as mocha's this.timeout() gave: --test-timeout would bound every suite
// and every file's process as a whole too. A test that hangs fails by its name instead of running into the CI job's
// timeout.
const TIMEOUT_MS = 120000;
/**
 * @param {string} name
 * @param {TestOptions | TestFn} [options]
 * @param {TestFn} [fn]
 * @returns {Promise<void>}
 */
const it = (name, options, fn) => typeof options === 'function' ?
  test.it(name, { timeout: TIMEOUT_MS }, options) : test.it(name, { timeout: TIMEOUT_MS, ...options }, fn);
exports.it = Object.assign(it, { skip: test.it.skip });

/**
 * The hooks have no timeout by default either, and a watcher that never stops hangs one as surely as a test.
 * @param {typeof test.before} hook
 * @returns {typeof test.before}
 */
function timedHook(hook) {
  return (fn, options) => hook(fn, { timeout: TIMEOUT_MS, ...options });
}
exports.before = timedHook(test.before);
exports.after = timedHook(test.after);
exports.beforeEach = timedHook(test.beforeEach);
exports.afterEach = timedHook(test.afterEach);

/**
 * What read() returns for each descriptor this process holds (Linux), skipping those closed meanwhile.
 * @template T
 * @param {(fd: number) => T} read
 * @returns {T[]}
 */
exports.readDescriptors = function(read) {
  const results = [];
  for (const fd of fs.readdirSync('/proc/self/fd')) {
    try {
      results.push(read(Number(fd)));
    } catch (error) {
      // Closed meanwhile.
      if (/** @type {{ code?: unknown }} */ (error)?.code !== 'ENOENT') throw error;
    }
  }
  return results;
};

// The inotify watches this process holds (Linux).
exports.countInotifyWatches = () => exports.readDescriptors(fd => fs.readFileSync(`/proc/self/fdinfo/${fd}`, 'utf8'))
  .reduce((count, info) => count + (info.match(/^inotify wd:/gm) || []).length, 0);

/**
 * Slow overflow fixtures have one minute to fill the host's queue.
 * @param {TestContext} test
 * @returns {number}
 */
exports.maxQueuedEventsOrSkip = test => {
  const limit = Number(fs.readFileSync('/proc/sys/fs/inotify/max_queued_events', 'utf8'));
  assert.ok(Number.isInteger(limit) && limit >= 0, 'Expected a nonnegative inotify queue limit');
  if (limit === 0) {
    test.skip('The kernel queue cannot retain events for this workload');
    return 0;
  }
  if (limit <= 50000) return limit;
  test.skip('Host queue exceeds the size of the test workload');
  return 0;
};

/**
 * Polls predicate() until it holds or timeout runs out, and returns whether it held.
 * @param {() => unknown} predicate
 * @param {{ timeout: number, interval?: number }} options
 * @returns {Promise<boolean>}
 */
exports.eventually = async function(predicate, { timeout, interval = 25 }) {
  const deadline = Date.now() + timeout;
  while (!(await predicate())) {
    if (Date.now() >= deadline) {
      return false;
    }
    await exports.sleep(interval);
  }
  return true;
};

/**
 * Waits until predicate() holds. A predicate that already holds returns at once.
 * @param {() => unknown} predicate
 * @param {{ timeout?: number, interval?: number, message?: string | (() => string) }} [options]
 * @returns {Promise<void>}
 */
exports.waitUntil = async function(predicate, { timeout = 15000, interval = 25, message = 'Never held' } = {}) {
  if (!(await exports.eventually(predicate, { timeout, interval }))) {
    assert.fail(typeof message === 'function' ? message() : message);
  }
};

/**
 * Waits for one of the events recorded so far to match predicate.
 * @param {readonly FileChangeEvent[]} events
 * @param {(event: FileChangeEvent) => boolean} predicate
 * @param {string} [description]
 * @returns {Promise<void>}
 */
exports.waitForEvent = (events, predicate, description) => exports.waitUntil(() => events.some(predicate),
  { message: () => `No ${description} in ${JSON.stringify(events)}` });

let barriers = 0;

/**
 * Creates a new file in directory and waits for its creation. Events are delivered in order, so once it is
 * reported, so is everything that happened before it.
 * @param {readonly FileChangeEvent[]} events
 * @param {string} directory
 * @returns {Promise<void>}
 */
exports.barrier = async function(events, directory) {
  const file = `barrier-${process.pid}-${barriers++}.file`;
  await fs.promises.writeFile(path.join(directory, file), 'Barrier');
  const { CREATED } = require('../dist').actions;
  await exports.waitForEvent(events, event => event.action === CREATED && event.directory === directory &&
    event.file === file, `creation of ${file}`);
};

/**
 * A later write lands in a different timestamp second, even on filesystems with whole-second precision.
 * @param {fs.PathLike} filePath
 * @returns {Promise<void>}
 */
exports.untilNextSecond = async function(filePath) {
  const { birthtimeMs, mtimeMs } = await fs.promises.stat(filePath);
  const nextSecondMS = (Math.floor(Math.max(birthtimeMs, mtimeMs) / 1000) + 1) * 1000;
  await exports.sleep(Math.max(0, nextSecondMS - Date.now() + 50));
};

/**
 * Waits for the inotify watches this process holds to reach expected (Linux).
 * @param {number} expected
 * @param {number} [tries]
 * @returns {Promise<void>}
 */
exports.watchCountReaches = async function(expected, tries = 100) {
  await exports.waitUntil(() => exports.countInotifyWatches() === expected,
    { timeout: tries * 50, interval: 50,
      message: () => `${exports.countInotifyWatches()} inotify watches, not ${expected}` });
};

/**
 * @param {fs.PathLike} directory
 * @returns {Promise<string | undefined>}
 */
exports.mkdirp = directory => fs.promises.mkdir(directory, { recursive: true });

/**
 * @param {fs.PathLike} target
 * @returns {Promise<void>}
 */
exports.remove = target => fs.promises.rm(target, { recursive: true, force: true });

/**
 * @param {string} file
 * @param {Parameters<typeof fs.promises.writeFile>[1]} data
 * @returns {Promise<void>}
 */
exports.outputFile = async (file, data) => {
  await exports.mkdirp(path.dirname(file));
  await fs.promises.writeFile(file, data);
};
