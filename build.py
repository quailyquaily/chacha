"""Measure compiler wall time without touching the user's build cache."""
import json
import os
from pathlib import Path
import statistics
import subprocess
import sys
import time

root = Path(__file__).resolve().parent
tmp = Path(sys.argv[1])
uniai = root.parent / "uniai"
overlay = tmp / "overlay.json"
test = tmp / "stream_test.go"
target = uniai / "internal/oaicompat/chacha_test.go"
overlay.write_text(json.dumps({"Replace": {str(target): str(test)}}))
source = (root / "stream_test.go").read_text()
test.write_text(source)
slim = tmp / "main.go"
slim_source = '''package main
import ("bytes"; "encoding/json"; "io"; "os"; "strings")
func main() {
    data, err := os.ReadFile(os.Args[1])
    if err != nil { panic(err) }
    text, err := textOnly(data)
    if err != nil { panic(err) }
    os.Stdout.WriteString(text)
}
''' + source[source.index("func textOnly"):source.index("func BenchmarkChacha")]
slim.write_text(slim_source)
os.environ.update(GOPROXY="off", FTLC_NOCACHE="1")
go_slim = ["go", "build", "-o", tmp / "slim", slim]
go_test = ["go", "test", "-overlay", overlay, "-c", "-o", tmp / "test", "./internal/oaicompat"]


def measure(label, cmd, count=1, prepare=None):
    samples = []
    for i in range(count):
        if prepare:
            prepare(i)
        start = time.perf_counter()
        subprocess.run(cmd, cwd=uniai if cmd[0] == "go" else root, check=True)
        samples.append(round(1000 * (time.perf_counter() - start), 2))
    print(label, samples, "median ms", statistics.median(samples), flush=True)


for name, cmd, path, code in [("Go slim", go_slim, slim, slim_source),
                              ("Go oaicompat", go_test, test, source)]:
    os.environ["GOCACHE"] = str(tmp / path.stem)
    measure(name + " cold", cmd)
    measure(name + " unchanged", cmd, 5)
    measure(name + " changed", cmd, 5, lambda i: path.write_text(
        code.replace("var out strings.Builder", f"var out strings.Builder\n out.Grow({512+i})")))

flags = ["-std=gnu23", "-O3", "-Ivendor/yyjson"]
lib = "vendor/yyjson/yyjson.c"
obj = tmp / "yyjson.o"
changed = tmp / "stream.c"
original = (root / "stream.c").read_text()
measure("FTLC full", ["ftlc", *flags, "stream.c", lib, "-o", tmp / "ftlc"], 5)
measure("GCC full", ["gcc", *flags, "stream.c", lib, "-o", tmp / "gcc"], 3)
subprocess.run(["gcc", *flags, "-c", lib, "-o", obj], check=True, cwd=root)
for cc, dep in [("ftlc", lib), ("gcc", obj)]:
    measure(cc + " changed", [cc, *flags, changed, dep, "-o", tmp / cc], 5,
            lambda i: changed.write_text(original.replace("pool[8192]", f"pool[{8208+16*i}]")))
