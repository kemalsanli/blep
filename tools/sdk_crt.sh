#!/bin/sh
# Brings the start code (crt1.o) of a PS5 Payload SDK up to date. A payload's
# start code has to know the console's firmware; on one that it does not know
# the payload ends before its first line, and says nothing. New firmwares are
# often in the SDK's source weeks before its next release: SDK v0.50 knows
# them up to 14.22, this commit up to 14.42.
#
#   tools/sdk_crt.sh <SDK directory>
#
# LLVM_CONFIG chooses the LLVM, as for blep itself; Homebrew's is found without
# it. Once a release of the SDK has the commit, this file can go.
set -eu
commit=dfcd88c5b30c6afd60a8ee771e46fef23e6a6aa0
test -f "${1:?usage: tools/sdk_crt.sh <SDK directory>}/target/lib/crt1.o" ||
  { echo "error: $1 is not a PS5 Payload SDK" >&2; exit 1; }
for homebrew in /opt/homebrew /usr/local; do
  if test -z "${LLVM_CONFIG:-}" && test -x "$homebrew/opt/llvm/bin/llvm-config"; then
    export LLVM_CONFIG="$homebrew/opt/llvm/bin/llvm-config"
  fi
done

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
git init -q "$work"
git -C "$work" fetch -q --depth 1 https://github.com/ps5-payload-dev/sdk.git "$commit"
git -C "$work" checkout -q FETCH_HEAD
test "$(git -C "$work" rev-parse HEAD)" = "$commit"
make -s -C "$work/crt" crt1.o
${SUDO:-} install -m 644 "$work/crt/crt1.o" "$1/target/lib/crt1.o"
echo "$1/target/lib/crt1.o is that of $commit"
