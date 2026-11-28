#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Build browser WebAssembly qemu-system-arm.js + qemu-system-arm.wasm using
# Emscripten 4.0.23 and the pinned ktock/qemu-wasm base.
set -euo pipefail

export TARGET="${TARGET:-/opt/browser-qemu}"
export CPATH="$TARGET/include"
export PKG_CONFIG_PATH="$TARGET/lib/pkgconfig"
export EM_PKG_CONFIG_PATH="$PKG_CONFIG_PATH"
JOBS="${JOBS:-$(nproc)}"

mkdir -p /work/source/qemu /work/build /out

# Emscripten may lazily compile missing sysroot objects (e.g. crt1_proxy_main.o).
# When running as an unprivileged UID against a root-owned emsdk cache, point
# both EM_CACHE and a temporary EM_CONFIG at a writable copy under /work.
if [ -d /emsdk/upstream/emscripten/cache ] && [ ! -w /emsdk/upstream/emscripten/cache ]; then
    export EM_CACHE=/work/em-cache
    if [ ! -d "$EM_CACHE/sysroot" ]; then
        cp -a /emsdk/upstream/emscripten/cache "$EM_CACHE"
    fi
fi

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
    python3 - <<'PY'
from pathlib import Path

# 1. Configure Emscripten modular ES6 factory + runtime exports + pthread pool
p = Path('/work/source/qemu/configs/meson/emscripten.txt')
s = p.read_text()
anchor = "'-sEXPORTED_RUNTIME_METHODS=addFunction,removeFunction,TTY,FS'"
repl = "'-sEXPORTED_RUNTIME_METHODS=addFunction,removeFunction,TTY,FS,callMain,PThread,HEAPU8,wasmMemory', '-sMODULARIZE=1', '-sEXPORT_NAME=createQemuArm', '-sPTHREAD_POOL_SIZE=8', '-sSTACK_SIZE=2MB'"
if repl not in s:
    assert s.count(anchor) == 2, "Unexpected emscripten.txt anchor"
    p.write_text(s.replace(anchor, repl))

# 2. Refresh env/stack on fresh TB entry so cached TBs safely run across vCPUs
tcg = Path('/work/source/qemu/tcg/wasm64/tcg-target.c.inc')
ts = tcg.read_text()
old_bind = '''    /* Initialize fundamental registers */
    tcg_wasm_out_op_idx(s, OPC_GLOBAL_GET, REG_IDX(TCG_AREG0));
    tcg_wasm_out_op(s, OPC_I64_EQZ);
    tcg_wasm_out_op_block(s, OPC_IF, BLOCK_NORET);

    ofs = tcg_wasm_out_get_ctx(s, CTX_OFFSET(env));
    tcg_wasm_out_op_ldst(s, OPC_I64_LOAD, 0, ofs);
    tcg_wasm_out_op_idx(s, OPC_GLOBAL_SET, REG_IDX(TCG_AREG0));

    ofs = tcg_wasm_out_get_ctx(s, CTX_OFFSET(stack));
    tcg_wasm_out_op_ldst(s, OPC_I64_LOAD, 0, ofs);
    tcg_wasm_out_op_idx(s, OPC_GLOBAL_SET, REG_IDX(TCG_REG_CALL_STACK));
    tcg_wasm_out_op(s, OPC_END);

    ofs = tcg_wasm_out_get_ctx(s, CTX_OFFSET(do_init));
    tcg_wasm_out_op_ldst(s, OPC_I32_LOAD, 0, ofs);
    tcg_wasm_out_op_const(s, OPC_I32_CONST, 0);
    tcg_wasm_out_op(s, OPC_I32_NE);
    tcg_wasm_out_op_block(s, OPC_IF, BLOCK_NORET);
'''
new_bind = '''    /* A cached TB can run on different vCPUs on one host thread.
     * Refresh env/stack on fresh entry, preserving Asyncify rewind globals. */
    ofs = tcg_wasm_out_get_ctx(s, CTX_OFFSET(do_init));
    tcg_wasm_out_op_ldst(s, OPC_I32_LOAD, 0, ofs);
    tcg_wasm_out_op_block(s, OPC_IF, BLOCK_NORET);

    ofs = tcg_wasm_out_get_ctx(s, CTX_OFFSET(env));
    tcg_wasm_out_op_ldst(s, OPC_I64_LOAD, 0, ofs);
    tcg_wasm_out_op_idx(s, OPC_GLOBAL_SET, REG_IDX(TCG_AREG0));

    ofs = tcg_wasm_out_get_ctx(s, CTX_OFFSET(stack));
    tcg_wasm_out_op_ldst(s, OPC_I64_LOAD, 0, ofs);
    tcg_wasm_out_op_idx(s, OPC_GLOBAL_SET, REG_IDX(TCG_REG_CALL_STACK));
'''
if new_bind not in ts:
    assert ts.count(old_bind) == 1, "Unexpected tcg-target.c.inc anchor"
    tcg.write_text(ts.replace(old_bind, new_bind))
PY
    echo "$PATCH_HASH" > "$STAMP"
fi

cp -a /plan/overlay/. /work/source/qemu/

cd /work/build
if [ ! -f build.ninja ]; then
    emconfigure /work/source/qemu/configure \
        --static --cpu=wasm64 \
        --target-list=arm-softmmu \
        --without-default-features \
        --without-default-devices \
        --with-devices-arm=cmu-lab \
        --enable-system \
        --enable-tcg \
        --enable-pixman \
        --enable-fdt=internal \
        --disable-tools \
        --disable-docs \
        --disable-pie \
        --disable-rust \
        --disable-download \
        --enable-wasm64-32bit-address-limit \
        --extra-cflags='-O2 -msimd128 -sMEMORY64=2' \
        --extra-ldflags='-sMEMORY64=2 -sMODULARIZE=1 -sEXPORT_NAME=createQemuArm -sEXPORTED_RUNTIME_METHODS=addFunction,removeFunction,TTY,FS,callMain,PThread,HEAPU8,wasmMemory -sPTHREAD_POOL_SIZE=8 -sSTACK_SIZE=2MB'
fi

ninja -j"$JOBS" qemu-system-arm.js
cp qemu-system-arm.js qemu-system-arm.wasm /out/
if [ "$(id -u)" -eq 0 ] && [ -n "${HOST_UID:-}" ] && [ -n "${HOST_GID:-}" ]; then
    chown -R "$HOST_UID:$HOST_GID" /out /work/build /work/source
fi
ls -lh /out/qemu-system-arm.js /out/qemu-system-arm.wasm
