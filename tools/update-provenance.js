// Build-time provenance only. Paths, credentials and Git URLs never ship.
'use strict';

const crypto = require('crypto');
const cp = require('child_process');
const fs = require('fs');
const path = require('path');

const SCHEMA_VERSION = 1;
const UPSTREAM_REPOSITORY = 'pbalazaar/home-plus';
const FORK_REPOSITORY = 'MoBluey/home-plus';
const COMMIT = /^[0-9a-f]{40}$/;
const VERSION = /^\d+\.\d+\.\d+$/;

function repository(value) {
  return typeof value === 'string' && /^[A-Za-z0-9_.-]+\/[A-Za-z0-9_.-]+$/.test(value);
}

function git(repo, args) {
  return cp.execFileSync('git', ['-c', 'safe.directory=' + repo, '-C', repo, ...args], {
    encoding: 'utf8', stdio: ['ignore', 'pipe', 'ignore']
  }).trim();
}

function repositoryFromURL(value) {
  const match = /^(?:https?:\/\/github\.com\/|git@github\.com:)([^/]+\/[^/]+?)(?:\.git)?$/.exec(value || '');
  return match && repository(match[1]) ? match[1] : null;
}

function remoteRepositories(repo) {
  let names;
  try { names = git(repo, ['remote']).split('\n').filter(Boolean); } catch (_) { return []; }
  return names.map(name => {
    try { return repositoryFromURL(git(repo, ['remote', 'get-url', name])); } catch (_) { return null; }
  }).filter(Boolean);
}

function readVersion(repo) {
  try { return JSON.parse(fs.readFileSync(path.join(repo, 'native/appinfo.json'), 'utf8')).version; } catch (_) { return null; }
}

function hasNativeUpdater(repo) {
  return fs.existsSync(path.join(repo, 'service', 'src', 'updates.c')) ||
    fs.existsSync(path.join(repo, 'service', 'updates.c'));
}

function unknown() {
  return {
    schemaVersion: SCHEMA_VERSION,
    upstream: { repository: UPSTREAM_REPOSITORY, version: null, tag: null, commit: null },
    source: { repository: null, commit: null, base: null },
    customised: true,
    customisations: [],
    updater: false
  };
}

function generatedPath(line) {
  const name = line.slice(3);
  return name === 'update-info-build.json' || name === 'com.github.pbalazaar.homeplus.update.json' ||
    name.startsWith('build/') || name.startsWith('dist/') || name.startsWith('native/build/') || name.startsWith('service/build/');
}

function clean(repo) {
  try {
    return git(repo, ['status', '--porcelain', '--untracked-files=normal']).split('\n')
      .filter(Boolean).every(line => generatedPath(line));
  } catch (_) { return false; }
}

function sourceRepository(repo, commit) {
  if (process.env.HOMEPLUS_SOURCE_REPOSITORY) {
    const supplied = process.env.HOMEPLUS_SOURCE_REPOSITORY;
    return repository(supplied) && remoteRepositories(repo).includes(supplied) ? supplied : null;
  }
  if (process.env.GITHUB_ACTIONS === 'true') {
    const identity = process.env.GITHUB_REPOSITORY;
    return repository(identity) && process.env.GITHUB_SHA === commit ? identity : null;
  }
  const remotes = remoteRepositories(repo);
  if (remotes.includes(FORK_REPOSITORY)) return FORK_REPOSITORY;
  const unique = [...new Set(remotes.filter(value => value !== UPSTREAM_REPOSITORY))];
  return unique.length === 1 ? unique[0] : null;
}

function upstreamCommit(repo, version) {
  const supplied = process.env.HOMEPLUS_UPSTREAM_COMMIT;
  if (supplied) {
    try { return COMMIT.test(supplied) && git(repo, ['rev-parse', '--verify', supplied + '^{commit}']) === supplied ? supplied : null; }
    catch (_) { return null; }
  }
  try { return git(repo, ['rev-parse', '--verify', 'v' + version + '^{commit}']); } catch (_) { return null; }
}

function customisations(repo, upstream, source) {
  if (!upstream || source === UPSTREAM_REPOSITORY) return [];
  try { return git(repo, ['diff', '--name-only', upstream, 'HEAD']).split('\n').filter(Boolean); } catch (_) { return []; }
}

