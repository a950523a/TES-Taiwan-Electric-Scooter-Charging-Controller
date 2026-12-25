#!/bin/sh
# 主機測試：每個 test_*.c 開頭的註解寫著自己的 gcc 指令，照著編、照著跑。輸出放暫存區
set -e
cd "$(dirname "$0")/.."
OUT=${OUT:-$(mktemp -d)}
for t in test/test_*.c; do
    c=$(head -4 "$t" | grep -o 'gcc .* -o t' | head -1)
    [ -n "$c" ] || { echo "$t: no gcc line"; exit 1; }
    n=$(basename "$t" .c)
    eval "${c% -o t} -o \"$OUT/$n\""
    "$OUT/$n"
done
echo "ALL HOST TESTS PASSED"
