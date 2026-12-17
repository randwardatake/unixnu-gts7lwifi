#!/bin/sh
# Build gts7sh natively and drive it through a pipe.
set -eu
cd "$(dirname "$0")/.."
cc=${CC:-cc}
bin=${TMPDIR:-/tmp}/gts7sh-test
$cc -O1 -Wall -Wextra -o "$bin" shell/gts7sh.c
out=$(printf 'echo hello world\npwd\nexport FOO=bar\necho $FOO\nexit\n' | "$bin")
printf '%s\n' "$out"
case "$out" in
  *"hello world"*) ;;
  *) echo "test_shell: echo failed" >&2; exit 1 ;;
esac
case "$out" in
  *"bar"*) ;;
  *) echo "test_shell: export failed" >&2; exit 1 ;;
esac
# redirection and external commands
tmpd=$(mktemp -d)
printf 'echo redirected > %s/out.txt\ncat < %s/out.txt\nexit\n' "$tmpd" "$tmpd" | "$bin" >/dev/null
grep -q redirected "$tmpd/out.txt"

# new builtins: cat, ls, sleep, kill
btmp=$(mktemp -d)
printf 'hello cat\n' > "$btmp/in.txt"
out=$(printf 'cat %s\nexit\n' "$btmp/in.txt" | "$bin")
case "$out" in *"hello cat"*) ;; *) echo "test_shell: cat failed" >&2; exit 1 ;; esac

out=$(printf 'ls %s\nexit\n' "$btmp" | "$bin")
case "$out" in *"in.txt"*) ;; *) echo "test_shell: ls failed" >&2; exit 1 ;; esac

printf 'sleep 0.05\nexit\n' | "$bin" >/dev/null

sleep 100 & kpid=$!
printf 'kill %s\nexit\n' "$kpid" | "$bin" >/dev/null
wait "$kpid" 2>/dev/null || true
if kill -0 "$kpid" 2>/dev/null; then
  echo "test_shell: kill failed" >&2
  kill "$kpid" 2>/dev/null || true
  exit 1
fi

out=$(printf 'help\nexit\n' | "$bin")
case "$out" in *"cat ls sleep kill"*) ;; *) echo "test_shell: help failed" >&2; exit 1 ;; esac

rm -rf "$tmpd" "$btmp"
echo "test_shell: ok"
