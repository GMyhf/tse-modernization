# TSE (Tiny Search Engine) — multi-stage Docker build
#
# Build:  docker build -t tse .
# Run:    docker run -p 8888:8888 -v $(pwd)/demo/Data:/data tse
#         docker run -p 8888:8888 tse   (server starts, search needs index)

# ── Stage 1: build ──────────────────────────────────────────────────
FROM alpine:3.21 AS builder

RUN apk add --no-cache \
    cmake make g++ flex \
    openssl-dev openssl-libs-static \
    zlib-dev zlib-static \
    linux-headers

WORKDIR /src
COPY . .

RUN cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_EXE_LINKER_FLAGS="-static" \
    -DCMAKE_FIND_LIBRARY_SUFFIXES=".a" \
 && cmake --build build --target tse-serve -j$(nproc)

# ── Stage 2: runtime ────────────────────────────────────────────────
FROM alpine:3.21

RUN apk add --no-cache libstdc++

COPY --from=builder /src/build/tse-serve /usr/local/bin/
COPY --from=builder /src/web /web

EXPOSE 8888

ENV TSE_DATA=/data
ENV TSE_WEB=/web
ENV TSE_PORT=8888
ENV TSE_BIND=0.0.0.0

CMD ["sh", "-c", "exec tse-serve --bind \"${TSE_BIND}\" --data \"${TSE_DATA}\" --web \"${TSE_WEB}\" --port \"${TSE_PORT}\""]
