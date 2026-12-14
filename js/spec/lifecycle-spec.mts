import assert from 'node:assert';
import { spawn } from 'node:child_process';
import { mkdtemp } from 'node:fs/promises';
import os from 'node:os';
import path from 'node:path';
import { describe } from 'node:test';
import { afterEach, beforeEach, it, remove } from './common.js';

describe('Directory watcher lifecycle recovery', function() {
  let directory: string;

  beforeEach(async function() {
    directory = await mkdtemp(path.join(os.tmpdir(), 'nsfw-lifecycle-'));
  });

  afterEach(async function() {
    await remove(directory);
  });

  function runChild(mode: string, env: NodeJS.ProcessEnv = {}, timeoutMS = 20000) {
    return new Promise<{ code: number | null, signal: NodeJS.Signals | null }>((resolve, reject) => {
      const child = spawn(process.execPath, [
        '--expose-gc', path.join(import.meta.dirname, 'lifecycle-child.js'), mode, directory
      ], { stdio: 'inherit', env: { ...process.env, ...env } });
      const timer = setTimeout(() => {
        child.kill();
        reject(new Error(`child process (${mode}) did not exit on its own`));
      }, timeoutMS);
      child.on('error', error => {
        clearTimeout(timer);
        reject(error);
      });
      child.on('exit', (code, signal) => {
        clearTimeout(timer);
        resolve({ code, signal });
      });
    });
  }

  it('runs unawaited lifecycle operations in call order, including after rejected jobs', async function() {
    assert.deepEqual(await runChild('ordered-jobs'), { code: 0, signal: null });
  });

  it('can restart directly inside the error callback and receive events on the new run', async function() {
    assert.deepEqual(await runChild('restart-after-error'), { code: 0, signal: null });
  });

  it('discards an error queued by a run that was explicitly stopped before delivery', async function() {
    assert.deepEqual(await runChild('discard-stopped-error', { UV_THREADPOOL_SIZE: '1' }), { code: 0, signal: null });
  });

  it('tears down workers with pending lifecycle jobs', async function() {
    // 10 workers that each queue 400 jobs on 40 watchers: it once took 16 s on a macOS x64 runner, over the 15 s the
    // child gives a scenario by default.
    assert.deepEqual(await runChild('terminate-queued', {}, 60000), { code: 0, signal: null });
  });

  it('collects errored native watchers and callbacks that capture their own watcher', async function() {
    assert.deepEqual(await runChild('collect-errored'), { code: 0, signal: null });
  });
});
