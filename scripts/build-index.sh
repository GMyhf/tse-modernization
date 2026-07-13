#!/usr/bin/env bash
set -euo pipefail

# Build all index files in the same directory that tse-serve reads.
ROOT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
BUILD_DIR=${BUILD_DIR:-"$ROOT_DIR/build"}
DATA_DIR=${TSE_DATA:-"$ROOT_DIR/build"}

usage() {
    cat <<'EOF'
Usage: scripts/build-index.sh [--data DIR] [--build-dir DIR]

Build the TSE index from Tianwang.raw.* files in DIR. The generated files
are written to DIR, which must be the directory passed to tse-serve --data.
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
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

DOCINDEX="$BUILD_DIR/tse-docindex"
DOCSEGMENT="$BUILD_DIR/tse-docsegment"
FIDX="$BUILD_DIR/tse-fidx"
IIDX="$BUILD_DIR/tse-iidx"

for tool in "$DOCINDEX" "$DOCSEGMENT" "$FIDX" "$IIDX"; do
    if [[ ! -x "$tool" ]]; then
        echo "Missing executable: $tool" >&2
        echo "Run: cmake -S . -B build && cmake --build build --parallel" >&2
        exit 1
    fi
done

[[ -d "$DATA_DIR" ]] || { echo "Data directory does not exist: $DATA_DIR" >&2; exit 1; }
cd "$DATA_DIR"

raw_files=()
while IFS= read -r -d '' raw_file; do
    raw_files+=("$raw_file")
done < <(find . -maxdepth 1 -type f \( -name 'Tianwang.raw.*' -o -name 'Tianwang.raw' \) -print0 | sort -z)

if [[ ${#raw_files[@]} -eq 0 ]]; then
    echo "No Tianwang.raw.* input files found in $DATA_DIR" >&2
    exit 1
fi

# Keep the dictionary beside the generated indexes so the server and the
# segmenter use the same data directory. Never overwrite a supplied dictionary.
if [[ ! -f words_utf8.dict && ! -f words.dict ]]; then
    cp "$ROOT_DIR/index/words_utf8.dict" words_utf8.dict
    echo "Copied index/words_utf8.dict to $DATA_DIR"
fi

echo "[1/6] Creating document and URL indexes"
"$DOCINDEX" "${raw_files[@]}"

echo "[2/6] Sorting URL index"
LC_ALL=C sort -u Url.idx > Url.idx.sort

echo "[3/6] Segmenting documents"
"$DOCSEGMENT" "${raw_files[@]}"

segmented_files=()
for raw_file in "${raw_files[@]}"; do
    segmented_files+=("$raw_file.seg")
done

echo "[4/6] Creating forward index"
LANG=en "$FIDX" "${segmented_files[@]}" > moon.fidx

echo "[5/6] Sorting forward index"
LC_ALL=C sort moon.fidx > moon.fidx.sort

echo "[6/6] Creating inverted index"
"$IIDX" moon.fidx.sort > sun.iidx

for required in Doc.idx DocId2Url.idx sun.iidx words_utf8.dict; do
    [[ -s "$required" ]] || { echo "Generated file is missing or empty: $required" >&2; exit 1; }
done

echo "Index ready in $DATA_DIR"
echo "Restart the search server with:"
echo "  $BUILD_DIR/tse-serve --bind 0.0.0.0 --data $DATA_DIR --web $ROOT_DIR/web --port 8888"
