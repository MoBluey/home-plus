const assert = require('node:assert/strict');
const cp = require('node:child_process');
const crypto = require('node:crypto');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const test = require('node:test');
const provenance = require('../tools/update-provenance.js');
const gitAvailable = cp.spawnSync('git', ['--version'], { stdio: 'ignore' }).status === 0;

function fixture() {
  const root = fs.mkdtempSync(path.join(os.tmpdir(), 'homeplus-provenance-'));
  const application = path.join(root, 'application');
  const service = path.join(root, 'service');
  const packageDir = path.join(root, 'package');
  for (const dir of [application, service, packageDir]) fs.mkdirSync(dir, { recursive: true });
  fs.writeFileSync(path.join(application, 'homeplus'), 'launcher');
  fs.mkdirSync(path.join(application, '.config', 'pulse'), { recursive: true });
  fs.writeFileSync(path.join(application, '.config', 'pulse', 'cookie'), 'runtime');
  fs.writeFileSync(path.join(application, 'api-token'), 'runtime');
  fs.writeFileSync(path.join(application, 'language'), 'runtime');
  fs.writeFileSync(path.join(service, 'homeplus-service'), 'service');
  fs.writeFileSync(path.join(packageDir, 'packageinfo.json'), 'package');
  fs.mkdirSync(path.join(packageDir, 'cache'));
  fs.writeFileSync(path.join(packageDir, 'cache', 'state'), 'package cache');
  return { root, application, service, packageDir };
}

test('inventory hashes application, service and package payloads, excluding runtime files', () => {
  const f = fixture();
  try {
    const hash = value => crypto.createHash('sha256').update(value).digest('hex');
    assert.deepEqual(provenance.inventory(f.application, f.service, f.packageDir), {
      'application/homeplus': hash('launcher'),
      'service/homeplus-service': hash('service'),
      'package/packageinfo.json': hash('package'),
      'package/cache/state': hash('package cache')
    });
  } finally {
    fs.rmSync(f.root, { recursive: true, force: true });
  }
});

test('validate preserves the schema-one fork identity contract', () => {
  const info = provenance.validate({
    schemaVersion: 1,
    upstream: { repository: 'pbalazaar/home-plus', version: '0.33.0', tag: 'v0.33.0', commit: 'a'.repeat(40) },
    source: { repository: 'MoBluey/home-plus', commit: 'b'.repeat(40), base: 'a'.repeat(40) },
    customised: true,
    customisations: ['service/src/updates.c'],
    updater: true
  });
  assert.equal(info.source.repository, 'MoBluey/home-plus');
  assert.equal(info.customised, true);
  assert.equal(info.updater, true);
  assert.throws(() => provenance.validate({ ...info, source: { ...info.source, commit: 'bad' } }), /commit/);
});

test('capture marks a clean verified native fork checkout as an updater build', {
  skip: gitAvailable ? false : 'git is unavailable in this test image'
}, () => {
  const repo = fs.mkdtempSync(path.join(os.tmpdir(), 'homeplus-capture-'));
  const inherited = {};
  for (const name of ['GITHUB_ACTIONS', 'GITHUB_REPOSITORY', 'GITHUB_SHA',
    'HOMEPLUS_SOURCE_REPOSITORY', 'HOMEPLUS_UPSTREAM_VERSION', 'HOMEPLUS_UPSTREAM_COMMIT']) {
    inherited[name] = process.env[name];
    delete process.env[name];
  }
  try {
    fs.mkdirSync(path.join(repo, 'native'), { recursive: true });
    fs.mkdirSync(path.join(repo, 'service', 'src'), { recursive: true });
    fs.writeFileSync(path.join(repo, 'native', 'appinfo.json'), JSON.stringify({ version: '0.33.0' }));
    fs.writeFileSync(path.join(repo, 'service', 'src', 'updates.c'), 'native updater');
    const run = args => cp.execFileSync('git', ['-C', repo, ...args]);
    run(['init', '-q']); run(['config', 'user.name', 'test']); run(['config', 'user.email', 'test@example.invalid']);
    run(['add', '.']); run(['commit', '-qm', 'verified fork']); run(['remote', 'add', 'origin', 'https://github.com/MoBluey/home-plus.git']);
    run(['tag', 'v0.33.0']);
    const info = provenance.capture(repo);
    assert.equal(info.source.repository, 'MoBluey/home-plus');
    assert.match(info.source.commit, /^[0-9a-f]{40}$/);
    assert.equal(info.upstream.version, '0.33.0');
    assert.match(info.upstream.commit, /^[0-9a-f]{40}$/);
    assert.equal(info.customised, true);
    assert.equal(info.updater, true);
  } finally {
    for (const [name, value] of Object.entries(inherited)) {
      if (value === undefined) delete process.env[name];
      else process.env[name] = value;
    }
    fs.rmSync(repo, { recursive: true, force: true });
  }
});
