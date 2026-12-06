FROM debian:trixie-slim

RUN apt-get update && \
    apt-get install -y --no-install-recommends \
        make \
        qemu-system-arm \
        python3 \
        tar \
        e2fsprogs \
        dosfstools \
        mtools \
        busybox-static \
        curl \
        ca-certificates && \
    if [ "$(dpkg --print-architecture)" = "arm64" ]; then \
        apt-get install -y --no-install-recommends gcc binutils libc6-dev; \
    else \
        apt-get install -y --no-install-recommends gcc-aarch64-linux-gnu binutils-aarch64-linux-gnu; \
    fi && \
    rm -rf /var/lib/apt/lists/*

ENV MALIX_IN_DOCKER=1
WORKDIR /malix
