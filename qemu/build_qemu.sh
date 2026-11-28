#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Build native qemu-system-arm with open-connect-sim CMU board & device models.
set -euo pipefail

JOBS="${JOBS:-$(nproc)}"
mkdir -p /work/source/qemu /work/build /out/data

PATCH_HASH=$(sha256sum /plan/patches/cmu-qemu.patch | awk '{print $1}')
STAMP=/work/source/.cmu-patch.sha256
if [ ! -f /work/source/qemu/configure ] || [ ! -f "$STAMP" ] || [ "$(cat "$STAMP")" != "$PATCH_HASH" ]; then
    rm -rf /work/source/qemu /work/build
    mkdir -p /work/source/qemu /work/build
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
    echo "$PATCH_HASH" > "$STAMP"
fi

cp -a /plan/overlay/. /work/source/qemu/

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
