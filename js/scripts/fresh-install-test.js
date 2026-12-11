/* eslint-disable no-console */
// Installs the packed package into an empty project without a lockfile, the way a consumer runs `npm install nsfw`,
// so every dependency range resolves to its latest match instead of the versions pinned by pnpm-lock.yaml. Then loads
// the addon and watches a directory, to prove that it works.
// Usage: node js/scripts/fresh-install-test.js prebuilt|source [<tarball>|nsfw@<version>]
// prebuilt expects the binary for this platform packed in prebuilds/ to load without compiling anything, and source
// expects the install script to compile one, as on a platform without a prebuilt binary. The package installed is the
// repository packed with npm pack, or else the tarball given, such as the one the release workflow publishes, or a
// version published on npm.
const cp = require('child_process');
const fs = require('fs');
const os = require('os');
const path = require('path');

const repoRoot = path.resolve(__dirname, '..', '..');
const timeoutMS = 30000;
const expectations = ['prebuilt', 'source'];

// The addon is loaded in a child process: Windows can't delete a loaded nsfw.node, so the parent couldn't clean up.
const run = process.argv[2] === '--watch' ? watch(...process.argv.slice(3)) : main(process.argv[2], process.argv[3]);
run.catch(error => {
  console.error(error);
  process.exit(1);
});

/**
 * @param {string} expected prebuilt or source.
 * @param {string} [packageSpec] A tarball or nsfw@<version>; the repository packed when left out.
 * @returns {Promise<void>} ...
 */
async function main(expected, packageSpec) {
  if (!expectations.includes(expected)) {
    throw new Error(`Usage: node ${path.relative(repoRoot, __filename)} ${expectations.join('|')} ` +
      '[<tarball>|nsfw@<version>]');
  }
  const workDir = fs.mkdtempSync(path.join(os.tmpdir(), 'nsfw-fresh-install-'));
  try {
    const projectDir = path.join(workDir, 'project');
    const watchDir = path.join(workDir, 'watched');
    fs.mkdirSync(projectDir);
    fs.mkdirSync(watchDir);
    console.log(`node ${process.version}, npm ${exec('npm --version', repoRoot).trim()}, project in ${projectDir}`);

    const fromRegistry = Boolean(packageSpec?.startsWith('nsfw@'));
    const tarball = fromRegistry ? null : packageSpec ? copyTarball(packageSpec, projectDir) : packRepository(projectDir);
    const dependency = fromRegistry ? packageSpec.slice('nsfw@'.length) : `file:${tarball}`;
    fs.writeFileSync(path.join(projectDir, 'package.json'), JSON.stringify({
      name: 'nsfw-fresh-install',
      version: '1.0.0',
      private: true,
      dependencies: { nsfw: dependency },
      // npm 12 requires approval to exercise the install script and matches a local tarball by its exact spec.
      allowScripts: { [fromRegistry ? 'nsfw' : dependency]: true },
      ...expected === 'source' && { devDependencies: selectedNodeGyp() }
    }, null, 2));

    exec('npm install --no-package-lock --no-audit --no-fund --foreground-scripts', projectDir, { stdio: 'inherit' });
    if (fs.existsSync(path.join(projectDir, 'package-lock.json'))) {
      throw new Error('npm wrote a lockfile');
    }

    // The timeout also covers a watcher.stop() that never returns, which the child's own timeout can't.
    cp.execFileSync(process.execPath, [__filename, '--watch', expected, projectDir, watchDir], {
      stdio: 'inherit',
      timeout: 4 * timeoutMS
    });
  } finally {
    // A failed cleanup must not hide the result, e.g. a scanner still holding nsfw.node on Windows.
    try {
      fs.rmSync(workDir, { recursive: true, force: true, maxRetries: 5 });
    } catch (error) {
      console.warn(`could not remove ${workDir}: ${error.message}`);
    }
  }
}

/**
 * @param {string} projectDir ...
 * @returns {string} The name of the tarball npm pack wrote there.
 */
function packRepository(projectDir) {
  // The destination goes through the environment, so no path has to be quoted for the shell, and the tarball is
  // the only file in projectDir, so its name doesn't have to be parsed from npm's output.
  exec('npm pack', repoRoot, { stdio: 'inherit', env: { ...process.env, npm_config_pack_destination: projectDir } });
  const tarball = fs.readdirSync(projectDir).find(name => name.endsWith('.tgz'));
  if (!tarball) {
    throw new Error(`npm pack wrote no tarball to ${projectDir}`);
  }
  return tarball;
}

/**
 * @param {string} tarball ...
 * @param {string} projectDir ...
 * @returns {string} The name of its copy in projectDir.
 */
function copyTarball(tarball, projectDir) {
  const name = path.basename(tarball);
  fs.copyFileSync(tarball, path.join(projectDir, name));
  return name;
}

/**
 * Loads nsfw from projectDir, checks where its binary comes from and verifies file events on watchDir.
 * @param {string} expected prebuilt or source.
 * @param {string} projectDir ...
 * @param {string} watchDir ...
 * @returns {Promise<void>} ...
 */
