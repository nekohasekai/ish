FROM debian:trixie-slim
RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        bc bison ca-certificates clang flex git libc6-dev lld llvm make perl python3 \
    && rm -rf /var/lib/apt/lists/*
