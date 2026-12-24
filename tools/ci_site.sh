#!/bin/sh
# Makes the website in the folder $1. What it needs is these very files, in a place of their own.
set -eu
python3 -m venv build/venv
cat > build/venv/needs.txt << 'END'
markdown-it-py==4.4.0 --hash=sha256:54aabf22be5c222fb6267aa11bed4c616658c7cee1ba0dc9bd87a1e3258395ad
mdurl==0.1.2 --hash=sha256:84008a41e51615a49fc9966191ff91509e3c40b939176e643fd50a5c2196b8f8
END
build/venv/bin/pip -q install --disable-pip-version-check --require-hashes --only-binary :all: -r build/venv/needs.txt
build/venv/bin/python tools/site.py "$1"
