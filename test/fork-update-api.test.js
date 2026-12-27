'use strict';
const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { mockServer, startService, until } = require('./helpers');
const { inventory } = require('../tools/update-provenance');
const { id, version } = require('../native/appinfo.json');

test('fork updates require a fresh matching release, intact installation and explicit consent', async () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'homeplus-fork-'));
  const app = path.join(dir, 'app'), svc = path.join(dir, 'service'), pkg = path.join(dir, 'package');
  for (const folder of [app, svc, pkg]) fs.mkdirSync(folder);
  fs.writeFileSync(path.join(dir, 'apps.txt'), 'netflix|Netflix');
  fs.writeFileSync(path.join(app, 'homeplus'), 'launcher');
  fs.writeFileSync(path.join(svc, 'homeplus-service'), 'service');
  fs.writeFileSync(path.join(pkg, 'packageinfo.json'), '{}');
  const source = { repository: 'MoBluey/home-plus', commit: 'a'.repeat(40), base: 'b'.repeat(40) };
  const upstream = v => ({ repository: 'pbalazaar/home-plus', tag: 'v' + v, version: v, commit: 'c'.repeat(40) });
  const common = { schemaVersion: 1, source, customisations: ['native/appinfo.json'] };
  fs.writeFileSync(path.join(app, 'update-info.json'), JSON.stringify({
    ...common, upstream: upstream(version), fileHashes: inventory(app, svc, pkg), customised: true, updater: true
  }));
  const next = '99.0.0', hash = 'd'.repeat(64);
  const root = '/MoBluey/home-plus/releases/download/upstream-v' + next + '/';
  const name = id + '_' + next + '_' + source.commit.slice(0, 12) + '_' + hash.slice(0, 12) + '_all.ipk';
  const result = { ...common, upstream: upstream(next), status: 'ready', conflicts: [],
    artifact: { version: next, sha256: hash, size: 12, url: 'https://github.com' + root + name } };
  let redirect = '', downloads = 0;
  const github = await mockServer((req, url) => {
    if (url.pathname === root + id + '.update.json')
      return redirect ? { status: 302, headers: { Location: redirect } } : { json: result };
    if (url.pathname === '/repos/pbalazaar/home-plus/git/ref/tags/v' + next)
      return { json: { object: { type: 'tag', sha: 'e'.repeat(40) } } };
    if (url.pathname === '/repos/pbalazaar/home-plus/git/tags/' + 'e'.repeat(40))
      return { json: { object: { type: 'commit', sha: 'c'.repeat(40) } } };
    if (url.pathname === root + name) {
      downloads++;
      return { body: 'invalid data' }; // correct length, wrong SHA-256
    }
  });
  let service;
  try {
    service = await startService(dir, {
      HOMEPLUS_APP_DIR: app, HOMEPLUS_SERVICE_DIR: svc, HOMEPLUS_PACKAGE_DIR: pkg,
      HOMEPLUS_PREVIEW_UPDATES: 'ready', HOMEPLUS_PREVIEW_HTTPS: github.base,
      HOMEPLUS_INITD_DIR: path.join(dir, 'init.d'), HOMEPLUS_DEFAULT_HOME_DIR: path.join(dir, 'home-state'),
      HOMEPLUS_INPUTHOOK_BINDS: path.join(dir, 'keys.json')
    });
    const state = async () => (await service.call('GET', '/api/updates')).json;
    const action = body => service.call('POST', '/api/updates', { body });
    const check = async () => {
      assert.equal((await action({ action: 'check' })).json.phase, 'checking');
      await until(async () => (await state()).phase === 'ready');
      return state();
    };
    const install = s => action({ action: 'installPreserved', version: next, confirmation: s.confirmation });
    let current = await check();
    assert.equal(current.canInstallPreserved, true, current.message);
    assert.match(current.confirmation, /^[a-f0-9]{64}$/);
    assert.equal(downloads, 0);
    assert.equal((await install({})).status, 500);
    await action({ action: 'keep', version: next });
    assert.equal((await install(current)).status, 500);
    current = await check();
    result.status = 'conflict';
    assert.equal((await install(current)).json.phase, 'installing');
    await until(async () => (await state()).phase === 'error');
    assert.equal(downloads, 0);
    assert.equal((await install(current)).status, 500);
    const conflict = await check();
    assert.equal(conflict.canInstallPreserved, false);
    assert.match(conflict.message, /conflict/);
    result.status = 'ready';
    redirect = 'https://example.org/untrusted';
    assert.equal((await check()).canInstallPreserved, false);
    assert(!github.hits.some(hit => hit.path === '/untrusted'));
    redirect = '';
    result.upstream.commit = 'f'.repeat(40);
    assert.equal((await check()).canInstallPreserved, false);
    result.upstream = upstream(next);
    current = await check();
    fs.writeFileSync(path.join(app, 'homeplus'), 'changed');
    assert.equal((await install(current)).json.phase, 'installing');
    await until(async () => (await state()).phase === 'error');
    assert.equal(downloads, 0);
    fs.writeFileSync(path.join(app, 'homeplus'), 'launcher');
    current = await check();
    assert.equal((await install(current)).json.phase, 'installing');
    await until(async () => (await state()).phase === 'error');
    assert.equal(downloads, 1);
    assert.equal((await state()).confirmation, undefined);
    assert(!fs.readdirSync(path.join(dir, 'config')).some(f => f.startsWith('update-')));
  } finally {
    if (service) await service.stop();
    await github.close();
    fs.rmSync(dir, { recursive: true, force: true });
  }
});
