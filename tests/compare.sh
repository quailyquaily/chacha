#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
export CHACHA_FIXTURES="$PWD/tests/fixtures"
export CHACHA_REQUESTS="$tmp/requests"
"${3:-build/ftlc/protocols}" "$CHACHA_REQUESTS"
export CHACHA_PRICES="$tmp/prices"
"${2:-build/ftlc/prices}" >"$CHACHA_PRICES"
export CHACHA_ACTUAL="$tmp/actual"
"${1:-build/ftlc/mapping}" <tests/fixtures/models.txt >"$CHACHA_ACTUAL"
python3 - "$tmp/overlay.json" <<'PY'
import json, pathlib, sys
root = pathlib.Path.cwd()
target = root.parent / "uniai/internal/oaicompat/chacha_compare_test.go"
mapping = root.parent / "uniai/providers/openai/chacha_mapping_test.go"
pathlib.Path(sys.argv[1]).write_text(json.dumps({"Replace": {
    str(root.parent/"uniai/chacha_prices_test.go"):str(root/"tests/prices_test.go"),
    str(root.parent/"uniai/providers/openai_resp/chacha_test.go"):str(root/"tests/responses_test.go"),
    str(root.parent/"uniai/providers/azure/chacha_test.go"):str(root/"tests/azure_test.go"),
    str(target): str(root/"tests/compare_test.go"),
    str(mapping): str(root/"tests/mapping_test.go")}}))
PY
cd ../uniai
go test -overlay "$tmp/overlay.json" ./internal/oaicompat ./providers/openai ./providers/openai_resp ./providers/azure . -run '^TestChacha' -count=1 -v
