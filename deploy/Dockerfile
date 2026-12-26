# Build stage: compile faststore without test/benchmark dependencies.
FROM debian:bookworm-slim AS builder

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential \
    cmake \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY CMakeLists.txt ./
COPY include ./include
COPY src ./src

RUN cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DFASTSTORE_BUILD_TESTS=OFF \
    && cmake --build build --parallel

# Runtime stage: minimal image with a non-root user and curl for HEALTHCHECK.
FROM debian:bookworm-slim

RUN apt-get update && apt-get install -y --no-install-recommends \
    curl \
    && rm -rf /var/lib/apt/lists/* \
    && groupadd --system faststore \
    && useradd --system --gid faststore --no-create-home --shell /usr/sbin/nologin faststore \
    && mkdir -p /var/lib/faststore \
    && chown faststore:faststore /var/lib/faststore \
    && chmod 0700 /var/lib/faststore

COPY --from=builder /src/build/faststore /usr/local/bin/faststore
COPY demo/index.html /usr/local/share/faststore/index.html

USER faststore
VOLUME ["/var/lib/faststore"]
EXPOSE 8080

HEALTHCHECK --interval=30s --timeout=5s --start-period=5s --retries=3 \
    CMD curl --fail --silent --show-error http://127.0.0.1:8080/health >/dev/null || exit 1

# Bind 0.0.0.0 inside the container so Docker port publishing reaches the server.
ENTRYPOINT ["/usr/local/bin/faststore"]
CMD ["--host", "0.0.0.0", "--port", "8080", "--root", "/var/lib/faststore", "--ui", "/usr/local/share/faststore/index.html"]
