'use strict';
const {test} = require('node:test');
const assert = require('node:assert/strict');
const gate = require('../scripts/release_gate.cjs');
const sha = 'a'.repeat(40);
function fixture(change = () => {}) {
  const state = {tag: {type: 'commit', sha}, runs: {}, jobs: {}};
  let id = 10;
  for (const [workflow, names] of Object.entries(gate.required)) {
    state.runs[workflow] = [{id, run_attempt: 1, head_sha: sha, event: 'push', head_branch: 'main',
      head_repository: {full_name: 'owner/repo'}, path: `.github/workflows/${workflow}`,
      status: 'completed', conclusion: 'success'}];
    state.jobs[id++] = names.map(name => ({name, status: 'completed', conclusion: 'success'}));
  }
  change(state);
  const github = {rest: {repos: {get: async () => ({data: {default_branch: 'main'}})},
    git: {getRef: async () => ({data: {object: state.tag}}), getTag: async () => ({data: {object: state.target}})},
    actions: {listWorkflowRuns: 'runs', listJobsForWorkflowRun: 'jobs'}},
    paginate: async (endpoint, args) => endpoint === 'runs' ? state.runs[args.workflow_id] : state.jobs[args.run_id]};
  return () => gate({github, context: {repo: {owner: 'owner', repo: 'repo'}}, sha, tag: 'v1.2.3'});
}
test('accepts exact commit evidence', async () => assert.equal((await fixture()()).length, 2));
test('accepts annotated tag', async () => {await fixture(s => {s.target=s.tag; s.tag={type:'tag',sha:'b'.repeat(40)}})();});
for (const [name, change] of Object.entries({
  'missing workflow': s => s.runs['ci.yml']=[],
  'wrong SHA': s => s.runs['ci.yml'][0].head_sha='b'.repeat(40),
  'PR run': s => s.runs['ci.yml'][0].event='pull_request',
  'wrong branch': s => s.runs['ci.yml'][0].head_branch='feature',
  'fork run': s => s.runs['ci.yml'][0].head_repository.full_name='fork/repo',
  'wrong workflow': s => s.runs['ci.yml'][0].path='.github/workflows/fake.yml',
  'failed workflow': s => s.runs['security.yml'][0].conclusion='failure',
  'missing job': s => s.jobs[10].pop(),
  'skipped job': s => s.jobs[10][0].conclusion='skipped',
  'pending job': s => s.jobs[10][0].status='in_progress',
  'duplicate job': s => s.jobs[10].push(s.jobs[10][0]),
  'moved tag': s => s.tag.sha='b'.repeat(40),
  'newer failed run': s => s.runs['ci.yml'].push({...s.runs['ci.yml'][0],id:20,conclusion:'failure'}),
  'newer pending run': s => s.runs['ci.yml'].push({...s.runs['ci.yml'][0],id:20,status:'in_progress'}),
  'tag loop': s => {s.tag={type:'tag',sha:'b'.repeat(40)};s.target=s.tag;},
})) test(`rejects ${name}`, async () => assert.rejects(fixture(change)));
test('API error is fail closed', async () => assert.rejects(() => gate({github:{rest:{repos:{get:async()=>{throw Error('403')}}}},context:{repo:{}},sha,tag:'v1.2.3'})));
test('rejects malformed inputs before API access', async () => {
  await assert.rejects(() => gate({sha:'main',tag:'v1.2.3'}));
  await assert.rejects(() => gate({sha,tag:'x; echo bad'}));
});
