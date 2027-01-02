#!/bin/sh
set -eu

mkdir -p dist
cp server.js run.sh dist/
cp -R public dist/public
chmod 755 dist/run.sh
test -f dist/server.js
test -f dist/run.sh
test -f dist/public/index.html
test -f dist/public/online.html
