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

# 3. Cache regular MEMFS block images in direct WASM RAM on Emscripten so vCPU
#    SDHCI reads/writes never invoke proxied POSIX pread()/pwrite() under BQL
#    (eliminates AB-BA main-thread proxy deadlocks and runs at memory bandwidth).
fp = Path('/work/source/qemu/block/file-posix.c')
fs = fp.read_text()
if 'em_ram_buf' not in fs:
    fs = fs.replace(
        '    int fd;\n    bool use_lock;',
        '    int fd;\n    bool use_lock;\n#ifdef __EMSCRIPTEN__\n    uint8_t *em_ram_buf;\n    int64_t em_ram_size;\n#endif',
        1,
    )
    fs = fs.replace(
        '#include "qemu/osdep.h"',
        '#include "qemu/osdep.h"\n#ifdef __EMSCRIPTEN__\nuint8_t *cmu_em_ram_blk_buf;\nint64_t cmu_em_ram_blk_size;\n#endif',
        1,
    )
    fs = fs.replace(
        '    ret = 0;\nfail:\n    if (ret < 0 && s->fd != -1) {',
        '''#ifdef __EMSCRIPTEN__
    if (S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= (int64_t)(1024LL * 1024LL * 1024LL)) {
        uint8_t *buf = g_try_malloc((size_t)st.st_size);
        if (buf) {
            int64_t done = 0;
            bool ok = true;
            while (done < st.st_size) {
                ssize_t n = pread(s->fd, buf + done, (size_t)MIN(st.st_size - done, 4 * 1024 * 1024), done);
                if (n <= 0) { ok = false; break; }
                done += n;
            }
            if (ok) {
                s->em_ram_buf = buf;
                s->em_ram_size = st.st_size;
                cmu_em_ram_blk_buf = buf;
                cmu_em_ram_blk_size = st.st_size;
                (void)ftruncate(s->fd, 0);
                info_report("CMU_EM_RAM_BLK cached=%" PRId64 " bytes", st.st_size);
            } else {
                g_free(buf);
                warn_report("CMU_EM_RAM_BLK read failed");
            }
        } else {
            warn_report("CMU_EM_RAM_BLK alloc failed for %" PRId64 " bytes", (int64_t)st.st_size);
        }
    }
#endif
    ret = 0;
fail:
    if (ret < 0 && s->fd != -1) {''',
        1,
    )
    fs = fs.replace(
        '''raw_co_preadv(BlockDriverState *bs, int64_t offset, int64_t bytes,
              QEMUIOVector *qiov, BdrvRequestFlags flags)
{
    return raw_co_prw(bs, &offset, bytes, qiov, QEMU_AIO_READ, flags);
}

static int coroutine_fn GRAPH_RDLOCK
raw_co_pwritev(BlockDriverState *bs, int64_t offset, int64_t bytes,
               QEMUIOVector *qiov, BdrvRequestFlags flags)
{
    return raw_co_prw(bs, &offset, bytes, qiov, QEMU_AIO_WRITE, flags);
}''',
        '''raw_co_preadv(BlockDriverState *bs, int64_t offset, int64_t bytes,
              QEMUIOVector *qiov, BdrvRequestFlags flags)
{
#ifdef __EMSCRIPTEN__
    BDRVRawState *s = bs->opaque;
    if (s->em_ram_buf) {
        if (offset < 0 || bytes < 0 || offset + bytes > s->em_ram_size) {
            return -EIO;
        }
        qemu_iovec_from_buf(qiov, 0, s->em_ram_buf + offset, bytes);
        return 0;
    }
#endif
    return raw_co_prw(bs, &offset, bytes, qiov, QEMU_AIO_READ, flags);
}

static int coroutine_fn GRAPH_RDLOCK
raw_co_pwritev(BlockDriverState *bs, int64_t offset, int64_t bytes,
               QEMUIOVector *qiov, BdrvRequestFlags flags)
{
#ifdef __EMSCRIPTEN__
    BDRVRawState *s = bs->opaque;
    if (s->em_ram_buf) {
        if (offset < 0 || bytes < 0 || offset + bytes > s->em_ram_size) {
            return -EIO;
        }
        qemu_iovec_to_buf(qiov, 0, s->em_ram_buf + offset, bytes);
        return 0;
    }
#endif
    return raw_co_prw(bs, &offset, bytes, qiov, QEMU_AIO_WRITE, flags);
}''',
        1,
    )
    fs = fs.replace(
        '''static int coroutine_fn raw_co_flush_to_disk(BlockDriverState *bs)
{
    BDRVRawState *s = bs->opaque;
    RawPosixAIOData acb;
    int ret;

    ret = fd_open(bs);''',
        '''static int coroutine_fn raw_co_flush_to_disk(BlockDriverState *bs)
{
    BDRVRawState *s = bs->opaque;
    RawPosixAIOData acb;
    int ret;
#ifdef __EMSCRIPTEN__
    if (s->em_ram_buf) {
        return 0;
    }
#endif

    ret = fd_open(bs);''',
        1,
    )
    fs = fs.replace(
        '''static int64_t raw_getlength(BlockDriverState *bs)
{
    BDRVRawState *s = bs->opaque;
    int ret;
    int64_t size;

    ret = fd_open(bs);''',
        '''static int64_t raw_getlength(BlockDriverState *bs)
{
    BDRVRawState *s = bs->opaque;
    int ret;
    int64_t size;
#ifdef __EMSCRIPTEN__
    if (s->em_ram_buf) {
        return s->em_ram_size;
    }
#endif

    ret = fd_open(bs);''',
        1,
    )
    fs = fs.replace(
        '''static int64_t coroutine_fn raw_co_getlength(BlockDriverState *bs)
{
    return raw_getlength(bs);
}''',
        '''static int64_t coroutine_fn raw_co_getlength(BlockDriverState *bs)
{
#ifdef __EMSCRIPTEN__
    BDRVRawState *s = bs->opaque;
    if (s->em_ram_buf) {
        return s->em_ram_size;
    }
#endif
    return raw_getlength(bs);
}''',
        1,
    )
    fs = fs.replace(
        '''static void raw_close(BlockDriverState *bs)
{
    BDRVRawState *s = bs->opaque;

    if (s->fd >= 0) {''',
        '''static void raw_close(BlockDriverState *bs)
{
    BDRVRawState *s = bs->opaque;
#ifdef __EMSCRIPTEN__
    if (cmu_em_ram_blk_buf == s->em_ram_buf) {
        cmu_em_ram_blk_buf = NULL;
        cmu_em_ram_blk_size = 0;
    }
    g_free(s->em_ram_buf);
    s->em_ram_buf = NULL;
    s->em_ram_size = 0;
#endif

    if (s->fd >= 0) {''',
        1,
    )
    fp.write_text(fs)

