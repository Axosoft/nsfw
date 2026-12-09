/* eslint-disable no-console */
// Waits until another job of this workflow run uploads an artifact: the test jobs start with the prebuild jobs and
// wait for the binary of their own platform only before the normal suite. Fails as soon as the job that uploads it
// finishes without it, instead of waiting out the timeout.
// Usage: node js/scripts/wait-for-artifact.js <artifact> <job>
// Needs GITHUB_TOKEN with actions: read, and the variables GitHub Actions sets.
const [artifact, job] = process.argv.slice(2);
if (!artifact || !job) {
  throw new Error('Usage: node js/scripts/wait-for-artifact.js <artifact> <job>');
}
const timeoutMS = 20 * 60 * 1000;
// Every test job polls at once, and GITHUB_TOKEN allows 1000 requests an hour per repository.
const intervalMS = 15 * 1000;

const { GITHUB_API_URL, GITHUB_REPOSITORY, GITHUB_RUN_ID, GITHUB_TOKEN } = process.env;
const runURL = `${GITHUB_API_URL}/repos/${GITHUB_REPOSITORY}/actions/runs/${GITHUB_RUN_ID}`;
const deadline = Date.now() + timeoutMS;
const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));

main().catch(error => {
  console.error(error);
  process.exit(1);
});

async function main() {
  for (;;) {
    if ((await get(`${runURL}/artifacts?name=${encodeURIComponent(artifact)}`)).total_count > 0) {
      console.log(`${artifact} is uploaded`);
      return;
    }
    // A job of a workflow that another one calls, as release.yaml calls tests.yaml, is named "<caller job> / <job>".
    const { jobs } = await get(`${runURL}/jobs?filter=latest&per_page=100`);
    const uploader = jobs.find(({ name }) => name === job || name.endsWith(` / ${job}`));
    // Checked again after the job completes: it uploads before it completes, but the listing may lag behind.
    if (uploader?.status === 'completed' &&
      (await get(`${runURL}/artifacts?name=${encodeURIComponent(artifact)}`)).total_count === 0) {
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
 * Retries until the deadline when the request fails, is rate limited (403, 429) or meets a server error, so a passing
 * API hiccup doesn't fail the job; any other status fails it at once.
 * @param {string} url ...
 * @returns {Promise<any>} The JSON response.
 */
async function get(url) {
  for (;;) {
    let failure;
    try {
      const response = await fetch(url, {
        headers: { Accept: 'application/vnd.github+json', Authorization: `Bearer ${GITHUB_TOKEN}` }
      });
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
