#!/bin/sh
set -eu
cd "$(dirname "$0")"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
if [ "${1:-}" = build ]; then
 python3 build.py "$tmp"
 exit 0
fi
export SSE_FILE="$tmp/chat.sse"
python3 - "$PWD" "$tmp" <<'PY'
import json, pathlib, sys
root, tmp = map(pathlib.Path, sys.argv[1:])
target = root.parent / "uniai/internal/oaicompat/chacha_test.go"
(tmp/"overlay.json").write_text(json.dumps({"Replace":{str(target):str(root/"stream_test.go")}}))
parts = ['你好', ' world', ' "SSE"', '\n'] * 32
with (tmp/"chat.sse").open("w") as f:
    for part in parts + [None]:
        choice = dict(index=0, delta={} if part is None else dict(content=part),
                      finish_reason="stop" if part is None else None)
        chunk = dict(id="chatcmpl-demo", object="chat.completion.chunk",
                     created=1700000000, model="demo", choices=[choice])
        print("data:", json.dumps(chunk, ensure_ascii=False, separators=(',', ':')), end="\n\n", file=f)
    print("data: [DONE]\n", file=f)
(tmp/"chat.sse.txt").write_text("".join(parts))
PY
if [ "${1:-}" = https ]; then
 make -s build/ftlc/https_bench
 root="$PWD"
 (cd ../uniai && go build -o "$tmp/go-client" "$root/tests/https_bench.go")
 cd "$tmp"
 python3 "$root/tests/https_bench.py"
 exit 0
fi
if [ "${1:-}" = sdk ]; then
 make -s build/ftlc/bench
 build/ftlc/bench "$SSE_FILE" "$SSE_FILE.txt"
 cd ../uniai
 go test -overlay "$tmp/overlay.json" ./internal/oaicompat -run '^$' -bench '^BenchmarkSDK$' -benchmem -cpu 1 -count 5
 exit 0
fi
if [ "${1:-}" = resources ]; then
 for cc in ftlc gcc; do
  "$cc" -std=gnu23 -O3 -Ivendor/yyjson stream.c vendor/yyjson/yyjson.c -o "$tmp/$cc"
 done
 (cd ../uniai && go test -overlay "$tmp/overlay.json" -c -o "$tmp/go" ./internal/oaicompat)
 GOMAXPROCS=1 python3 resources.py "$tmp"
 exit 0
fi
if [ "${1:-}" = go ]; then
 cd ../uniai
 go test -overlay "$tmp/overlay.json" ./internal/oaicompat -run '^$' -bench '^BenchmarkChacha$' -benchmem -cpu 1 -count 5
else
 time "${CC:-ftlc}" -std=gnu23 -O3 -Ivendor/yyjson stream.c vendor/yyjson/yyjson.c -o "$tmp/demo"
 file "$tmp/demo"
 "$tmp/demo" "$SSE_FILE" "$SSE_FILE.txt"
fi