# 4. Bypass QEMU coroutine/AIO_WAIT_WHILE per 512B sector in hw/sd/sd.c on Emscripten
sdp = Path('/work/source/qemu/hw/sd/sd.c')
sds = sdp.read_text()
if 'cmu_em_ram_blk_buf' not in sds:
    sds = sds.replace(
        '''static void sd_blk_read(SDState *sd, uint64_t addr, uint32_t len)
{
    trace_sdcard_read_block(addr, len);
    addr += sd_part_offset(sd);
    if (!sd->blk || blk_pread(sd->blk, addr, len, sd->data, 0) < 0) {
        fprintf(stderr, "sd_blk_read: read error on host side\\n");
    }
}

static void sd_blk_write(SDState *sd, uint64_t addr, uint32_t len)
{
    trace_sdcard_write_block(addr, len);
    addr += sd_part_offset(sd);
    if (!sd->blk || blk_pwrite(sd->blk, addr, len, sd->data, 0) < 0) {
        fprintf(stderr, "sd_blk_write: write error on host side\\n");
    }
}''',
        '''static void sd_blk_read(SDState *sd, uint64_t addr, uint32_t len)
{
    trace_sdcard_read_block(addr, len);
    addr += sd_part_offset(sd);
#ifdef __EMSCRIPTEN__
    extern uint8_t *cmu_em_ram_blk_buf;
    extern int64_t cmu_em_ram_blk_size;
    if (cmu_em_ram_blk_buf && addr + len <= (uint64_t)cmu_em_ram_blk_size) {
        memcpy(sd->data, cmu_em_ram_blk_buf + addr, len);
        return;
    }
#endif
    if (!sd->blk || blk_pread(sd->blk, addr, len, sd->data, 0) < 0) {
        fprintf(stderr, "sd_blk_read: read error on host side\\n");
    }
}

static void sd_blk_write(SDState *sd, uint64_t addr, uint32_t len)
{
    trace_sdcard_write_block(addr, len);
    addr += sd_part_offset(sd);
#ifdef __EMSCRIPTEN__
    extern uint8_t *cmu_em_ram_blk_buf;
    extern int64_t cmu_em_ram_blk_size;
    if (cmu_em_ram_blk_buf && addr + len <= (uint64_t)cmu_em_ram_blk_size) {
        memcpy(cmu_em_ram_blk_buf + addr, sd->data, len);
        return;
    }
#endif
    if (!sd->blk || blk_pwrite(sd->blk, addr, len, sd->data, 0) < 0) {
        fprintf(stderr, "sd_blk_write: write error on host side\\n");
    }
}''',
        1,
    )
    sdp.write_text(sds)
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
