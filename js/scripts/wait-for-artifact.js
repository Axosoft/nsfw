/* eslint-disable no-console */
// Downloads a prebuild as soon as its job uploads it, while prebuilds for other platforms may still be running.
// Usage: node js/scripts/wait-for-artifact.js <artifact> <job> <destination>
// Needs GITHUB_TOKEN with actions: read, and the variables GitHub Actions sets.
const { execFileSync } = require('node:child_process');
const { createHash } = require('node:crypto');
const fs = require('node:fs/promises');
const os = require('node:os');
const path = require('node:path');

const [artifact, job, destination] = process.argv.slice(2);
if (!artifact || !job || !destination) {
  throw new Error('Usage: node js/scripts/wait-for-artifact.js <artifact> <job> <destination>');
}
const timeoutMS = 20 * 60 * 1000;
// Every test job polls at once, and GITHUB_TOKEN allows 1000 requests an hour per repository.
const intervalMS = 15 * 1000;

const { GITHUB_API_URL, GITHUB_REPOSITORY, GITHUB_RUN_ID, GITHUB_TOKEN } = process.env;
const actionsURL = `${GITHUB_API_URL}/repos/${GITHUB_REPOSITORY}/actions`;
const runURL = `${actionsURL}/runs/${GITHUB_RUN_ID}`;
const artifactsURL = `${runURL}/artifacts?name=${encodeURIComponent(artifact)}`;
const headers = { Accept: 'application/vnd.github+json', Authorization: `Bearer ${GITHUB_TOKEN}` };
const deadline = Date.now() + timeoutMS;
const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));

main().catch(error => {
  console.error(error);
  process.exit(1);
});

async function main() {
  const { id, digest } = await waitForArtifact();
  const archive = await downloadArtifact(id);
  if (`sha256:${createHash('sha256').update(archive).digest('hex')}` !== digest) {
    throw new Error(`SHA-256 mismatch for ${artifact}`);
  }

  const tempDir = await fs.mkdtemp(path.join(os.tmpdir(), 'nsfw-artifact-'));
  try {
    const zip = path.join(tempDir, 'artifact.zip');
    await fs.writeFile(zip, archive);
    await fs.mkdir(destination, { recursive: true });
    if (process.platform === 'win32') {
      execFileSync('tar.exe', ['-xf', zip, '-C', destination], { stdio: 'inherit' });
    } else {
      execFileSync('unzip', ['-oq', zip, '-d', destination], { stdio: 'inherit' });
    }
  } finally {
    await fs.rm(tempDir, { recursive: true, force: true });
  }
  console.log(`Downloaded and verified ${artifact}`);
}

async function waitForArtifact() {
  for (;;) {
    const { artifacts } = await get(artifactsURL);
    if (artifacts.length) return artifacts[0];
    // A job of a workflow that another one calls, as release.yaml calls tests.yaml, is named "<caller job> / <job>".
    const { jobs } = await get(`${runURL}/jobs?filter=latest&per_page=100`);
    const uploader = jobs.find(({ name }) => name === job || name.endsWith(` / ${job}`));
    // Checked again after the job completes: it uploads before it completes, but the listing may lag behind.
    if (uploader?.status === 'completed') {
      const { artifacts } = await get(artifactsURL);
      if (artifacts.length) return artifacts[0];
      throw new Error(`${uploader.name} finished (${uploader.conclusion}) without uploading ${artifact}`);
    }
    if (Date.now() >= deadline) {
      throw new Error(`${artifact} not uploaded after ${timeoutMS / 60000} minutes`);
    }
    console.log(`waiting for ${job} to upload ${artifact} (${uploader ? uploader.status : 'not started'})`);
    await sleep(intervalMS);
  }
}

/**
 * A newly listed artifact can briefly return 404 on download.
 * @param {number} id The artifact ID from the workflow run's listing.
 * @returns {Promise<Buffer>} The downloaded ZIP.
 */
async function downloadArtifact(id) {
  for (const delay of [0, 5000, 15000]) {
    if (delay > 0) {
      console.log(`${artifact} is listed but returned HTTP 404. Retrying in ${delay / 1000}s.`);
      await sleep(delay);
    }
    const response = await fetch(`${actionsURL}/artifacts/${id}/zip`, { headers, signal: AbortSignal.timeout(60000) });
    if (response.ok) return Buffer.from(await response.arrayBuffer());
    await response.body?.cancel();
    if (response.status !== 404) throw new Error(`Downloading ${artifact} failed with HTTP ${response.status}`);
  }
  throw new Error(`Downloading ${artifact} still returned HTTP 404 after 3 attempts`);
}

/**
 * Retries until the deadline when the request fails, is rate limited (403, 429) or meets a server error, so a passing
 * API hiccup doesn't fail the job; any other status fails it at once.
 * @param {string} url ...
 * @returns {Promise<any>} The JSON response.
 */
async function get(url) {
  for (;;) {
    let failure;
    try {
      const response = await fetch(url, { headers });
      if (response.ok) {
        return await response.json();
      }
      failure = `${response.status} ${await response.text()}`;
      if (![403, 429].includes(response.status) && response.status < 500) {
        throw new Error(`GET ${url}: ${failure}`);
      }
    } catch (error) {
      // fetch() rejects with a TypeError on a network failure.
      if (!(error instanceof TypeError)) {
        throw error;
      }
      failure = error.message;
    }
    if (Date.now() >= deadline) {
      throw new Error(`GET ${url}: ${failure}`);
    }
    console.log(`GET ${url} failed, retrying: ${failure}`);
    await sleep(intervalMS);
  }
}