function capture(repo) {
  const result = unknown();
  try {
    if (!clean(repo)) return result;
    const commit = git(repo, ['rev-parse', 'HEAD']);
    const source = sourceRepository(repo, commit);
    const version = process.env.HOMEPLUS_UPSTREAM_VERSION || readVersion(repo);
    const upstream = upstreamCommit(repo, version);
    if (!source || !COMMIT.test(commit) || !VERSION.test(version || '') || !upstream) return result;
    result.source = { repository: source, commit, base: upstream };
    result.upstream = { repository: UPSTREAM_REPOSITORY, version, tag: 'v' + version, commit: upstream };
    result.customised = source !== UPSTREAM_REPOSITORY;
    result.customisations = customisations(repo, upstream, source);
    result.updater = hasNativeUpdater(repo);
    return result;
  } catch (_) {
    return result;
  }
}

function validate(info) {
  if (!info || info.schemaVersion !== SCHEMA_VERSION || !info.upstream ||
      info.upstream.repository !== UPSTREAM_REPOSITORY || !info.source ||
      typeof info.customised !== 'boolean' || typeof info.updater !== 'boolean' ||
      !Array.isArray(info.customisations)) throw new Error('Invalid update provenance');
  for (const value of [info.upstream.commit, info.source.commit, info.source.base]) {
    if (value !== null && !COMMIT.test(value)) throw new Error('Invalid provenance commit');
  }
  if (info.source.repository !== null && !repository(info.source.repository)) throw new Error('Invalid provenance repository');
  if (info.upstream.version !== null && (!VERSION.test(info.upstream.version) || info.upstream.tag !== 'v' + info.upstream.version)) {
    throw new Error('Invalid provenance release');
  }
  if (info.source.bases !== undefined) {
    if (!Array.isArray(info.source.bases) || !info.source.bases.length ||
        info.source.bases.some(value => !COMMIT.test(value)) ||
        info.source.bases.some((value, index) => index && value <= info.source.bases[index - 1])) {
      throw new Error('Invalid provenance integration bases');
    }
  }
  for (const name of info.customisations) {
    if (typeof name !== 'string' || !name || name.startsWith('/') || name.includes('..') || name.includes('\\') ||
        /[\x00-\x1f]/.test(name) || name.split('/').some(part => !part || part === '.')) {
      throw new Error('Invalid customisation path');
    }
  }
  const source = { repository: info.source.repository, commit: info.source.commit, base: info.source.base };
  if (info.source.bases !== undefined) source.bases = info.source.bases.slice();
  return {
    schemaVersion: SCHEMA_VERSION,
    upstream: { repository: info.upstream.repository, version: info.upstream.version, tag: info.upstream.tag, commit: info.upstream.commit },
    source,
    customised: info.customised,
    customisations: info.customisations.slice(),
    updater: info.updater
  };
}

function inventory(application, service, packageDir) {
  const hashes = {};
  function walk(dir, prefix, runtime) {
    for (const name of fs.readdirSync(dir).sort()) {
      const key = prefix + '/' + name;
      if (runtime && (name === 'update-info.json' || name === 'api-token' || name === 'language' ||
          name === 'cache' || name === 'data')) continue;
      if (runtime && key === 'application/.config/pulse/cookie') continue;
      const file = path.join(dir, name), stat = fs.lstatSync(file);
      if (stat.isSymbolicLink()) throw new Error('Package payload must not contain symbolic links');
      if (stat.isDirectory()) walk(file, key, runtime);
      else if (stat.isFile()) hashes[key] = crypto.createHash('sha256').update(fs.readFileSync(file)).digest('hex');
      else throw new Error('Package payload must contain regular files');
    }
  }
  walk(application, 'application', true);
  walk(service, 'service', true);
  if (packageDir) walk(packageDir, 'package', false);
  return hashes;
}

module.exports = { FORK_REPOSITORY, UPSTREAM_REPOSITORY, capture, inventory, repository, repositoryFromURL, validate };

if (require.main === module) {
  try {
    const repo = path.dirname(__dirname);
    process.stdout.write(JSON.stringify(capture(repo), null, 2) + '\n');
  } catch (error) {
    console.error(error.message);
    process.exitCode = 1;
  }
}
