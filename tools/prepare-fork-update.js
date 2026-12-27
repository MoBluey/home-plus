#!/usr/bin/env node
// Host-side preparation for a checked fork candidate. It creates an isolated merge checkout;
// it never changes the caller's index, refs or worktree.
'use strict';

const cp = require('child_process');
const fs = require('fs');
const path = require('path');

const ID = 'com.github.pbalazaar.homeplus';
const RESULT = ID + '.update.json';
const UPSTREAM = 'pbalazaar/home-plus';
const FORK = 'MoBluey/home-plus';
const COMMIT = /^[0-9a-f]{40}$/;
const VERSION = /^\d+\.\d+\.\d+$/;

function git(repo, args, input) {
  return cp.execFileSync('git', ['-c', 'safe.directory=' + repo, '-c', 'core.hooksPath=/dev/null', '-C', repo, ...args], {
    input, encoding: 'utf8', maxBuffer: 32 * 1024 * 1024,
    stdio: ['pipe', 'pipe', 'pipe'],
    env: { ...process.env, GIT_CONFIG_COUNT: '0', GIT_CONFIG_NOSYSTEM: '1', GIT_CONFIG_GLOBAL: '/dev/null', GIT_NO_REPLACE_OBJECTS: '1',
      GIT_AUTHOR_NAME: 'Home+ update builder', GIT_AUTHOR_EMAIL: 'builder@invalid',
      GIT_COMMITTER_NAME: 'Home+ update builder', GIT_COMMITTER_EMAIL: 'builder@invalid' }
  }).trim();
}

function revision(repo, ref) {
  if (typeof ref !== 'string' || !/^[A-Za-z0-9][A-Za-z0-9._/-]*$/.test(ref) || ref.includes('..')) throw new Error('Invalid Git ref');
  const value = git(repo, ['rev-parse', '--verify', ref + '^{commit}']);
  if (!COMMIT.test(value)) throw new Error('Invalid Git revision');
  return value;
}

function repository(value) { return typeof value === 'string' && /^[A-Za-z0-9_.-]+\/[A-Za-z0-9_.-]+$/.test(value); }
function repositoryFromURL(value) {
  const match = /^(?:https?:\/\/github\.com\/|git@github\.com:)([^/]+\/[^/]+?)(?:\.git)?$/.exec(value || '');
  return match && repository(match[1]) ? match[1] : null;
}
function checkoutRepository(repo, source) {
  const names = git(repo, ['remote']).split('\n').filter(Boolean);
  const matches = names.map(name => {
    try { return repositoryFromURL(git(repo, ['remote', 'get-url', name])); } catch (_) { return null; }
  }).filter(Boolean).filter(name => name === FORK);
  if (matches.length !== 1 || revision(repo, 'HEAD') !== source) throw new Error('Checkout does not match the verified fork identity');
  return matches[0];
}
function customisations(repo, upstream, candidate) {
  return git(repo, ['diff', '--name-only', upstream, candidate]).split('\n').filter(Boolean);
}
function writeJSON(file, value) { fs.writeFileSync(file, JSON.stringify(value, null, 2) + '\n'); }

function prepare(options) {
  const { repo, destination, version, sourceRepository, upstreamRepository = UPSTREAM } = options;
  if (sourceRepository !== FORK || upstreamRepository !== UPSTREAM || !VERSION.test(version) || options.upstream !== 'v' + version) {
    throw new Error('Invalid fork or upstream release identity');
  }
  if (!path.isAbsolute(repo) || !path.isAbsolute(destination) || fs.existsSync(destination)) {
    throw new Error('Repository and destination must be absolute; destination must not exist');
  }
  const relative = path.relative(fs.realpathSync(repo), path.join(fs.realpathSync(path.dirname(destination)), path.basename(destination)));
  if (!relative.startsWith('..' + path.sep) && relative !== '..' && !path.isAbsolute(relative)) {
    throw new Error('Candidate must be outside the source repository');
  }
  const source = revision(repo, options.source), upstream = revision(repo, options.upstream);
  if (checkoutRepository(repo, source) !== sourceRepository) throw new Error('Source repository does not match the verified fork identity');
  const bases = git(repo, ['merge-base', '--all', source, upstream]).split('\n').filter(Boolean).sort();
  if (!bases.length) throw new Error('Source and upstream have no common integration base');
  const app = JSON.parse(git(repo, ['show', upstream + ':native/appinfo.json']));
  if (app.version !== version) throw new Error('Upstream package version does not match release');

  git(repo, ['clone', '--quiet', '--no-checkout', '--no-hardlinks', '--', repo, destination]);
  git(destination, ['checkout', '--quiet', '--detach', upstream]);
  const result = {
    schemaVersion: 1,
    upstream: { repository: UPSTREAM, version, tag: 'v' + version, commit: upstream },
    source: { repository: FORK, commit: source, base: bases[0], bases },
    status: 'failed', message: 'Candidate checks have not completed.', conflicts: [], customisations: []
  };
  try {
    git(destination, ['merge', '--no-commit', '--no-ff', source]);
  } catch (error) {
    const conflicts = git(destination, ['diff', '--name-only', '--diff-filter=U']).split('\n').filter(Boolean);
    if (!conflicts.length) throw error;
    result.status = 'conflict'; result.message = 'Tracked fork source conflicts with this upstream release.'; result.conflicts = conflicts;
    result.customisations = customisations(repo, bases[0], source);
    writeJSON(path.join(destination, RESULT), result);
    return result;
  }
  const mergedTree = git(destination, ['write-tree']);
  const candidate = git(destination, ['commit-tree', mergedTree, '-p', upstream, '-p', source], 'Checked fork update candidate\n');
  git(destination, ['reset', '--quiet', '--hard', candidate]);
  result.customisations = customisations(destination, upstream, candidate);
  const info = {
    schemaVersion: 1,
    upstream: result.upstream,
    source: result.source,
    customised: true,
    customisations: result.customisations,
    updater: true
  };
  writeJSON(path.join(destination, 'update-info-build.json'), info);
  writeJSON(path.join(destination, RESULT), result);
  return result;
}

function sameCandidate(previous, source, upstream, sourceRepository = FORK) {
  return sourceRepository === FORK && previous && previous.schemaVersion === 1 &&
    ['ready', 'failed', 'conflict'].includes(previous.status) && previous.source && previous.source.repository === FORK &&
    previous.source.commit === source && previous.upstream && previous.upstream.repository === UPSTREAM &&
    previous.upstream.commit === upstream;
}

module.exports = { FORK, ID, RESULT, UPSTREAM, checkoutRepository, customisations, prepare, sameCandidate };

if (require.main === module) {
  try {
    const [command, ...values] = process.argv.slice(2);
    if (command !== 'prepare') throw new Error('Usage: prepare-fork-update.js prepare <repo> <destination> <source-ref> <version> <fork-owner/repo>');
    const [repo, destination, source, version, sourceRepository] = values;
    console.log(JSON.stringify(prepare({ repo, destination, source, version, sourceRepository, upstream: 'v' + version })));
  } catch (error) {
    console.error(error.message);
    process.exitCode = 1;
  }
}
