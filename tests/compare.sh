#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
export CHACHA_FIXTURES="$PWD/tests/fixtures"
export CHACHA_NATIVE="$tmp"
"${4:-build/ftlc/native}" "$tmp"
export CHACHA_SERVICES="$tmp/services"
"${5:-build/ftlc/services}" "$CHACHA_SERVICES"
"${5:-build/ftlc/services}" prices "$CHACHA_SERVICES.prices"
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
    str(root.parent/"uniai/chacha_services_test.go"):str(root/"tests/services_test.go"),
    str(root.parent/"uniai/chacha_prices_test.go"):str(root/"tests/prices_test.go"),
    str(root.parent/"uniai/providers/openai_resp/chacha_test.go"):str(root/"tests/responses_test.go"),
    str(root.parent/"uniai/providers/azure/chacha_test.go"):str(root/"tests/azure_test.go"),
    str(root.parent/"uniai/providers/anthropic/chacha_test.go"):str(root/"tests/anthropic_test.go"),
    **{str(root.parent/"uniai/providers"/p/"chacha_test.go"):str(root/"tests"/(p+"_test.go")) for p in ("gemini","cloudflare","bedrock")},
    str(target): str(root/"tests/compare_test.go"),
    str(mapping): str(root/"tests/mapping_test.go")}}))
PY
cd ../uniai
go test -overlay "$tmp/overlay.json" ./internal/oaicompat ./providers/openai ./providers/openai_resp ./providers/azure ./providers/anthropic ./providers/gemini ./providers/cloudflare ./providers/bedrock . -run '^TestChacha' -count=1 -v