async function watch(expected, projectDir, watchDir) {
  const resolve = request => require.resolve(request, { paths: [projectDir] });
  const nodeAddonApiVersion = require(resolve('node-addon-api/package.json')).version;
  console.log(`installed nsfw ${require(resolve('nsfw/package.json')).version}, node-addon-api ${nodeAddonApiVersion}`);

  const packageDir = path.dirname(resolve('nsfw/package.json'));
  const nodeGypBuild = require(require.resolve('node-gyp-build', { paths: [packageDir] }));
  // Throws when there is neither a build nor a prebuilt binary, because the install script was skipped or failed.
  const binary = nodeGypBuild.path(packageDir);
  console.log(`nsfw loads ${binary}`);
  const built = fs.existsSync(path.join(packageDir, 'build'));
  if (expected === 'prebuilt' && (built || !binary.startsWith(path.join(packageDir, 'prebuilds') + path.sep))) {
    throw new Error('expected the prebuilt binary to load without building one');
  }
  if (expected === 'source' && binary !== path.join(packageDir, 'build', 'Release', 'nsfw.node')) {
    throw new Error('expected the install script to build the binary');
  }

  const nsfw = require(resolve('nsfw'));
  const existingFile = path.join(watchDir, 'existing.txt');
  fs.writeFileSync(existingFile, 'nsfw');

  let onEvent = () => {};
  function expectEvent(matches, change, description) {
    const seen = new Promise(resolvePromise => {
      onEvent = events => {
        if (events.some(matches)) resolvePromise();
      };
    });
    change();
    return withTimeout(seen, `no ${description} event within ${timeoutMS}ms`);
  }

  const nativeFreeBSD = process.platform === 'freebsd' && expected === 'prebuilt';
  if (nativeFreeBSD) delete process.env.NSFW_LINUX_SHARED_INOTIFY;
  const watcher = await nsfw(watchDir, events => onEvent(events), { debounceMS: 100 });
  // The packed FreeBSD addon uses libc inotify. procstat identifies native instances for this process.
  const countNativeInstances = () => {
    const report = cp.execFileSync('/usr/bin/procstat', ['--libxo=json', 'files', String(process.pid)]);
    return JSON.parse(report).procstat.files[process.pid].files.filter(file => file.fd_type === 'inotify').length;
  };
  const initialInstances = nativeFreeBSD ? countNativeInstances() : 0;
  await watcher.start();
  try {
    const isCreation = event => event.action === nsfw.actions.CREATED && event.file === 'created.txt';
    const seenByPeer = Promise.withResolvers();
    const peer = await nsfw(watchDir, events => {
      if (events.some(isCreation)) seenByPeer.resolve();
    }, { debounceMS: 100 });
    await peer.start();
    try {
      if (nativeFreeBSD && countNativeInstances() !== initialInstances + 1) {
        throw new Error('expected two FreeBSD watchers to share one native inotify instance');
      }
      await Promise.all([
        expectEvent(isCreation, () => fs.writeFileSync(path.join(watchDir, 'created.txt'), 'nsfw'), 'creation'),
        withTimeout(seenByPeer.promise, 'the second watcher did not report the creation')
      ]);
    } finally {
      await peer.stop();
    }
    await expectEvent(
      event => event.action === nsfw.actions.MODIFIED && event.file === 'existing.txt',
      () => fs.appendFileSync(existingFile, ' changed'),
      'modification'
    );
    await expectEvent(
      event => event.action === nsfw.actions.RENAMED &&
        event.oldFile === 'existing.txt' && event.newFile === 'renamed.txt',
      () => fs.renameSync(existingFile, path.join(watchDir, 'renamed.txt')),
      'rename'
    );
  } finally {
    await watcher.stop();
  }
  if (nativeFreeBSD && countNativeInstances() !== initialInstances) {
    throw new Error('native FreeBSD inotify instance remained open after the last watcher stopped');
  }
  console.log('fresh install works: the watcher reported creation, modification and rename');
}

/**
 * npm ignores npm_config_node_gyp in dependency install scripts: arborist doesn't pass it on, so @npmcli/run-script
 * points it back at the node-gyp bundled with npm, which for npm 10 predates Visual Studio 2026. That PATH puts the
 * project's node_modules/.bin first, so the project depends on the node-gyp the environment selected and npm runs it.
 * @returns {object} A devDependencies entry for that node-gyp, or nothing when npm_config_node_gyp is unset.
 */
function selectedNodeGyp() {
  if (!process.env.npm_config_node_gyp) {
    return {};
  }
  const packageJson = path.join(path.dirname(process.env.npm_config_node_gyp), '..', 'package.json');
  return { 'node-gyp': require(packageJson).version };
}

/**
 * Runs a command through the shell, which Windows needs to find npm.cmd.
 * @param {string} commandline ...
 * @param {string} cwd ...
 * @param {object} [options] Extra execSync options, such as stdio or env.
 * @returns {string} The standard output, or an empty string when it is inherited.
 */
function exec(commandline, cwd, options = {}) {
  return cp.execSync(commandline, { cwd, encoding: 'utf8', stdio: ['ignore', 'pipe', 'inherit'], ...options }) || '';
}

/**
 * @param {Promise<void>} promise ...
 * @param {string} message ...
 * @returns {Promise<void>} ...
 */
function withTimeout(promise, message) {
  let timer;
  const timeout = new Promise((_, reject) => {
    timer = setTimeout(() => reject(new Error(message)), timeoutMS);
  });
  return Promise.race([promise, timeout]).finally(() => clearTimeout(timer));
}
