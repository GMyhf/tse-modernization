#!/usr/bin/env bash
set -euo pipefail

# Crawl into the server data directory, then build the indexes there.
ROOT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
BUILD_DIR=${BUILD_DIR:-"$ROOT_DIR/build"}
DATA_DIR=${TSE_DATA:-"$ROOT_DIR/build"}
SEEDS=""

usage() {
    cat <<'EOF'
Usage: scripts/crawl-index.sh --seeds FILE [--data DIR] [--build-dir DIR]

Crawl URLs from FILE into DIR, then build the complete TSE index in DIR.
The script does not restart a running server; restart tse-serve after it
finishes so the server reloads the new index.
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --seeds)
            [[ $# -ge 2 ]] || { echo "--seeds requires a file" >&2; exit 2; }
            SEEDS=$2
            shift 2
            ;;
        --data)
            [[ $# -ge 2 ]] || { echo "--data requires a directory" >&2; exit 2; }
            DATA_DIR=$2
            shift 2
            ;;
        --build-dir)
            [[ $# -ge 2 ]] || { echo "--build-dir requires a directory" >&2; exit 2; }
            BUILD_DIR=$2
            shift 2
            ;;
        --help|-h)
            usage
            exit 0
            ;;
        *)
            echo "Unknown option: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

[[ -n "$SEEDS" ]] || { echo "--seeds is required" >&2; usage >&2; exit 2; }
SEEDS=$(CDPATH= cd -- "$(dirname -- "$SEEDS")" && pwd)/$(basename -- "$SEEDS")
if [[ ! -f "$SEEDS" ]]; then
    echo "Seed file does not exist: $SEEDS" >&2
    if [[ -f "$ROOT_DIR/demo/seeds.txt" ]]; then
        echo "Example seed file: $ROOT_DIR/demo/seeds.txt" >&2
    fi
    exit 1
fi

CRAWLER="$BUILD_DIR/tse"
[[ -x "$CRAWLER" ]] || {
    echo "Missing executable: $CRAWLER" >&2
    echo "Run: cmake -S . -B build && cmake --build build --parallel" >&2
    exit 1
}

mkdir -p "$DATA_DIR"
echo "[1/2] Crawling URLs from $SEEDS into $DATA_DIR"
(cd "$DATA_DIR" && "$CRAWLER" -c "$SEEDS")

raw_count=$(find "$DATA_DIR" -maxdepth 1 -type f \( -name 'Tianwang.raw.*' -o -name 'Tianwang.raw' \) | wc -l)
if [[ "$raw_count" -eq 0 ]]; then
    echo "Crawler produced no Tianwang.raw.* files; refusing to build an empty index" >&2
    exit 1
fi
echo "Crawler produced $raw_count raw data file(s)"

echo "[2/2] Building the search index"
"$ROOT_DIR/scripts/build-index.sh" --data "$DATA_DIR" --build-dir "$BUILD_DIR"

echo "Crawl and index complete. Restart tse-serve with the same --data directory."
