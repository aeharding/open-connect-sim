#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Build native static qemu-arm (user-mode with CMU_QEMU_SELF_EXEC) and
# qemu-system-arm (full-system CMU board & device models).
set -euo pipefail

JOBS="${JOBS:-$(nproc)}"
QEMU_USER_ONLY="${QEMU_USER_ONLY:-0}"
mkdir -p /work/source/qemu /work/build /work/build-user /out/data

PATCH_HASH=$(cat /plan/patches/cmu-qemu.patch /plan/patches/cmu-qemu-user.patch | sha256sum | awk '{print $1}')
STAMP=/work/source/.cmu-patch.sha256
if [ ! -f /work/source/qemu/configure ] || [ ! -f "$STAMP" ] || [ "$(cat "$STAMP")" != "$PATCH_HASH" ]; then
    rm -rf /work/source/qemu /work/build /work/build-user
    mkdir -p /work/source/qemu /work/build /work/build-user
    tar -xf /work/downloads/qemu.tar.gz -C /work/source/qemu --strip-components=1
    mkdir -p /work/source/qemu/subprojects/dtc /work/source/qemu/subprojects/keycodemapdb
    tar -xf /work/downloads/dtc.tar.gz -C /work/source/qemu/subprojects/dtc --strip-components=1
    tar -xf /work/downloads/keycodemapdb.tar.gz -C /work/source/qemu/subprojects/keycodemapdb --strip-components=1
    for dep in berkeley-softfloat-3 berkeley-testfloat-3; do
        mkdir -p "/work/source/qemu/subprojects/$dep"
        tar -xf "/work/downloads/$dep.tar.gz" -C "/work/source/qemu/subprojects/$dep" --strip-components=1
        cp -a "/work/source/qemu/subprojects/packagefiles/$dep/." "/work/source/qemu/subprojects/$dep/"
    done
    patch -d /work/source/qemu -p1 < /plan/patches/cmu-qemu.patch
    patch -d /work/source/qemu -p1 < /plan/patches/cmu-qemu-user.patch
    echo "$PATCH_HASH" > "$STAMP"
fi

cp -a /plan/overlay/. /work/source/qemu/

echo "=== Building static qemu-arm (linux-user) ==="
cd /work/build-user
if [ ! -f build.ninja ]; then
    /work/source/qemu/configure \
        --cc=gcc --cxx=g++ \
        --target-list=arm-linux-user \
        --static \
        --without-default-features \
        --disable-system \
        --enable-linux-user \
        --enable-tcg \
        --disable-tools \
        --disable-docs \
        --disable-rust \
        --disable-download
fi
ninja -j"$JOBS" qemu-arm
cp qemu-arm /out/qemu-arm
echo "Built /out/qemu-arm successfully"

if [ "$QEMU_USER_ONLY" = "1" ]; then
    exit 0
fi

echo "=== Building qemu-system-arm (full-system) ==="
cd /work/build
if [ ! -f build.ninja ]; then
    /work/source/qemu/configure \
        --cc=gcc --cxx=g++ \
        --target-list=arm-softmmu \
        --without-default-features \
        --without-default-devices \
        --with-devices-arm=cmu-lab \
        --enable-system \
        --enable-tcg \
        --enable-vnc \
        --enable-pixman \
        --enable-fdt=internal \
        --disable-tools \
        --disable-docs \
        --disable-rust \
        --disable-download
fi

ninja -j"$JOBS" qemu-system-arm
cp qemu-system-arm /out/qemu-system-arm
if [ -d /work/source/qemu/pc-bios/keymaps ]; then
    cp -a /work/source/qemu/pc-bios/keymaps /out/data/
fi
echo "Built /out/qemu-system-arm successfully"
