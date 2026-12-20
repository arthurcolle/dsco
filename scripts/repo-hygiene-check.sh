#!/usr/bin/env bash
# repo-hygiene-check.sh — Repository root allowlist & static artifact guard.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(git -C "$SCRIPT_DIR/.." rev-parse --show-toplevel)"
cd "$ROOT"

fail=0

echo "== Checking top-level tracked allowlist =="
ALLOWED_ROOT=(
  .agents
  .clang-format
  .clang-tidy
  .clangd
  .dir-locals.el
  .dockerignore
  .editorconfig
  .env.example
  .gitattributes
  .github
  .gitignore
  .gitleaksignore
  .markdownlint-cli2.yaml
  .markdownlint.jsonc
  .mcp.json
  .pre-commit-config.yaml
  AGENTS.md
  CHANGELOG.md
  CODE_OF_CONDUCT.md
  CODEOWNERS
  CONTRIBUTING.md
  Dockerfile
  Formula
  LICENSE
  Makefile
  README.md
  SECURITY.md
  bench
  config
  crates
  data
  demos
  docker
  docker-compose.yml
  docs
  evals
  examples
  fixtures
  gsl
  idl
  include
  k8s
  lingo
  npm
  provider_metadata
  schemas
  scripts
  src
  swarm
  tests
  tools
  vendor
  web
)

is_allowed_root() {
  local needle="$1"
  for item in "${ALLOWED_ROOT[@]}"; do
    if [[ "$item" == "$needle" ]]; then
      return 0
    fi
  done
  return 1
}

while IFS= read -r entry; do
  [[ -z "$entry" ]] && continue
  if ! is_allowed_root "$entry"; then
    echo "FAIL: unexpected top-level tracked entry '$entry' (move under docs/, tools/, or scripts/, or update allowlist intentionally)" >&2
    fail=1
  fi
done < <(git ls-files | awk -F/ '{print $1}' | sort -u)

echo "== Checking forbidden tracked artifacts =="
FORBIDDEN_REGEX='(\.DS_Store$|\.(wav|mp4|mov|avi|sqlite|sqlite3|db|elf|dbg|pyc|pyo|o|a)$|\.bak($|\.)|(^|/)\.env($|\.local$)|^(reports|proposals|research)/)'
if forbidden="$(git ls-files | grep -E "$FORBIDDEN_REGEX" | grep -vE '^evals/.*/fixtures/' || true)" && [[ -n "$forbidden" ]]; then
  echo "FAIL: forbidden artifact(s) tracked in git:" >&2
  echo "$forbidden" >&2
  fail=1
fi

echo "== Checking Node ESM scripts syntax =="
if command -v node >/dev/null 2>&1; then
  while IFS= read -r mjs; do
    [[ -z "$mjs" ]] && continue
    if ! node --check "$mjs"; then
      echo "FAIL: node --check failed on $mjs" >&2
      fail=1
    fi
  done < <(git ls-files 'scripts/*.mjs' 'scripts/**/*.mjs')
fi

echo "== Checking key Python test scripts syntax =="
if command -v python3 >/dev/null 2>&1; then
  for py in tests/test_claude_compat.py tests/test_eval_gate.py; do
    if [[ -f "$py" ]]; then
      if ! python3 -m py_compile "$py"; then
        echo "FAIL: py_compile failed on $py" >&2
        fail=1
      fi
    fi
  done
fi

if [[ "$fail" -ne 0 ]]; then
  echo "repo-hygiene-check: FAILED" >&2
  exit 1
fi

echo "repo-hygiene-check: OK"
