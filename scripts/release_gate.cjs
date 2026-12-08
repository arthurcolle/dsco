'use strict';
// Release evidence is bound to a commit, not a branch name or an older green run.
const required = {
  'ci.yml': ['build-test (ubuntu-24.04-gcc)', 'build-test (ubuntu-24.04-clang)',
    'build-test (macos-14-clang-arm64)', 'build-test (macos-15-intel-clang-x64)',
    'extended standalone tests', 'sanitizers (asan)', 'sanitizers (ubsan)',
    'static-analysis (clang-tidy)', 'static-analysis (cppcheck)', 'repo hygiene'],
  'security.yml': ['codeql (c-cpp)', 'gitleaks (secret scan)', 'license audit'],
};

module.exports = async function releaseGate({github, context, sha, tag}) {
  if (!/^[a-f0-9]{40}$/.test(sha || '')) throw new Error('Invalid candidate SHA');
  if (!/^v\d+\.\d+\.\d+([.-][0-9A-Za-z.-]+)?$/.test(tag || '')) throw new Error('Invalid release tag');
  const repo = context.repo;
  const fullName = `${repo.owner}/${repo.repo}`;
  const {data: metadata} = await github.rest.repos.get(repo);
  const {data: ref} = await github.rest.git.getRef({...repo, ref: `tags/${tag}`});
  let object = ref.object;
  // Annotated tags may point to other tags; bound dereferencing and fail closed.
  for (let i = 0; object.type === 'tag' && i < 8; i++) {
    const {data} = await github.rest.git.getTag({...repo, tag_sha: object.sha});
    object = data.object;
  }
  if (object.type !== 'commit' || object.sha !== sha) throw new Error('Tag does not match candidate SHA');
  const receipts = [];
  for (const [workflow, names] of Object.entries(required)) {
    const runs = await github.paginate(github.rest.actions.listWorkflowRuns, {
      ...repo, workflow_id: workflow, head_sha: sha, event: 'push',
      branch: metadata.default_branch, per_page: 100,
    });
    const eligible = runs.filter(run => run.head_sha === sha && run.event === 'push' &&
      run.head_branch === metadata.default_branch &&
      run.head_repository?.full_name === fullName && run.path === `.github/workflows/${workflow}`);
    // Never fall back to an older success after a new failed/pending run.
    eligible.sort((a, b) => b.id - a.id);
    const latest = eligible[0];
    if (!latest || latest.status !== 'completed' || latest.conclusion !== 'success') {
      throw new Error(`${workflow}: latest exact-SHA default-branch push run is not successful`);
    }
    const jobs = await github.paginate(github.rest.actions.listJobsForWorkflowRun, {
      ...repo, run_id: latest.id, filter: 'latest', per_page: 100,
    });
    for (const name of names) {
      const matches = jobs.filter(job => job.name === name);
      if (matches.length !== 1 || matches[0].status !== 'completed' || matches[0].conclusion !== 'success') {
        throw new Error(`${workflow}: required job not successful: ${name}`);
      }
    }
    receipts.push({workflow, run_id: latest.id, run_attempt: latest.run_attempt, sha});
  }
  return receipts;
};
module.exports.required = required;
