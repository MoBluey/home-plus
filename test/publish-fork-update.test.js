const assert = require('node:assert/strict');
const cp = require('node:child_process');
const crypto = require('node:crypto');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const test = require('node:test');
const { publish } = require('../tools/publish-fork-update');
const { ID, FORK, UPSTREAM } = require('../tools/prepare-fork-update');

const gitAvailable = cp.spawnSync('git', ['--version'], { stdio: 'ignore' }).status === 0;

test('publisher uploads exact immutable package names and rechecks large existing assets', {
  skip: gitAvailable ? false : 'git is unavailable in this test image'
}, () => {
  const root = fs.mkdtempSync(path.join(os.tmpdir(), 'homeplus-publish-'));
  const repo = path.join(root, 'repo');
  const bin = path.join(root, 'bin');
  const saved = Object.fromEntries(['PATH', 'GITHUB_ACTIONS', 'GITHUB_REPOSITORY', 'FAKE_LOG', 'FAKE_PACKAGE',
    'FAKE_IMMUTABLE', 'FAKE_MODE'].map(name => [name, process.env[name]]));
  try {
    fs.mkdirSync(path.join(repo, 'dist'), { recursive: true });
    fs.mkdirSync(bin);
    cp.execFileSync('git', ['init', '-q', repo]);
    cp.execFileSync('git', ['-C', repo, 'config', 'user.name', 'test']);
    cp.execFileSync('git', ['-C', repo, 'config', 'user.email', '[EMAIL_lkc64s]']);
    fs.writeFileSync(path.join(repo, 'marker'), 'candidate');
    cp.execFileSync('git', ['-C', repo, 'add', 'marker']);
    cp.execFileSync('git', ['-C', repo, 'commit', '-qm', 'candidate']);
    cp.execFileSync('git', ['-C', repo, 'remote', 'add', 'origin', 'https://github.com/MoBluey/home-plus.git']);
    const source = cp.execFileSync('git', ['-C', repo, 'rev-parse', 'HEAD'], { encoding: 'utf8' }).trim();
    const packageFile = path.join(repo, 'dist', `${ID}_0.33.0_all.ipk`);
    const packageData = Buffer.alloc(2 * 1024 * 1024 + 17, 0x5a);
    fs.writeFileSync(packageFile, packageData);
    const hash = crypto.createHash('sha256').update(packageData).digest('hex');
    const immutable = `${ID}_0.33.0_${source.slice(0, 12)}_${hash.slice(0, 12)}_all.ipk`;
    const resultFile = path.join(repo, `${ID}.update.json`);
    fs.writeFileSync(resultFile, JSON.stringify({
      schemaVersion: 1,
      upstream: { repository: UPSTREAM, version: '0.33.0', tag: 'v0.33.0', commit: 'a'.repeat(40) },
      source: { repository: FORK, commit: source, base: 'b'.repeat(40) },
      status: 'ready', message: 'ready', conflicts: [], customisations: [],
      artifact: {
        url: `https://github.com/${FORK}/releases/download/upstream-v0.33.0/${immutable}`,
        sha256: hash, size: packageData.length, version: '0.33.0'
      }
    }));
    fs.writeFileSync(path.join(bin, 'gh'), `#!/usr/bin/env node
const fs = require('fs');
const args = process.argv.slice(2);
fs.appendFileSync(process.env.FAKE_LOG, JSON.stringify(args) + '\\n');
if (args[0] === 'release' && args[1] === 'view') {
  process.stdout.write(JSON.stringify(process.env.FAKE_MODE === 'existing' ?
    { assets: [{ name: process.env.FAKE_IMMUTABLE }] } : { assets: [] }));
} else if (args[0] === 'release' && args[1] === 'download') {
  process.stdout.write(fs.readFileSync(process.env.FAKE_PACKAGE));
}
`);
    fs.chmodSync(path.join(bin, 'gh'), 0o755);
    const log = path.join(root, 'gh.log');
    Object.assign(process.env, {
      PATH: `${bin}:${saved.PATH}`,
      GITHUB_ACTIONS: 'true', GITHUB_REPOSITORY: FORK,
      FAKE_LOG: log, FAKE_PACKAGE: packageFile, FAKE_IMMUTABLE: immutable, FAKE_MODE: 'empty'
    });

    publish(repo, resultFile, { version: '0.33.0', source });
    const first = fs.readFileSync(log, 'utf8').trim().split('\n').map(JSON.parse);
    const firstUploads = first.filter(args => args[0] === 'release' && args[1] === 'upload');
    assert(firstUploads.some(args => args.includes(path.join(repo, 'dist', immutable))));
    assert(firstUploads.some(args => args.includes(resultFile)));

    process.env.FAKE_MODE = 'existing';
    publish(repo, resultFile, { version: '0.33.0', source });
    const all = fs.readFileSync(log, 'utf8').trim().split('\n').map(JSON.parse);
    const packageUploads = all.filter(args => args[0] === 'release' && args[1] === 'upload' &&
      args.includes(path.join(repo, 'dist', immutable)));
    assert.equal(packageUploads.length, 1);
    const downloads = all.filter(args => args[0] === 'release' && args[1] === 'download' && args.includes(immutable));
    assert.equal(downloads.length, 1);
  } finally {
    for (const [name, value] of Object.entries(saved)) {
      if (value === undefined) delete process.env[name];
      else process.env[name] = value;
    }
    fs.rmSync(root, { recursive: true, force: true });
  }
});
