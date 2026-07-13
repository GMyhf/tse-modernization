# TSE — Tiny Search Engine

An educational web search engine originally created at Peking University's Network Lab (2003–2004), modernized for macOS.

TSE implements a complete search engine pipeline: **crawl → index → serve**.

## Quick Start

```bash
# Build
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel

# Start the web server
./build/tse-serve --bind 0.0.0.0 --web web --port 8888
```

Open **http://localhost:8888/** locally, or **http://SERVER_IP:8888/** from another machine.
The server defaults to `127.0.0.1`; use `--bind 0.0.0.0` for remote access.

## How It Works

### 1. Crawling — `./build/tse -c seeds.txt`

The crawler downloads web pages, extracts hyperlinks, and saves them in Tianwang format.

- Multi-threaded (10 workers by default)
- HTTP/1.1 with bounded keep-alive, TLS, and chunked-response support
- MD5-based URL and page deduplication
- IP block filtering

```
./build/tse -c seeds.txt
# Output: Tianwang.raw.<tid>, Link4SE.raw.<tid>, visited.all, ...
```

### 2. Indexing — pipeline tools

Build a searchable index from crawled pages:

```bash
# Step 1: Create document index
./build/tse-docindex
# Output: Doc.idx, Url.idx, DocId2Url.idx

# Step 2: Sort and deduplicate URLs
sort Url.idx | uniq > Url.idx.sort_uniq

# Step 3: Segment documents (Chinese word segmentation)
./build/tse-docsegment Tianwang.raw.*
# Output: Tianwang.raw.*.seg

# Step 4: Create forward index (term → docID)
LANG=en ./build/tse-fidx Tianwang.raw.*.seg > moon.fidx

# Step 5: Sort forward index
sort moon.fidx > moon.fidx.sort

# Step 6: Create inverted index (term → docID list)
./build/tse-iidx moon.fidx.sort > sun.iidx
```

`tse-docindex` scans `Tianwang.raw.*` in the current directory when no files are
passed explicitly. The indexing tools support the multiple raw files produced by
the crawler's worker threads.

### 3. Serving — `./build/tse-serve`

An embedded HTTP server loads the index and provides a modern web search interface.

```
./build/tse-serve --bind 0.0.0.0 --data . --web web --port 8888
```

If you build and crawl from `build/`, the generated index files live there:

```bash
./build/tse-serve --bind 0.0.0.0 --data build --web web --port 8888
```

## Validation

Run the smoke checks after changing build files, server code, or the web UI:

```bash
./scripts/smoke.sh
```

The smoke script configures CMake, builds the binaries, runs the unit-test suite,
verifies `tse-serve --help`, and checks that the static web assets are present.
To run the tests directly after building:

```bash
ctest --test-dir build --output-on-failure
```

## Project Structure

```
TSE/
├── CMakeLists.txt          # Build system
├── README.md
├── tse/                    # Crawling module (modernized)
│   ├── Main.cpp            # Entry point
│   ├── Crawl.cpp/h         # Crawler orchestrator
│   ├── Http.cpp/h          # Bounded HTTP/1.1 and TLS client
│   ├── Page.cpp/h          # HTML parsing
│   ├── Url.cpp/h           # URL parsing & DNS
│   ├── Md5.cpp/h           # MD5 hashing
│   ├── hlink/              # HTML link lexer (flex)
│   ├── uri/                # URI parser (flex)
│   ├── stack/              # Generic typed stack (C)
│   └── lib/                # Utilities
├── index/                  # Indexing module (modernized)
│   ├── DocIndex.cpp        # Document index builder
│   ├── DocSegment.cpp      # Document segmenter
│   ├── CrtForwardIdx.cpp   # Forward index
│   ├── CrtInvertedIdx.cpp  # Inverted index
│   └── ChSeg/              # Chinese word segmentation
├── serve/                  # Web server (NEW)
│   ├── main.cpp            # Server entry point
│   ├── SimpleServer.hpp    # Embedded HTTP server
│   └── SearchEngine.hpp    # Query engine
├── web/                    # Web UI (NEW)
│   ├── index.html          # Search interface
│   ├── style.css           # Modern styling
│   └── app.js              # Client-side search
└── scripts/                # Smoke checks and project utilities
```

The historical CGI-era UI is kept under `index/public_html/` for reference only.
The embedded server serves the modern UI from `web/`.

## Modernizations

- **macOS Apple Silicon** — compiles and runs natively
- **C++17** — modern standard, cleaner code
- **CMake** — cross-platform build system
- **Automatic flex generation** — lexer sources are generated in the build tree
- **Embedded HTTP server** — replaces 2003 CGI model
- **Modern web UI** — responsive HTML5/CSS3/AJAX search with cached snapshots
- **UTF-8** — full UTF-8 support throughout

## Requirements

- macOS 14+ with Xcode Command Line Tools, or a modern Linux toolchain
- CMake 3.20+
- flex
- OpenSSL and zlib development libraries
- POSIX threads (provided by macOS and Linux)

## Original Project

TSE was created by **YAN Hongfei** (闫宏飞) at the Network Lab of Peking University.

- Web (historical): http://net.pku.edu.cn/~webg/src/TSE/
- Contact : yanhf AT pku.edu.cn

The original source tarballs are preserved in this directory for reference.

## License

Educational use. See original source files for any additional license information.
