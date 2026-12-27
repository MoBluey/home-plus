#!/usr/bin/env node
// Finalises the fork update feed metadata after the package and checks pass, then publishes it
// only when the workflow explicitly requests publication. Immutable package assets are never replaced.
'use strict';

const crypto = require('crypto');
const fs = require('fs');
const path = require('path');
const cp = require('child_process');
const { FORK, ID, UPSTREAM, checkoutRepository } = require('./prepare-fork-update');
const MAX_PACKAGE = 128 * 1024 * 1024;

function checkedResult(value, expected) {
  if (!value || value.schemaVersion !== 1 || !value.upstream || !value.source ||
      value.upstream.repository !== UPSTREAM || value.upstream.version !== expected.version ||
      value.upstream.tag !== 'v' + expected.version || value.source.repository !== FORK ||
      value.source.commit !== expected.source || !['ready', 'failed', 'conflict'].includes(value.status)) {
    throw new Error('Unexpected fork result identity');
  }
  for (const commit of [value.source.commit, value.source.base, value.upstream.commit]) {
    if (!/^[0-9a-f]{40}$/.test(commit)) throw new Error('Invalid result commit');
  }
  for (const list of [value.conflicts, value.customisations]) {
    if (!Array.isArray(list) || list.some(item => typeof item !== 'string' || !item || item.includes('..') ||
        item.startsWith('/') || item.includes('\\') || /[\x00-\x1f]/.test(item))) throw new Error('Invalid result paths');
  }
  return {
    schemaVersion: 1, upstream: value.upstream, source: value.source, status: value.status,
    message: String(value.message || '').slice(0, 1000), conflicts: value.conflicts, customisations: value.customisations
  };
}

function finalise(repo, file, expected, passed) {
  let result = checkedResult(JSON.parse(fs.readFileSync(file)), expected);
  if (!passed || result.status === 'conflict') {
    result.status = result.status === 'conflict' ? 'conflict' : 'failed';
    if (!passed && result.status !== 'conflict') result.message = 'Candidate checks failed.';
    fs.writeFileSync(file, JSON.stringify(result, null, 2) + '\n');
    return result;
  }
  const filename = ID + '_' + expected.version + '_all.ipk';
  const packageFile = path.join(repo, 'dist', filename);
  const manifestFile = path.join(repo, 'dist', ID + '.manifest.json');
  if (!fs.existsSync(packageFile) || !fs.existsSync(manifestFile)) throw new Error('Candidate package or manifest is missing');
  const data = fs.readFileSync(packageFile), hash = crypto.createHash('sha256').update(data).digest('hex');
  const manifest = JSON.parse(fs.readFileSync(manifestFile, 'utf8'));
  if (manifest.id !== ID || manifest.version !== expected.version || manifest.ipkUrl !== filename ||
      manifest.ipkSize !== data.length || !manifest.ipkHash || manifest.ipkHash.sha256 !== hash) {
    throw new Error('Candidate package hash/size mismatch');
  }
  const immutableName = ID + '_' + expected.version + '_' + expected.source.slice(0, 12) + '_' + hash.slice(0, 12) + '_all.ipk';
  result.status = 'ready';
  result.message = 'Custom source integrated and all required checks passed.';
  result.artifact = {
    url: 'https://github.com/' + FORK + '/releases/download/upstream-v' + expected.version + '/' + immutableName,
    sha256: hash,
    size: data.length,
    version: expected.version
  };
  fs.writeFileSync(file, JSON.stringify(result, null, 2) + '\n');
  return result;
}

function gh(args, options = {}) {
  return cp.execFileSync('gh', args, { maxBuffer: MAX_PACKAGE, stdio: ['ignore', 'pipe', 'pipe'], ...options });
}

function compareVersions(a, b) {
  const aa = String(a).split('.').map(Number), bb = String(b).split('.').map(Number);
  for (let i = 0; i < 3; i++) if (aa[i] !== bb[i]) return aa[i] - bb[i];
  return 0;
}

function artifact(value, version, source, hash, size) {
  const name = ID + '_' + version + '_' + source.slice(0, 12) + '_' + hash.slice(0, 12) + '_all.ipk';
  const url = 'https://github.com/' + FORK + '/releases/download/upstream-v' + version + '/' + name;
  if (!value || value.version !== version || value.sha256 !== hash || value.size !== size || value.url !== url) {
    throw new Error('Invalid published fork artifact');
  }
  return value;
}

