// Guards the Ubuntu dependency-install steps in .github/workflows/ci.yml.
// Each step must configure bounded apt acquisition retries and timeouts,
// retry transient update or archive fetch failures with bounded backoff,
// preserve its package list and source cleanup, and propagate the non-zero
// exit status when all attempts fail.
import assert from 'node:assert/strict';
import { spawnSync } from 'node:child_process';
import { chmodSync, mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import test from 'node:test';
import { fileURLToPath } from 'node:url';

const repoRoot = fileURLToPath(new URL('../..', import.meta.url));
const workflowPath = path.join(repoRoot, '.github/workflows/ci.yml');

const EXPECTED_STEPS = new Map([
  ['linux', {
    stepName: 'Install build dependencies',
    timeoutMinutes: 45,
    removesChromeSources: false,
    packages: [
      'build-essential', 'cmake', 'ninja-build', 'pkg-config', 'libssl-dev',
      'libuv1-dev', 'libasound2-dev', 'libjack-jackd2-dev',
      'dpkg-dev', 'file', 'procps', 'jackd2', 'pipewire', 'pipewire-jack', 'jq',
    ],
  }],
  ['linux-arm64', {
    stepName: 'Install build dependencies',
    timeoutMinutes: 45,
    removesChromeSources: false,
    packages: [
      'build-essential', 'cmake', 'ninja-build', 'pkg-config', 'libssl-dev',
      'libuv1-dev', 'libasound2-dev', 'libjack-jackd2-dev',
    ],
  }],
  ['render', {
    stepName: 'Install build dependencies and GL runtime (Linux)',
    timeoutMinutes: 45,
    removesChromeSources: true,
    packages: [
      'build-essential', 'cmake', 'ninja-build', 'pkg-config', 'libssl-dev',
      'libuv1-dev', 'libasound2-dev', 'libjack-jackd2-dev', 'xvfb', 'mesa-utils',
      'libgl1-mesa-dri', 'libegl1', 'libxkbcommon-x11-0', 'libxcb-cursor0',
      'libxcb-icccm4', 'libxcb-keysyms1', 'libxcb-shape0', 'libxcb-randr0',
      'libxcb-render-util0', 'libxcb-xinerama0', 'libxcb-image0',
    ],
  }],
]);

// Parse top-level job blocks and step `run:` scripts from ci.yml without
// adding external YAML parser dependencies.
function parseWorkflowJobs(source) {
  const lines = source.replaceAll('\r\n', '\n').split('\n');
  const jobsStart = lines.findIndex((line) => line === 'jobs:');
  assert.ok(jobsStart >= 0, 'ci.yml must contain a top-level jobs: mapping');

  const jobs = new Map();
  let currentJob = null;
  let inSteps = false;
  let currentStep = null;

  for (let i = jobsStart + 1; i < lines.length; i += 1) {
    const line = lines[i];
    if (/^[a-zA-Z0-9_-]+:/.test(line)) break;

    const jobMatch = line.match(/^  ([a-zA-Z0-9_-]+):\s*$/);
    if (jobMatch) {
      currentJob = { id: jobMatch[1], timeoutMinutes: null, steps: [], rawLines: [] };
      jobs.set(currentJob.id, currentJob);
      inSteps = false;
      currentStep = null;
      continue;
    }
    if (!currentJob) continue;
    currentJob.rawLines.push(line);

    const timeoutMatch = line.match(/^    timeout-minutes:\s*(\d+)\s*$/);
    if (timeoutMatch) currentJob.timeoutMinutes = Number(timeoutMatch[1]);

    if (/^    steps:\s*$/.test(line)) {
      inSteps = true;
      currentStep = null;
      continue;
    }
    if (!inSteps) continue;

    if (/^    [a-zA-Z0-9_-]+:/.test(line)) {
      inSteps = false;
      currentStep = null;
      continue;
    }

    const stepNameMatch = line.match(/^      - name:\s*(.+?)\s*$/);
    if (stepNameMatch) {
      currentStep = { name: stepNameMatch[1], run: null };
      currentJob.steps.push(currentStep);
      continue;
    }
    if (/^      - /.test(line)) {
      currentStep = { name: '(unnamed)', run: null };
      currentJob.steps.push(currentStep);
      continue;
    }
    if (!currentStep) continue;

    const inlineRunMatch = line.match(/^        run:\s*(.+)$/);
    if (inlineRunMatch) {
      const scalar = inlineRunMatch[1].trim();
      if (scalar === '|' || scalar === '|-' || scalar === '|+') {
        const block = [];
        let baseIndent = null;
        while (i + 1 < lines.length) {
          const next = lines[i + 1];
          if (next.trim() === '') {
            block.push('');
            i += 1;
            continue;
          }
          const indentMatch = next.match(/^( +)/);
          const indent = indentMatch ? indentMatch[1].length : 0;
          if (indent <= 8) break;
          if (baseIndent === null) baseIndent = indent;
          block.push(next.slice(baseIndent));
          i += 1;
        }
        currentStep.run = `${block.join('\n').trimEnd()}\n`;
      } else {
        currentStep.run = `${scalar}\n`;
      }
    }
  }

  return jobs;
}

function createStubEnv(t, stepScript, { updateExits = [], installExits = [], defaultUpdateExit = null, defaultInstallExit = null } = {}) {
  const dir = mkdtempSync(path.join(os.tmpdir(), 'sync-ci-apt-test-'));
  t.after(() => rmSync(dir, { recursive: true, force: true }));

  const binDir = path.join(dir, 'bin');
  mkdirSync(binDir, { recursive: true });

  const sudoStub = [
    '#!/bin/sh',
    'set -eu',
    'printf "%s\\n" "$*" >> "$PWD/sudo.log"',
    'kind="other"',
    'if [ "${1:-}" = "rm" ]; then',
    '  kind="rm"',
    'else',
    '  saw_apt=0',
    '  for arg in "$@"; do',
    '    if [ "$saw_apt" -eq 1 ]; then',
    '      case "$arg" in',
    '        update) kind="update"; break ;;',
    '        install) kind="install"; break ;;',
    '      esac',
    '    elif [ "$arg" = "apt-get" ]; then',
    '      saw_apt=1',
    '    fi',
    '  done',
    'fi',
    'n=0',
    'if [ -f "$PWD/count-$kind" ]; then',
    '  IFS= read -r n < "$PWD/count-$kind"',
    'fi',
    'n=$((n + 1))',
    'printf "%s\\n" "$n" > "$PWD/count-$kind"',
    'if [ -f "$PWD/exit-$kind-$n" ]; then',
    '  IFS= read -r code < "$PWD/exit-$kind-$n"',
    '  exit "$code"',
    'fi',
    'if [ -f "$PWD/exit-$kind-default" ]; then',
    '  IFS= read -r code < "$PWD/exit-$kind-default"',
    '  exit "$code"',
    'fi',
    'exit 0',
    '',
  ].join('\n');

  const sleepStub = [
    '#!/bin/sh',
    'set -eu',
    'printf "%s\\n" "$*" >> "$PWD/sleep.log"',
    'exit 0',
    '',
  ].join('\n');

  const sudoPath = path.join(binDir, 'sudo');
  const sleepPath = path.join(binDir, 'sleep');
  writeFileSync(sudoPath, sudoStub, { mode: 0o755 });
  writeFileSync(sleepPath, sleepStub, { mode: 0o755 });
  chmodSync(sudoPath, 0o755);
  chmodSync(sleepPath, 0o755);

  updateExits.forEach((code, idx) => {
    writeFileSync(path.join(dir, `exit-update-${idx + 1}`), `${code}\n`);
  });
  installExits.forEach((code, idx) => {
    writeFileSync(path.join(dir, `exit-install-${idx + 1}`), `${code}\n`);
  });
  if (defaultUpdateExit !== null) {
    writeFileSync(path.join(dir, 'exit-update-default'), `${defaultUpdateExit}\n`);
  }
  if (defaultInstallExit !== null) {
    writeFileSync(path.join(dir, 'exit-install-default'), `${defaultInstallExit}\n`);
  }

  writeFileSync(path.join(dir, 'step.sh'), stepScript.replaceAll('\r\n', '\n'));
  writeFileSync(path.join(dir, 'run-step.sh'), [
    '#!/bin/sh',
    'set -eu',
    'PATH="$PWD/bin:$PATH"',
    'export PATH',
    'exec sh -e "$PWD/step.sh"',
    '',
  ].join('\n'));

  const result = spawnSync('sh', ['run-step.sh'], {
    cwd: dir,
    encoding: 'utf8',
    env: {
      ...process.env,
      MSYS_NO_PATHCONV: '1',
      MSYS2_ARG_CONV_EXCL: '*',
    },
  });

  const readLines = (name) => {
    try {
      return readFileSync(path.join(dir, name), 'utf8')
        .replaceAll('\r\n', '\n')
        .split('\n')
        .filter(Boolean);
    } catch {
      return [];
    }
  };

  return {
    status: result.status,
    stdout: result.stdout,
    stderr: result.stderr,
    sudoCalls: readLines('sudo.log'),
    sleeps: readLines('sleep.log').map((value) => Number(value)),
  };
}

function extractAptOption(commandLine, optionName) {
  const tokens = commandLine.split(/\s+/);
  for (let i = 0; i < tokens.length; i += 1) {
    if (tokens[i] === '-o' && tokens[i + 1]?.startsWith(`${optionName}=`)) {
      return tokens[i + 1].slice(optionName.length + 1);
    }
    if (tokens[i].startsWith(`-o${optionName}=`)) {
      return tokens[i].slice(optionName.length + 3);
    }
  }
  return null;
}

function extractInstalledPackages(commandLine) {
  const tokens = commandLine.split(/\s+/);
  const installIdx = tokens.indexOf('install');
  assert.ok(installIdx >= 0, `expected apt-get install command, saw: ${commandLine}`);
  const packages = [];
  for (let i = installIdx + 1; i < tokens.length; i += 1) {
    const token = tokens[i];
    if (token === '-o') {
      i += 1;
      continue;
    }
    if (token.startsWith('-')) continue;
    packages.push(token);
  }
  return packages;
}

const workflowSource = readFileSync(workflowPath, 'utf8');
const jobs = parseWorkflowJobs(workflowSource);

test('ci.yml covers every Ubuntu apt-get step and preserves deadlines and matrices', () => {
  const aptSteps = [];
  for (const [jobId, job] of jobs) {
    for (const step of job.steps) {
      if (step.run && /\bapt-get\b/.test(step.run)) {
        aptSteps.push([jobId, step.name]);
      }
    }
  }
  assert.deepEqual(
    aptSteps,
    [...EXPECTED_STEPS.entries()].map(([jobId, spec]) => [jobId, spec.stepName]),
  );

  for (const [jobId, spec] of EXPECTED_STEPS) {
    const job = jobs.get(jobId);
    assert.ok(job, `missing job ${jobId}`);
    assert.equal(job.timeoutMinutes, spec.timeoutMinutes, `${jobId} timeout-minutes must stay unchanged`);
  }

  const linuxRaw = jobs.get('linux').rawLines.join('\n');
  for (const entry of ['Release', 'Warnings as errors', 'Address and undefined sanitizers']) {
    assert.match(linuxRaw, new RegExp(`name:\\s*${entry}`), `linux matrix must keep ${entry}`);
  }
  const renderRaw = jobs.get('render').rawLines.join('\n');
  for (const entry of ['macOS', 'Ubuntu 24.04 llvmpipe', 'Windows llvmpipe']) {
    assert.match(renderRaw, new RegExp(`name:\\s*${entry}`), `render matrix must keep ${entry}`);
  }
});

for (const [jobId, spec] of EXPECTED_STEPS) {
  const step = jobs.get(jobId)?.steps.find((entry) => entry.name === spec.stepName);

  test(`${jobId}: first-attempt success passes bounded apt options and exact package list with no sleep`, (t) => {
    assert.ok(step?.run, `missing step ${spec.stepName} in ${jobId}`);
    assert.doesNotMatch(step.run, /--fix-missing/, 'apt install must not use --fix-missing');

    const run = createStubEnv(t, step.run);
    assert.equal(run.status, 0, run.stderr);
    assert.deepEqual(run.sleeps, [], 'first-attempt success must not sleep');

    const rmCalls = run.sudoCalls.filter((line) => line.startsWith('rm '));
    if (spec.removesChromeSources) {
      assert.equal(rmCalls.length, 1, 'render must clean stale google-chrome apt sources once');
      assert.match(rmCalls[0], /\/etc\/apt\/sources\.list\.d\/google-chrome\.list/);
      assert.match(rmCalls[0], /\/etc\/apt\/sources\.list\.d\/google-chrome\.sources/);
    } else {
      assert.equal(rmCalls.length, 0);
    }

    const updateCalls = run.sudoCalls.filter((line) => /\bapt-get\b.*\bupdate\b/.test(line));
    const installCalls = run.sudoCalls.filter((line) => /\bapt-get\b.*\binstall\b/.test(line));
    assert.equal(updateCalls.length, 1);
    assert.equal(installCalls.length, 1);

    for (const cmd of [...updateCalls, ...installCalls]) {
      const retries = Number(extractAptOption(cmd, 'Acquire::Retries'));
      const httpTimeout = Number(extractAptOption(cmd, 'Acquire::http::Timeout'));
      const httpsTimeout = Number(extractAptOption(cmd, 'Acquire::https::Timeout'));
      assert.ok(Number.isInteger(retries) && retries >= 1 && retries <= 10,
        `expected bounded Acquire::Retries on: ${cmd}`);
      assert.ok(Number.isInteger(httpTimeout) && httpTimeout >= 1 && httpTimeout <= 120,
        `expected bounded Acquire::http::Timeout on: ${cmd}`);
      assert.ok(Number.isInteger(httpsTimeout) && httpsTimeout >= 1 && httpsTimeout <= 120,
        `expected bounded Acquire::https::Timeout on: ${cmd}`);
    }

    assert.match(installCalls[0], /\bDEBIAN_FRONTEND=noninteractive\b/);
    assert.match(installCalls[0], /\s-y(\s|$)/);
    assert.match(installCalls[0], /\s--no-install-recommends(\s|$)/);
    assert.deepEqual(extractInstalledPackages(installCalls[0]), spec.packages);
  });

  test(`${jobId}: retries a transient apt-get install failure and succeeds on the next attempt`, (t) => {
    const run = createStubEnv(t, step.run, { installExits: [100, 0] });
    assert.equal(run.status, 0, run.stderr);

    const updateCalls = run.sudoCalls.filter((line) => /\bapt-get\b.*\bupdate\b/.test(line));
    const installCalls = run.sudoCalls.filter((line) => /\bapt-get\b.*\binstall\b/.test(line));
    assert.equal(updateCalls.length, 2);
    assert.equal(installCalls.length, 2);
    assert.equal(run.sleeps.length, 1);
    assert.ok(run.sleeps[0] > 0 && run.sleeps[0] <= 60, `unexpected retry sleep: ${run.sleeps[0]}`);
  });

  test(`${jobId}: retries a transient apt-get update failure without running install on the failed attempt`, (t) => {
    const run = createStubEnv(t, step.run, { updateExits: [100, 0] });
    assert.equal(run.status, 0, run.stderr);

    const updateCalls = run.sudoCalls.filter((line) => /\bapt-get\b.*\bupdate\b/.test(line));
    const installCalls = run.sudoCalls.filter((line) => /\bapt-get\b.*\binstall\b/.test(line));
    assert.equal(updateCalls.length, 2);
    assert.equal(installCalls.length, 1);
    assert.equal(run.sleeps.length, 1);
    assert.ok(run.sleeps[0] > 0 && run.sleeps[0] <= 60);
  });

  test(`${jobId}: stops at the bounded attempt limit and propagates the exact non-zero exit status`, (t) => {
    for (const exitCode of [100, 42]) {
      const run = createStubEnv(t, step.run, { defaultInstallExit: exitCode });
      assert.equal(run.status, exitCode, `expected exit ${exitCode}, saw ${run.status}: ${run.stderr}`);

      const updateCalls = run.sudoCalls.filter((line) => /\bapt-get\b.*\bupdate\b/.test(line));
      const installCalls = run.sudoCalls.filter((line) => /\bapt-get\b.*\binstall\b/.test(line));
      assert.ok(installCalls.length >= 2 && installCalls.length <= 5,
        `expected bounded attempts, saw ${installCalls.length}`);
      assert.equal(updateCalls.length, installCalls.length);
      assert.equal(run.sleeps.length, installCalls.length - 1,
        'must sleep only between attempts, not after the final failed attempt');
      for (const delay of run.sleeps) {
        assert.ok(delay > 0 && delay <= 60, `unexpected backoff delay: ${delay}`);
      }
    }

    const updateFail = createStubEnv(t, step.run, { defaultUpdateExit: 100 });
    assert.equal(updateFail.status, 100, `expected exit 100, saw ${updateFail.status}: ${updateFail.stderr}`);
    const updateCalls = updateFail.sudoCalls.filter((line) => /\bapt-get\b.*\bupdate\b/.test(line));
    const installCalls = updateFail.sudoCalls.filter((line) => /\bapt-get\b.*\binstall\b/.test(line));
    assert.ok(updateCalls.length >= 2 && updateCalls.length <= 5,
      `expected bounded update attempts, saw ${updateCalls.length}`);
    assert.equal(installCalls.length, 0, 'failed update attempts must not invoke install');
    assert.equal(updateFail.sleeps.length, updateCalls.length - 1,
      'must sleep only between update attempts, not after the final failed attempt');
  });
}
