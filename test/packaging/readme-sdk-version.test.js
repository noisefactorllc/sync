import assert from 'node:assert/strict';
import { readFile } from 'node:fs/promises';
import path from 'node:path';
import test from 'node:test';
import { fileURLToPath } from 'node:url';

const root = fileURLToPath(new URL('../..', import.meta.url));

// The README states the SDK version this checkout builds. A shipped claim
// has run stale across released versions before, with no failing check, so
// every version literal attached to the package name must equal the
// manifest and browser/version.js; the next version bump then fails here
// instead of shipping a stale claim. A published sdk release reference
// names its tag, not the package, and no match for it is required.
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