function publishedResult(raw) {
  if (!raw || raw.schemaVersion !== 1 || !raw.upstream || !raw.source || raw.upstream.repository !== UPSTREAM ||
      raw.source.repository !== FORK || !/^\d+\.\d+\.\d+$/.test(raw.upstream.version) ||
      raw.upstream.tag !== 'v' + raw.upstream.version || !['ready', 'failed', 'conflict'].includes(raw.status) ||
      !/^[0-9a-f]{40}$/.test(raw.source.commit || '') || !/^[0-9a-f]{40}$/.test(raw.source.base || '') ||
      !/^[0-9a-f]{40}$/.test(raw.upstream.commit || '') || !Array.isArray(raw.conflicts) || !Array.isArray(raw.customisations)) return null;
  return raw;
}

function publish(repo, file, expected) {
  if (process.env.GITHUB_ACTIONS !== 'true' || process.env.GITHUB_REPOSITORY !== FORK ||
      checkoutRepository(repo, expected.source) !== FORK) throw new Error('Publication must match the trusted fork checkout');
  const raw = JSON.parse(fs.readFileSync(file, 'utf8'));
  const result = checkedResult(raw, expected);
  if (raw.artifact) result.artifact = raw.artifact;
  const tag = 'upstream-v' + result.upstream.version;
  const packageFile = result.artifact && path.join(repo, 'dist', ID + '_' + result.upstream.version + '_all.ipk');
  if (result.artifact) {
    if (!packageFile || !fs.existsSync(packageFile)) throw new Error('Published package is missing');
    const data = fs.readFileSync(packageFile), hash = crypto.createHash('sha256').update(data).digest('hex');
    artifact(result.artifact, result.upstream.version, result.source.commit, hash, data.length);
    const immutableFile = path.join(repo, 'dist', path.basename(result.artifact.url));
    if (fs.existsSync(immutableFile)) {
      if (!fs.readFileSync(immutableFile).equals(data)) throw new Error('Immutable package copy changed');
    } else fs.copyFileSync(packageFile, immutableFile);
  }

  let assets;
  try { assets = JSON.parse(gh(['release', 'view', tag, '--repo', FORK, '--json', 'assets']).toString()).assets; }
  catch (_) {
    gh(['release', 'create', tag, '--repo', FORK, '--target', expected.source, '--title', 'Home+ upstream ' + result.upstream.version,
      '--notes', 'Source-preserving update results for upstream ' + result.upstream.version + '.', '--latest=false']);
    assets = [];
  }

  // Do not move a release pointer backwards, or replace a ready result with a failed/conflict run.
  const resultAsset = assets.find(value => value.name === ID + '.update.json');
  if (resultAsset) {
    try {
      const existing = publishedResult(JSON.parse(gh(['release', 'download', tag, '--repo', FORK, '--pattern', ID + '.update.json', '--output', '-']).toString()));
      if (existing && (compareVersions(existing.upstream.version, result.upstream.version) > 0 ||
          (compareVersions(existing.upstream.version, result.upstream.version) === 0 && existing.status === 'ready' && result.status !== 'ready'))) {
        return existing;
      }
    } catch (_) { /* A corrupt pointer is replaced only after all new identity checks pass. */ }
  }

  if (result.artifact) {
    const name = path.basename(result.artifact.url);
    const existing = assets.find(value => value.name === name);
    if (existing) {
      const downloaded = gh(['release', 'download', tag, '--repo', FORK, '--pattern', name, '--output', '-']);
      if (!downloaded.equals(fs.readFileSync(packageFile))) throw new Error('Refusing to overwrite immutable package');
    } else {
      gh(['release', 'upload', tag, '--repo', FORK, path.join(repo, 'dist', name)]);
    }
  }
  // The small result pointer is switched last, after the immutable package is present and verified.
  gh(['release', 'upload', tag, '--repo', FORK, file, '--clobber']);
  return result;
}

module.exports = { checkedResult, finalise, publish };

if (require.main === module) {
  try {
    const [command, repo, file] = process.argv.slice(2);
    const expected = { version: process.env.EXPECT_VERSION, source: process.env.EXPECT_SOURCE };
    if (command === 'finalise') finalise(repo, file, expected, process.env.CHECKS_PASSED === 'true');
    else if (command === 'publish') publish(repo, file, { version: process.env.EXPECT_VERSION, source: process.env.EXPECT_SOURCE });
    else throw new Error('Expected finalise or publish');
  } catch (error) {
    console.error(error.message);
    process.exitCode = 1;
  }
}
