#!/usr/bin/env bash
# Deploy the book server: check out a pushed ref on the server, update the
# venv and systemd unit if they changed, restart, and wait for /api/health.
#
#   server/deploy.sh            # deploy origin/main
#   server/deploy.sh my-branch  # deploy a pushed branch (to test a PR)
#   server/deploy.sh 1a2b3c4    # deploy (or roll back to) a commit
#
# Set DEPLOY_HOST (e.g. root@nas), or put DEPLOY_HOST=... in
# server/deploy.local (git-ignored). The server needs a clone of this repo
# at DEPLOY_DIR (default /opt/m5paper-reader); see server/README.md.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
if [ -f "$here/deploy.local" ]; then . "$here/deploy.local"; fi
: "${DEPLOY_HOST:?set DEPLOY_HOST (e.g. root@nas) or put it in server/deploy.local}"
DEPLOY_DIR=${DEPLOY_DIR:-/opt/m5paper-reader}
ref=${1:-main}

# Warn when deploying a local branch that has commits the server can't see.
if git -C "$here" rev-parse -q --verify "refs/heads/$ref" >/dev/null &&
   [ "$(git -C "$here" rev-parse "$ref")" != "$(git -C "$here" rev-parse -q --verify "origin/$ref" || true)" ]; then
  echo "warning: local $ref differs from origin/$ref; deploying origin/$ref (push first?)" >&2
fi

ssh "$DEPLOY_HOST" bash -s -- "$DEPLOY_DIR" "$ref" <<'REMOTE'
set -euo pipefail
dir=$1 ref=$2
unit=m5paper-reader.service
cd "$dir"

if [ -n "$(git status --porcelain --untracked-files=no)" ]; then
  echo "error: $dir has local edits; commit them or 'git checkout -- .' first:" >&2
  git status --short --untracked-files=no >&2
  exit 1
fi

git fetch --quiet --prune origin
if git rev-parse -q --verify "origin/$ref^{commit}" >/dev/null; then
  target=origin/$ref
else
  target=$ref
fi
old=$(git rev-parse HEAD)
git checkout --quiet --detach "$target"
new=$(git rev-parse HEAD)
echo "deploying $(git log -1 --format='%h %s' "$new")"
[ "$old" = "$new" ] || echo "  was $(git log -1 --format='%h %s' "$old")"

if [ ! -x venv/bin/python ]; then
  python3 -m venv venv
  venv/bin/python -m pip install --quiet -r server/requirements.txt
elif ! git diff --quiet "$old" "$new" -- server/requirements.txt; then
  echo "requirements changed, updating venv"
  venv/bin/python -m pip install --quiet -r server/requirements.txt
fi
# The service can't write here (ProtectSystem=strict), so precompile.
venv/bin/python -m compileall -q server

if ! cmp -s server/$unit /etc/systemd/system/$unit; then
  echo "unit file changed, installing"
  install -m 644 server/$unit /etc/systemd/system/$unit
  systemctl daemon-reload
fi

systemctl restart $unit
for _ in $(seq 30); do
  if health=$(curl -fsS http://127.0.0.1:8765/api/health 2>/dev/null); then
    echo "healthy: $health"
    exit 0
  fi
  sleep 1
done
echo "error: no healthy /api/health after 30 s" >&2
journalctl -u $unit -n 30 --no-pager >&2
exit 1
REMOTE
