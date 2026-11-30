import assert from "node:assert/strict";
import { execFile as execFileCallback } from "node:child_process";
import { mkdtemp, readFile, rm } from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import test from "node:test";
import { promisify } from "node:util";

const execFile = promisify(execFileCallback);
const directory = process.env.SYNC_PACKAGE_DIR;

test("Linux package is a complete conservative amd64 daemon artifact",
     { skip: !directory }, async () => {
  const entries = await (await import("node:fs/promises")).readdir(directory);
  const packages = entries.filter(name => /^Sync-.+-linux-amd64\.deb$/.test(name));
  assert.equal(packages.length, 1);
  const archive = path.join(directory, packages[0]);
  const { stdout: fields } = await execFile("dpkg-deb", ["--field", archive]);
  assert.match(fields, /^Package: noisedeck-sync$/m);
  assert.match(fields, /^Architecture: amd64$/m);
  assert.match(fields, /^Section: video$/m);
  assert.match(fields, /^Priority: optional$/m);
  assert.match(fields, /^Homepage: https:\/\/sync\.noisedeck\.app\/$/m);
  assert.match(fields, /^Depends: .*libssl3t64.*libuv1t64.*v4l2loopback-dkms.*v4l2loopback-utils/m);
  assert.match(fields, /^Suggests: .*avahi-daemon.*pipewire.*wireplumber/m);

  const { stdout: contents } = await execFile("dpkg-deb", ["--contents", archive]);
  for (const expected of [
    "./usr/bin/syncd",
    "./usr/bin/syncctl",
    "./usr/libexec/noisedeck-sync-update",
    "./usr/lib/systemd/system/noisedeck-sync-update.service",
    "./usr/lib/systemd/system/noisedeck-sync-update.timer",
    "./usr/lib/tmpfiles.d/noisedeck-sync-update.conf",
    "./usr/lib/systemd/user/noisedeck-sync.service",
    "./usr/lib/udev/rules.d/70-noisedeck-sync-camera.rules",
    "./usr/share/noisedeck-sync/noisedeck-sync-camera.modprobe",
    "./usr/share/noisedeck-sync/noisedeck-sync-camera.modules-load",
    "./usr/share/noisedeck-sync/apt-key-fingerprint",
    "./usr/share/keyrings/noisedeck-sync-archive-keyring.gpg",
    "./usr/share/icons/hicolor/256x256/apps/noisedeck-sync.png",
    "./usr/share/metainfo/io.noisefactor.sync.metainfo.xml",
    "./usr/share/doc/noisedeck-sync/copyright",
    "./usr/share/doc/noisedeck-sync/Third-Party-Notices.txt",
  ]) assert.match(contents, new RegExp(expected.replace(/[.*+?^${}()|[\]\\]/g, "\\$&")));
  assert.doesNotMatch(contents, / -> |libndi|\.ko(?:\s|$)|\.desktop|autostart|noisedeck\/|browser/i);

  const extraction = await mkdtemp(path.join(os.tmpdir(), "sync-package-test-"));
  try {
    await execFile("dpkg-deb", ["--extract", archive, extraction]);
    const syncd = await execFile("file", [path.join(extraction, "usr/bin/syncd")]);
    const syncctl = await execFile("file", [path.join(extraction, "usr/bin/syncctl")]);
    assert.match(syncd.stdout, /ELF 64-bit LSB.*x86-64/);
    assert.match(syncctl.stdout, /ELF 64-bit LSB.*x86-64/);
    const unit = await readFile(path.join(
      extraction, "usr/lib/systemd/user/noisedeck-sync.service"), "utf8");
    assert.doesNotMatch(unit, /PrivateDevices|DevicePolicy|DeviceAllow/);
    assert.match(unit, /^ProtectSystem=strict$/m);
    assert.match(unit, /^ProtectHome=read-only$/m);
    assert.match(unit,
      /^ReadWritePaths=%h\/\.config\/noisefactor-sync %t\/noisedeck-sync$/m);
    const rule = await readFile(path.join(
      extraction, "usr/lib/udev/rules.d/70-noisedeck-sync-camera.rules"), "utf8");
    assert.doesNotMatch(rule, /SYMLINK/);
    const metainfo = await readFile(path.join(
      extraction, "usr/share/metainfo/io.noisefactor.sync.metainfo.xml"), "utf8");
    assert.match(metainfo, /<component type="generic">/);
    assert.match(metainfo, /<icon type="stock">noisedeck-sync<\/icon>/);
    const icon = await readFile(path.join(
      extraction, "usr/share/icons/hicolor/256x256/apps/noisedeck-sync.png"));
    assert.equal(icon.subarray(0, 8).toString("hex"), "89504e470d0a1a0a");
    assert.equal(icon.readUInt32BE(16), 256);
    assert.equal(icon.readUInt32BE(20), 256);
  } finally {
    await rm(extraction, { recursive: true, force: true });
  }

  const controlRoot = await mkdtemp(path.join(os.tmpdir(), "sync-package-control-"));
  try {
    await execFile("dpkg-deb", ["--control", archive, controlRoot]);
    const scripts = (await Promise.all(["postrm", "prerm"].map(async name => {
      try { return await readFile(path.join(controlRoot, name), "utf8"); }
      catch { return ""; }
    }))).join("\n");
    assert.doesNotMatch(scripts,
      /systemctl\s+(?:start|enable)|modprobe\s+-r|rmmod|v4l2loopback-ctl|curl|wget/);
    assert.match(scripts, /cmp -s/);
  } finally {
    await rm(controlRoot, { recursive: true, force: true });
  }
});

test("Linux package verifier refuses an update helper without its archive keyring",
     { skip: process.platform !== "linux" }, async () => {
  const root = await mkdtemp(path.join(os.tmpdir(), "sync-package-verify-"));
  try {
    const stage = path.join(root, "stage");
    const { chmod, mkdir, writeFile } = await import("node:fs/promises");
    for (const directory of ["DEBIAN", "usr/bin", "usr/libexec"]) {
      await mkdir(path.join(stage, directory), { recursive: true });
    }
    // dpkg-deb refuses to build a package whose control directory mode is
    // outside 0755..0775, and node's mkdir mode is masked by the caller's
    // umask (0700 under umask 077), so the fixture would fail on any host
    // that does not run the runner default umask 022. Set the mode
    // explicitly: the fixture must build under any umask.
    await chmod(stage, 0o755);
    await chmod(path.join(stage, "DEBIAN"), 0o755);
    await writeFile(path.join(stage, "DEBIAN/control"), [
      "Package: noisedeck-sync", "Version: 1.0.0", "Architecture: amd64",
      "Maintainer: Noise Factor <team@noisefactor.io>", "Description: verifier fixture", "",
    ].join("\n"));
    for (const file of ["usr/bin/syncd", "usr/bin/syncctl", "usr/libexec/noisedeck-sync-update"]) {
      await writeFile(path.join(stage, file), "fixture\n", { mode: 0o755 });
    }
    const archive = path.join(root, "fixture.deb");
    await execFile("dpkg-deb", ["--root-owner-group", "--build", stage, archive]);
    await assert.rejects(
      execFile("sh", [path.resolve("scripts/verify-linux-package.sh"), archive, "1.0.0"]),
      error => /update helper without .*noisedeck-sync-archive-keyring\.gpg/.test(error.stderr),
    );
  } finally {
    await rm(root, { recursive: true, force: true });
  }
});
