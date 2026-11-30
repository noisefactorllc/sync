import assert from 'node:assert/strict';
import { readFile } from 'node:fs/promises';
import path from 'node:path';
import test from 'node:test';
import { fileURLToPath } from 'node:url';

const root = fileURLToPath(new URL('../..', import.meta.url));

// The README states the SDK version this checkout builds in three places.
// From 80ec33b to 83017f5 those claims still said 0.3.0 while
// browser/package.json had moved to 0.3.5, so a shipped claim ran three
// releases stale with no failing check. Every version literal attached to
// the package name must equal the manifest and browser/version.js, so the
// next version bump fails here instead of shipping a stale claim. The
// published sdk-v0.3.0 release reference names its tag, not the package,
// and no match for it is required.
test('README SDK version claims match browser/package.json and version.js', async () => {
  const manifest = JSON.parse(await readFile(path.join(root, 'browser/package.json'), 'utf8'));
  const versionSource = await readFile(path.join(root, 'browser/version.js'), 'utf8');
  const versionExport = /SYNC_SDK_VERSION = '([^']*)'/.exec(versionSource);
  assert.ok(versionExport, 'browser/version.js must define SYNC_SDK_VERSION');
  assert.equal(versionExport[1], manifest.version, 'browser/version.js must agree with browser/package.json');

  const readme = await readFile(path.join(root, 'README.md'), 'utf8');
  const claims = [...readme.matchAll(/@noisefactor\/sync`? `(\d+\.\d+\.\d+)/g)].map((match) => match[1]);
  assert.ok(claims.length >= 3, `expected at least three checkout SDK version claims, found ${claims.length}`);
  for (const claim of claims) {
    assert.equal(claim, manifest.version, 'a README checkout claim names a version the checkout does not build');
  }
});
