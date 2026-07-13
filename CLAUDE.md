# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Build & Run

```bash
# One-time: install dependencies (macOS)
brew install cmake openssl

# Configure and build (Release)
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(sysctl -n hw.logicalcpu)

# Start the search server
./build/tse-serve --web web --port 8888

# Run unit tests
./build/tse-tests

# CLI search client
./scripts/tse-search 北京大学
./scripts/tse-search --snapshot http://www.pku.edu.cn/

# Smoke checks (build + verify binaries + check web assets)
./scripts/smoke.sh

# Docker
docker build -t tse .
docker run -p 8888:8888 -v $(pwd)/demo/Data:/data tse
```

- Requires CMake ≥ 3.20, flex (included with macOS Xcode CLT), OpenSSL, zlib.
- Build warnings are on (`-Wall -Wextra`) but not `-Werror`. Flex-generated code gets `-w` (all warnings suppressed).
- Unit tests cover UTF-8 helpers, CJK segmentation, HTML stripping/escaping. 29 tests, header-only, no framework dependency.

## Architecture

TSE is a complete search engine pipeline: **crawl → index → serve**. It originated at Peking University's Network Lab (2003–2004) and has been modernized for macOS with C++17, CMake, HTTPS support, an embedded HTTP server, and a modern AJAX web UI.

### Three stages

| Stage | Executable(s) | What it does |
|-------|--------------|--------------|
| Crawl | `tse -c seeds.txt` | Multi-threaded web crawler (10 workers). Downloads pages in Tianwang format, extracts hyperlinks via flex-generated lexers. Supports HTTPS via OpenSSL. |
| Index | `tse-docindex`, `tse-docsegment`, `tse-fidx`, `tse-iidx`, plus `sort` | Pipeline of CLI tools that build a searchable inverted index. See README for the exact pipeline order. |
| Serve | `tse-serve` | Single binary: embedded HTTP server + query engine + static file server. |

### Module layout

- **`tse/`** — Crawler. `Main.cpp` is the entry point (`-c` crawl, `-s` search). Key classes:
  - `CCrawl` — orchestrator; manages worker threads, MD5-based URL/page dedup, IP block filtering.
  - Storage engine hierarchy: `CDataEngine` → `CFileEngine` / `CDatabaseEngine`. Concrete file types: `CTianwangFile` (raw pages), `CLink4SEFile` (extracted links), `CIsamFile` (ISAM index). Each has its own mutex for thread safety.
  - `CHttp` — HTTP/1.0 client with HTTPS via OpenSSL.
  - `CPage` — HTML parsing (title extraction, link discovery, charset handling).
  - `CUrl` — URL parsing, DNS resolution, robots.txt.
  - Two flex grammars (`hlink/hlink.l` for HTML link extraction, `uri/uri.l` for URI parsing) generate C lexers at build time via CMake's `FLEX_TARGET`. Generated `.c` files live in `build/generated/` and are never committed.
  - C support libraries linked into the crawler: `tse_stack` (generic typed stack), `tse_misc` (utilities), `tse_uri_lex`, `tse_hlink_lex`.
- **`index/`** — Indexing tools. Each is a standalone executable with its own `main()` (see `DocIndex.cpp`, `DocSegment.cpp`, `CrtForwardIdx.cpp`, `CrtInvertedIdx.cpp`). `ChSeg/` contains the Chinese word segmentation library (`tse_chseg`, static lib) — max-matching against a dictionary — which is **also linked by `tse-serve`** for query-time segmentation.
- **`shared/`** — Unified utility library (`tse_shared`). Contains `Md5.cpp/h` and `StrFun.cpp/h`, pulled out from the previously duplicated copies in `tse/` and `index/`. `Url.cpp/h` is NOT shared because the two modules use different `CUrl` classes — `tse/Url` is the full DNS/resolution URL parser while `index/Url` is a lightweight URL wrapper.
- **`serve/`** — Search server. All logic in three files (no separate `.cpp` for the headers):
  - `main.cpp` — CLI argument parsing, route registration, hand-rolled JSON serialization.
  - `SimpleServer.hpp` — Minimal HTTP/1.0 server. POSIX sockets, single-threaded, blocking (one request at a time). Serves static files from a web root, dispatches API routes by prefix match. Zero external dependencies.
  - `SearchEngine.hpp` — Loads inverted index (`sun.iidx`), document index (`Doc.idx`), and dictionary (`words_utf8.dict` or `words.dict`). Query processing: segment (CJK n-grams + ASCII tokens), intersect posting lists, rank by weighted term matches, generate HTML snippets with `<mark>` highlighting. Graceful degradation: server starts even if index loading fails.
