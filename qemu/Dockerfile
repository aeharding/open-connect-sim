# SPDX-License-Identifier: GPL-2.0-or-later
FROM debian:bookworm-slim
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
    build-essential \
    pkg-config \
    python3 \
    python3-pip \
    python3-venv \
    meson \
    ninja-build \
    bison \
    flex \
    patch \
    libglib2.0-dev \
    libpixman-1-dev \
    zlib1g-dev \
 && rm -rf /var/lib/apt/lists/*
WORKDIR /work
