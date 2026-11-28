FROM debian:bookworm-slim
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
    build-essential \
    gcc-arm-linux-gnueabi \
    g++-arm-linux-gnueabi \
    meson \
    ninja-build \
    pkg-config \
    python3 \
    python3-mako \
    bison \
    flex \
    libwayland-bin \
    libexpat1-dev \
    libxml2-dev \
    xz-utils \
    bzip2 \
    file \
    patch \
    ca-certificates \
 && rm -rf /var/lib/apt/lists/*
