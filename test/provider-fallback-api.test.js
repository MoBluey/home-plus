'use strict';
const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { mockServer, startService, jsonLines } = require('./helpers');

test('an unmatched Prime card keeps its original launch target and only requests details when enabled', async () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'homeplus-provider-'));
  const log = path.join(dir, 'luna.log');
  const id = 'amzn1.dv.gti.12345678-abcd-abcd-abcd-123456789abc';
  fs.writeFileSync(path.join(dir, 'apps.txt'), 'amazon|Prime Video');
  const server = await mockServer((req, url) => {
    if (url.pathname === '/detail/' + id) return { type: 'text/html', body:
      '<title>Prime Video: Northern Lights</title><meta name="description" content="A long winter.">' };
  });
  let service;
  try {
    service = await startService(dir, {
      HOMEPLUS_PREVIEW_RECOMMENDATIONS: 'provider', HOMEPLUS_PREVIEW_HTTPS: server.base,
      HOMEPLUS_PREVIEW_LUNA_LOG: log, HOMEPLUS_PREVIEW_PREFS: '{"topShelfDetails":"off"}'
    });
    const shelf = async () => (await service.call('GET', '/api/featured?app=amazon')).json;
    const before = await shelf();
    assert.equal(before.kind, 'recommendations');
    assert(!before.items[0].overview);
    assert(!server.hits.some(h => h.path.startsWith('/detail/')));
    await service.call('POST', '/api/prefs', { body: { topShelfDetails: 'full' } });
    const item = (await shelf()).items[0];
    assert.equal(item.overview, 'A long winter.');
    assert.equal(item.year, 2025);
    assert.equal(item.name, 'Northern Lights');
    assert.equal(server.hits.filter(h => h.path === '/detail/' + id).length, 1);
    await service.call('POST', '/api/launch', { body: { id: 'amazon', recommendationId: item.id } });
    const launch = jsonLines(log).find(l => l.uri.endsWith('/launch') && l.params.id === 'amazon');
    assert.equal(launch.params.replaceParams.deeplinkingParams.value, 'detail?gti=' + id);
  } finally {
    if (service) await service.stop();
    await server.close();
    fs.rmSync(dir, { recursive: true, force: true });
  }
});