- **`web/`** — Modern search UI. Client-side AJAX against the two API routes. Pagination, browser history via `pushState`, overlay snapshot viewer with iframe. Vanilla JS, no framework.

### Server API routes

| Route | Params | Returns |
|-------|--------|---------|
| `GET /api/search` | `q` (query), `p` (page, default 1) | JSON: `{query, total, time_ms, terms[], results[{url, title, snippet, size}]}`. Uses TF-IDF ranking. |
| `GET /api/suggest` | `q` (prefix) | JSON: `{q, suggestions[]}` — top terms by document frequency matching prefix |
| `GET /api/snapshot` | `url`, `word` (for highlighting) | HTML page with `<mark>`-highlighted cached content |

All other paths serve static files from the web root. `/` → `index.html`.

### Data formats

- **Tianwang format**: crawled pages with header lines (`version:`, `url:`, `date:`, `ip:`, `length:`) followed by raw HTTP response. `\n\n` separates metadata from content. Files: `Tianwang.raw.<tid>`.
- **Doc.idx**: `docID offset checksum` (legacy, assumes length=102400) or `docID offset length checksum rawFile` (current).
- **sun.iidx**: `term\t docID1 docID2 ...` — inverted index loaded by the server at startup.
- **words_utf8.dict**: `id word freq` — dictionary for Chinese word segmentation.

### CJK handling

Query segmentation uses overlapping character n-grams (1–4 chars) for CJK text and whitespace/punctuation-split tokens for ASCII. Multi-character CJK grams (≥2 chars) are **required** for a document to match (phrase-level filtering); single-character grams only contribute to ranking scores. The same n-gram logic is used in `SearchEngine.hpp`'s `Segmenter` — the `ChSeg` max-matching library is compiled in but the server's `Segmenter` uses its own n-gram approach rather than dictionary-based segmentation.

### Encoding pitfalls (UTF-8 migration from GB2312)

The original code was written for GB2312 where each CJK character is 2 bytes. Two hard-coded limits still assume 2-byte characters:
- **`CrtInvertedIdx.cpp:25`** — `tmp.size() > 8` filters out terms longer than 8 bytes. A 4-char CJK n-gram is 12 bytes in UTF-8, so this silently dropped the most specific search terms. Fixed to `> 12`.
- **`DocSegment.cpp:215-218`** — Content-Type header matching expects `Content-Type:` or `content-type:` but not `Content-type:` (mixed case, sent by Python's `http.server`). Added the mixed-case variant.

### HTTP header/body boundary variants

Some web servers (notably certain Apache configurations) emit `\r\n\n` instead of the standard `\r\n\r\n` as the HTTP header/body separator. `SearchEngine.hpp:ExtractHttpBody` now checks all three variants (`\r\n\r\n`, `\r\n\n`, `\n\n`) and picks the earliest match, so the body is never cut into.

### Demo data

A small demo dataset lives in `demo/`:
```
demo/
├── seeds.txt                          # Crawl seed (points to 127.0.0.1:9999)
├── pages/                             # Local test pages (served by Python HTTP server)
│   ├── index.html                     # Index with links to other pages
│   ├── page1.html — 搜索引擎技术概述
│   ├── page2.html — 北京大学简介
│   ├── page3.html — 中文分词技术
│   └── page4.html — 计算机网络基础
└── Data/                              # Built index + raw data for tse-serve
    ├── Doc.idx, sun.iidx              # Index files
    └── Tianwang.raw.*                 # Crawled raw data
```

To reproduce: `cd demo/pages && python3 -m http.server 9999`, then run `scripts/crawl-index.sh --seeds demo/seeds.txt --data demo/Data`, and finally restart `./build/tse-serve --data demo/Data --web web --port 8888`. The index must be built before starting or restarting the search server.
