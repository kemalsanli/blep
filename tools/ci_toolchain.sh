#!/bin/sh
# What the console's build needs on Ubuntu 24.04, for .github/workflows and for
# you: the PS5 Payload SDK (this very file, checked by its sha256) in
# /opt/ps5-payload-sdk, with the newer start code of tools/sdk_crt.sh, and LLVM
# from apt.llvm.org, signed with this very key. With this LLVM the ELF comes
# out as with Homebrew's of the same major version, but for the build ID:
# `python3 tools/release.py --compare <elf> <elf>`.
#
#   tools/ci_toolchain.sh
#   export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk LLVM_CONFIG=/usr/lib/llvm-23/bin/llvm-config
set -eu
sdk=v0.50
sha256=2993a69e52fea04a32bf1753318fc60b3f918ab635bdf946870e7d1849557bb2
llvm=23
key=6084F3CF814B57C1CF12EFD515CF4D18AF4F7421

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
curl -fsSL --retry 3 -o "$work/sdk.zip" \
  "https://github.com/ps5-payload-dev/sdk/releases/download/$sdk/ps5-payload-sdk.zip"
echo "$sha256  $work/sdk.zip" | sha256sum -c -
curl -fsSL --retry 3 -o "$work/llvm.asc" https://apt.llvm.org/llvm-snapshot.gpg.key
mkdir -m 700 "$work/gpg"
gpg --homedir "$work/gpg" --batch -q --import "$work/llvm.asc"
gpg --homedir "$work/gpg" --batch --export "$key" > "$work/llvm.gpg"
test -s "$work/llvm.gpg" || { echo "error: apt.llvm.org has another key than $key" >&2; exit 1; }
sudo install -D -m 644 "$work/llvm.gpg" /etc/apt/keyrings/llvm.gpg
echo "deb [signed-by=/etc/apt/keyrings/llvm.gpg] https://apt.llvm.org/noble/ llvm-toolchain-noble-$llvm main" |
  sudo tee /etc/apt/sources.list.d/llvm.list > /dev/null
sudo apt-get -qq update
sudo apt-get -qq install -y unzip "clang-$llvm" "lld-$llvm" "llvm-$llvm" > /dev/null
sudo unzip -q -o -d /opt "$work/sdk.zip"
LLVM_CONFIG="/usr/lib/llvm-$llvm/bin/llvm-config" SUDO=sudo "$(dirname "$0")/sdk_crt.sh" /opt/ps5-payload-sdk
"/usr/lib/llvm-$llvm/bin/clang" --version
