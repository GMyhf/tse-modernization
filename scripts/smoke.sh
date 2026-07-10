#!/usr/bin/env sh
set -eu

BUILD_DIR="${BUILD_DIR:-build}"

cmake -S . -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
cmake --build "$BUILD_DIR"
ctest --test-dir "$BUILD_DIR" --output-on-failure

"$BUILD_DIR/tse-serve" --help >/dev/null

test -f web/index.html
test -f web/style.css
test -f web/app.js

printf '%s\n' "Smoke checks passed."
