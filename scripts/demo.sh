#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
make
rm -rf runtime
mkdir runtime
./bin/config-publisher init runtime
./bin/config-publisher publish runtime config/candidate.conf
echo "---- Active configuration ----"
cat runtime/config.conf
./bin/config-publisher publish runtime config/second.conf
echo "---- Versions ----"
./bin/config-publisher list runtime
echo "---- Active configuration after second publish ----"
cat runtime/config.conf
