const cp = require('child_process');
const fs = require('fs');
const path = require('path');

function specFiles(directory) {
  return fs.readdirSync(directory)
    .filter(file => /-spec\.(js|ts|mts)$/.test(file))
    .sort()
    .map(file => `${directory}/${file}`);
}

// NSFW_TEST_SUITE=slow|normal runs one suite, so CI can run them in parallel jobs; unset runs both. On Windows, slow
// runs the faults suite. slow-1, slow-2 and slow-3 split the slow suite into parts that take about as long, so CI can
// run those in parallel too.
const suite = process.env.NSFW_TEST_SUITE || 'all';
const slowIndex = 'js/spec/index-slow-spec.js';
const windowsFaults = 'js/spec/win32-faults-spec.js';
const slowParts = [
  ['js/spec/slow/restoration-spec.js'],
  ['js/spec/slow/aliases-spec.js']
];
// The last part takes the rest, so a new spec file runs without being listed.
slowParts.push([slowIndex, ...specFiles('js/spec/slow')
  .filter(file => !slowParts.flat().includes(file))]);
const slowSuites = slowParts.map((_, index) => `slow-${index + 1}`);
if (!['all', 'slow', 'normal', ...slowSuites].includes(suite)) {
  throw new Error(`Unknown NSFW_TEST_SUITE: ${suite}`);
}
const runsSlow = suite !== 'normal';
const runsNormal = suite === 'all' || suite === 'normal';
const slowFiles = slowSuites.includes(suite) ? slowParts[slowSuites.indexOf(suite)] : slowParts.flat();
// NSFW_TEST_PREBUILT=1 runs the normal suite against the binary prebuildify left in prebuilds/ for this platform
// instead of building one. The slow suite always builds its own, which only differs in the NSFW_TEST_SLOW define; on
// Windows, where there is no slow suite, the faults suite builds one with the NSFW_TEST_FAULTS define instead.
const prebuilt = process.env.NSFW_TEST_PREBUILT === '1';

// The specs load js/dist, so they never run against a stale build.
require('./build');
exec('tsc -p js/spec/types');
exec('tsc -p js/spec');
// The release workflow takes the notes of each GitHub release from the changelog with this script.
exec('node --test --test-reporter=dot js/scripts/release-notes-test.js');

// One file at a time: the specs share the mockfs work directory.
function runSpecs(files) {
  cp.execFileSync(process.execPath, [
    '--test', '--test-concurrency=1', '--test-force-exit', '--expose-gc', '--test-reporter=spec', ...files
  ], { stdio: 'inherit' });
}

// The build with test hooks, and the specs that need it.
const testBuild = process.platform === 'win32'
  ? { define: 'NSFW_TEST_FAULTS', files: [windowsFaults] }
  : { define: 'NSFW_TEST_SLOW', files: slowFiles };
// When ran as a npm script we can invoke npm bins such as node-gyp directly
try {
  if (runsSlow) {
    exec('node-gyp rebuild', { env: { ...process.env, [testBuild.define]: 1 } });
    runSpecs(testBuild.files);
  }
} finally {
  // Not left with the test build's hooks. On Windows the install built the addon already. A CI job that runs no
  // normal suite throws the checkout away, so it skips the build.
  if (!prebuilt && (runsSlow || process.platform !== 'win32') && (runsNormal || !process.env.CI)) {
    exec('node-gyp rebuild');
  }
}
if (runsNormal) {
  if (prebuilt) {
    // node-gyp-build loads build/Release first, so a local build would hide the prebuilt binary.
    fs.rmSync('build', { recursive: true, force: true });
    const binary = require('node-gyp-build').path('.');
    console.log(`testing the prebuilt binary ${binary}`);
    if (!binary.startsWith(path.resolve('prebuilds') + path.sep)) {
      throw new Error(`NSFW_TEST_PREBUILT is set, but the addon would load ${binary}`);
    }
  }
  runSpecs(specFiles('js/spec').filter(file => file !== slowIndex && file !== windowsFaults));
}

/**
 * @param {string} commandline ...
 * @param {cp.ExecSyncOptions} options ...
 * @returns {Promise<void>} ...
 */
function exec(commandline, options = {}) {
  cp.execSync(commandline, { stdio: 'inherit', ...options });
}
