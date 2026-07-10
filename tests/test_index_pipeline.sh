#!/bin/sh
set -eu

if [ "$#" -ne 4 ]; then
    echo "Usage: $0 DOCINDEX DOCSEGMENT FIDX IIDX" >&2
    exit 2
fi

docindex=$1
docsegment=$2
fidx=$3
iidx=$4
work_dir="${TMPDIR:-/tmp}/tse-index-pipeline-$$"
raw_file="$work_dir/Tianwang.raw.0"

cleanup() {
    rm -rf "$work_dir"
}
trap cleanup EXIT HUP INT TERM

mkdir -p "$work_dir"
cd "$work_dir"
export LC_ALL=C

header='HTTP/1.0 200 OK
Content-Type: text/html
'

write_record() {
    url=$1
    body=$2
    payload_length=$((${#header} + 1 + ${#body}))
    printf 'version: 1.0\nurl: %s\ndate: now\nip: 127.0.0.1\nlength: %s\n\n' \
        "$url" "$payload_length"
    printf '%s\n' "$header"
    printf '%s\n' "$body"
}

write_record 'http://example.test/one' \
    '<html><body>alpha tail_sentinel_one</body></html>' >> "$raw_file"
first_payload_length=$payload_length
write_record 'http://example.test/two' \
    '<html><body>beta tail_sentinel_two</body></html>' >> "$raw_file"

"$docindex" "$raw_file" >/dev/null

awk '$2 >= 0 { count++ } END { exit count == 2 ? 0 : 1 }' Doc.idx
awk -v payload="$first_payload_length" \
    'NR == 1 { exit $3 > payload ? 0 : 1 }' Doc.idx

"$docsegment" "$raw_file" >/dev/null
seg_file="$raw_file.seg"
grep -q 'tail_sentinel_one' "$seg_file"
grep -q 'tail_sentinel_two' "$seg_file"

"$fidx" "$seg_file" > moon.fidx
sort moon.fidx > moon.fidx.sort
"$iidx" moon.fidx.sort > sun.iidx

awk -F '\t' '$1 == "tail_sentinel_one" { found = 1 } END { exit found ? 0 : 1 }' sun.iidx
awk -F '\t' '$1 == "tail_sentinel_two" { found = 1 } END { exit found ? 0 : 1 }' sun.iidx

malformed_dir="$work_dir/malformed"
malformed_raw="$malformed_dir/Tianwang.raw.0"
mkdir -p "$malformed_dir"
printf 'version: 1.0\nurl: http://example.test/bad\ndate: now\nip: 127.0.0.1\n\ninvalid payload\n' \
    > "$malformed_raw"
write_record 'http://example.test/recovered' \
    '<html><body>recovered tail</body></html>' >> "$malformed_raw"
(
    cd "$malformed_dir"
    "$docindex" "$malformed_raw" >/dev/null
    awk '$2 >= 0 { count++ } END { exit count == 1 ? 0 : 1 }' Doc.idx
    awk -F '\t' '$2 == "http://example.test/recovered" { found = 1 } END { exit found ? 0 : 1 }' \
        DocId2Url.idx
)

oversized_dir="$work_dir/oversized"
oversized_raw="$oversized_dir/Tianwang.raw.0"
mkdir -p "$oversized_dir"
printf 'version: 1.0\nurl: http://example.test/oversized\nlength: 999999999\n\ntiny\n' \
    > "$oversized_raw"
if (
    cd "$oversized_dir"
    "$docindex" "$oversized_raw" >/dev/null 2>&1
); then
    echo "Oversized record was unexpectedly accepted" >&2
    exit 1
fi

printf '%s\n' "Index pipeline checks passed."
