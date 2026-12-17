#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
ROOT="$(mktemp -d)"
trap 'rm -rf "$ROOT"' EXIT

./bin/config-publisher init "$ROOT/store"
./bin/config-publisher publish "$ROOT/store" config/candidate.conf
cmp config/candidate.conf "$ROOT/store/config.conf"

./bin/config-publisher publish "$ROOT/store" config/second.conf
cmp config/second.conf "$ROOT/store/config.conf"

VERSION="$(./bin/config-publisher list "$ROOT/store" | head -n 1)"
test -n "$VERSION"
./bin/config-publisher rollback "$ROOT/store" "$VERSION"
cmp config/candidate.conf "$ROOT/store/config.conf"

cat > "$ROOT/invalid.conf" <<'BAD'
PORT=70000
HOST=localhost
MAX_CONNECTIONS=100
TIMEOUT=30
BAD
if ./bin/config-publisher publish "$ROOT/store" "$ROOT/invalid.conf"; then
  echo "ERROR: invalid configuration was accepted" >&2
  exit 1
fi
cmp config/candidate.conf "$ROOT/store/config.conf"

# Crash after temporary file fsync: active file must remain complete and unchanged.
set +e
ACP_CRASH_AT=after-temp-fsync ./bin/config-publisher publish "$ROOT/store" config/second.conf
STATUS=$?
set -e
test "$STATUS" -eq 99
cmp config/candidate.conf "$ROOT/store/config.conf"

# Crash after rename: active file must be the complete new version.
set +e
ACP_CRASH_AT=after-rename ./bin/config-publisher publish "$ROOT/store" config/second.conf
STATUS=$?
set -e
test "$STATUS" -eq 99
cmp config/second.conf "$ROOT/store/config.conf"

echo "All tests passed."
