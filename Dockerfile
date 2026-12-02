# ── Stage 1: Build C++20 Engine & WebSocket Gateway ───────────────────────────
FROM ubuntu:24.04 AS builder

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential \
    cmake \
    ninja-build \
    git \
    ca-certificates \
    libboost-dev \
    libboost-system-dev \
    nlohmann-json3-dev \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY CMakeLists.txt ./
COPY include/ include/
COPY src/ src/
COPY tests/ tests/
COPY benchmarks/ benchmarks/

RUN cmake -S . -B /build -G Ninja -DCMAKE_BUILD_TYPE=Release && \
    cmake --build /build --target orderbook_gateway orderbook_cli

# ── Stage 2: Minimal Runtime Image ────────────────────────────────────────────
FROM ubuntu:24.04 AS runtime

RUN apt-get update && apt-get install -y --no-install-recommends \
    libstdc++6 \
    python3 \
    && rm -rf /var/lib/apt/lists/*

COPY --from=builder /build/orderbook_gateway /usr/local/bin/orderbook_gateway
COPY --from=builder /build/orderbook_cli /usr/local/bin/orderbook_cli

RUN mkdir -p /data/logs /data/snapshots
VOLUME ["/data/logs", "/data/snapshots"]

EXPOSE 9001

HEALTHCHECK --interval=5s --timeout=3s --start-period=3s --retries=5 \
    CMD python3 -c "import socket; s = socket.create_connection(('127.0.0.1', 9001), 2); s.close()" || exit 1

ENTRYPOINT ["/usr/local/bin/orderbook_gateway"]
CMD ["9001", "/data/logs/gateway.log", "0.0.0.0"]
