/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Original shared native/browser read-only public-probe attachment/session.
 * No image creation, media path opener, host-specific model or firmware data.
 * See SESSION-PLAN.md; actual QEMU lifecycle/ARM gates are separate. */
#include "qemu/osdep.h"
#include "qemu/main-loop.h"
#include "qemu/coroutine.h"
#include "block/block.h"
#include "block/block_int.h"
#include "crypto/hash.h"
#include "io/channel-file.h"
#include "qobject/qdict.h"
#include "system/runstate.h"
#include "session.qemu.h"
#include "profile.h"
#include "gpmi.qemu.h"
#include "apbh.h"

#define HASH_CHUNK (64 * 1024)

struct CmuStorageSession {
    MachineState *machine;
    DeviceState *apbh, *gpmi;
    BlockBackend *blk;             /* Owner ref, separate from device ref. */
    BlockDriverState *raw_tmp, *file_tmp; /* Accounted verification refs. */
    QIOChannelFile *channel;       /* Retained if channel close fails. */
    char *elf_hash, *profile_hash, *parameter_hash, *raw_hash;
    bool attempted, busy, close_requested, closed, channel_close_failed;
    bool attached_by_us, apbh_authority, gpmi_authority;
};

static CmuStorageSession *registered_session;

static bool context_ok(Error **errp)
{
    if (!bql_locked() || !qemu_in_main_thread() || qemu_in_coroutine()) {
        error_setg(errp, "CMU storage session requires BQL/main context outside a coroutine");
        return false;
    }
    return true;
}

static bool machine_ok(MachineState *m, Error **errp)
{
    const CmuStorageProfile *p = cmu_storage_public_profile();
    if (!m || OBJECT(m) != qdev_get_machine() ||
        strcmp(object_get_typename(OBJECT(m)), MACHINE_TYPE_NAME("cmu150-storage-test")) ||
        m->smp.cpus != p->cpus || m->ram_size != p->ram_bytes ||
        (m->maxram_size && m->maxram_size != p->ram_bytes) || m->ram_slots ||
        !m->kernel_filename || !m->kernel_filename[0] ||
        (m->initrd_filename && m->initrd_filename[0]) ||
        (m->dtb && m->dtb[0]) || (m->dumpdtb && m->dumpdtb[0]) ||
        (m->shim_filename && m->shim_filename[0]) || (m->firmware && m->firmware[0]) ||
        (m->kernel_cmdline && m->kernel_cmdline[0]) || runstate_is_running()) {
        error_setg(errp, "CMU storage requires the closed one-CPU/128MiB public test boot");
        return false;
    }
    return true;
}

static bool device_types_ok(DeviceState *apbh, DeviceState *gpmi)
{
    return apbh && gpmi &&
        !strcmp(object_get_typename(OBJECT(apbh)), APBH_QOM_TYPE) &&
        !strcmp(object_get_typename(OBJECT(gpmi)), GPMI_QOM_TYPE);
}

CmuStorageSession *cmu_storage_session_new(MachineState *machine,
                                          DeviceState *apbh, DeviceState *gpmi,
                                          Error **errp)
{
    CmuStorageSession *s;
    if (!context_ok(errp) || !machine_ok(machine, errp)) {
        return NULL;
    }
    if (registered_session || !device_types_ok(apbh, gpmi)) {
        error_setg(errp, "CMU storage requires one session and explicit original device handles");
        return NULL;
    }
    s = g_new0(CmuStorageSession, 1);
    s->machine = machine;
    s->apbh = apbh;
    s->gpmi = gpmi;
    object_ref(OBJECT(machine));
    object_ref(OBJECT(apbh));
    object_ref(OBJECT(gpmi));
    registered_session = s;
    return s;
}

static bool hash_file(CmuStorageSession *s, const char *filename,
                      uint64_t bytes, char **digest, Error **errp)
{
    uint8_t buffer[HASH_CHUNK];
    struct stat before, after;
    g_autoptr(QCryptoHash) hash = NULL;
    bool ok = false;
    if (!filename || !filename[0] || strlen(filename) > 4096) {
        error_setg(errp, "Missing bounded public storage input path");
        return false;
    }
    /* Nonblocking open prevents a foreign FIFO from hanging before fstat. */
    s->channel = qio_channel_file_new_path(filename, O_RDONLY | O_NONBLOCK, 0, errp);
    if (!s->channel) {
        return false;
    }
    if (fstat(s->channel->fd, &before) < 0 || !S_ISREG(before.st_mode) ||
        before.st_size < 0 || (uint64_t)before.st_size != bytes) {
        error_setg(errp, "Public storage input is not an exact-size regular file");
        goto out;
    }
    hash = qcrypto_hash_new(QCRYPTO_HASH_ALGO_SHA256, errp);
    if (!hash) {
        goto out;
    }
    for (uint64_t offset = 0; offset < bytes;) {
        size_t chunk = MIN(bytes - offset, sizeof(buffer));
        if (s->close_requested ||
            qio_channel_read_all(QIO_CHANNEL(s->channel), (char *)buffer, chunk, errp) < 0 ||
            qcrypto_hash_update(hash, buffer, chunk, errp) < 0) {
            if (s->close_requested && (!errp || !*errp)) {
                error_setg(errp, "CMU storage verification was interrupted by close");
            }
            goto out;
        }
        offset += chunk;
    }
    if (qio_channel_read_all_eof(QIO_CHANNEL(s->channel), (char *)buffer, 1, errp) != 0 ||
        fstat(s->channel->fd, &after) < 0 || after.st_size != before.st_size ||
        after.st_dev != before.st_dev || after.st_ino != before.st_ino) {
        if (!errp || !*errp) {
            error_setg(errp, "Public storage input changed or has trailing data");
        }
        goto out;
    }
    ok = qcrypto_hash_finalize_digest(hash, digest, errp) == 0;
out:
    {
        Error *close_error = NULL;
        if (qio_channel_close(QIO_CHANNEL(s->channel), &close_error) < 0) {
            s->channel_close_failed = true;
            if (ok || !errp || !*errp) {
                error_propagate(errp, close_error);
            } else {
                error_free(close_error);
            }
            return false; /* Keep diagnostic/channel ownership; no false CLOSED. */
        }
    }
    object_unref(OBJECT(s->channel));
    s->channel = NULL;
    return ok;
}

static bool graph_ok(CmuStorageSession *s, bool take_refs, Error **errp)
{
    const CmuStorageProfile *p = cmu_storage_public_profile();
    const int forbidden = BDRV_O_RDWR | BDRV_O_ALLOW_RDWR | BDRV_O_RESIZE |
        BDRV_O_SNAPSHOT | BDRV_O_TEMPORARY | BDRV_O_COPY_ON_READ | BDRV_O_UNMAP |
        BDRV_O_INACTIVE | BDRV_O_NO_IO | BDRV_O_CHECK | BDRV_O_AUTO_RDONLY;
    BlockDriverState *raw, *file;
    BdrvChild *child;
    GRAPH_RDLOCK_GUARD_MAINLOOP();
    raw = bdrv_find_node(p->raw_node);
    file = bdrv_find_node(p->file_node);
    if (!raw || !file || raw == file ||
        strcmp(bdrv_get_format_name(raw), "raw") ||
        strcmp(bdrv_get_format_name(file), "file") || raw->probed || file->probed ||
        raw->force_share || file->force_share || !raw->options ||
        !bdrv_is_read_only(raw) || !bdrv_is_read_only(file) ||
        (bdrv_get_flags(raw) & forbidden) || (bdrv_get_flags(file) & forbidden) ||
        bdrv_get_aio_context(raw) != qemu_get_aio_context() ||
        bdrv_get_aio_context(file) != qemu_get_aio_context() ||
        qdict_haskey(raw->options, "offset") || qdict_haskey(raw->options, "size")) {
        error_setg(errp, "CMU storage requires exact read-only raw/file nodes without force-share");
        return false;
    }
    child = QLIST_FIRST(&raw->children);
    if (!child || strcmp(child->name, "file") || child->bs != file ||
        QLIST_NEXT(child, next) || !QLIST_EMPTY(&file->children) ||
        (s->raw_tmp && s->raw_tmp != raw) || (s->file_tmp && s->file_tmp != file) ||
        (s->blk && blk_bs(s->blk) != raw)) {
        error_setg(errp, "CMU storage node topology differs from the closed raw/file graph");
        return false;
    }
    if (take_refs) {
        assert(!s->raw_tmp && !s->file_tmp);
        bdrv_ref(raw);
        bdrv_ref(file);
        s->raw_tmp = raw;
        s->file_tmp = file;
    }
    return true;
}

static bool lengths_ok(CmuStorageSession *s, Error **errp)
{
    uint64_t bytes = cmu_storage_public_profile()->raw_bytes;
    int64_t raw = s->blk ? blk_getlength(s->blk) : bdrv_getlength(s->raw_tmp);
    int64_t file = bdrv_getlength(s->file_tmp);
    if (raw < 0 || file < 0 || (uint64_t)raw != bytes || (uint64_t)file != bytes) {
        error_setg(errp, "CMU storage requires exact raw and file lengths including OOB");
        return false;
    }
    return true;
}

static bool hash_medium(CmuStorageSession *s, Error **errp)
{
    uint8_t buffer[HASH_CHUNK];
    uint64_t bytes = cmu_storage_public_profile()->raw_bytes;
    g_autoptr(QCryptoHash) hash = qcrypto_hash_new(QCRYPTO_HASH_ALGO_SHA256, errp);
    if (!hash) {
        return false;
    }
    for (uint64_t offset = 0; offset < bytes;) {
        int64_t chunk = MIN(bytes - offset, sizeof(buffer));
        if (s->close_requested) {
            error_setg(errp, "CMU storage verification was interrupted by close");
            return false;
        }
        if (blk_pread(s->blk, offset, chunk, buffer, 0) < 0) {
            error_setg(errp, "CMU storage medium read failed during verification");
            return false;
        }
        if (qcrypto_hash_update(hash, buffer, chunk, errp) < 0) {
            return false;
        }
        offset += chunk;
    }
    return qcrypto_hash_finalize_digest(hash, &s->raw_hash, errp) == 0;
}

static void release_temporary_nodes(CmuStorageSession *s)
{
    if (s->raw_tmp) {
        bdrv_unref(s->raw_tmp);
        s->raw_tmp = NULL;
    }
    if (s->file_tmp) {
        bdrv_unref(s->file_tmp);
        s->file_tmp = NULL;
    }
}

static bool candidate_ok(CmuStorageSession *s, Error **errp)
{
    if (!qdev_is_realized(s->apbh) || !qdev_is_realized(s->gpmi) ||
        blk_by_dev(s->gpmi) || !cmu_gpmi_is_quiescent(s->gpmi) ||
        !cmu_gpmi_matches_apbh(s->gpmi, s->apbh)) {
        error_setg(errp, "CMU storage candidate is foreign, occupied or no longer the fresh board connection");
        return false;
    }
    return true;
}

static bool config_ok(NandConfig *config, Error **errp)
{
    g_autofree char *digest = NULL;
    if (!cmu_storage_make_config(config) ||
        qcrypto_hash_digest(QCRYPTO_HASH_ALGO_SHA256, config->parameters,
                            sizeof(config->parameters), &digest, errp) < 0) {
        return false;
    }
    if (strcmp(digest, cmu_storage_public_profile()->parameter_sha256)) {
        error_setg(errp, "Constructed CMU storage ONFI profile differs from its exact identity");
        return false;
    }
    return true;
}

bool cmu_storage_session_attach_named(CmuStorageSession *s,
                                     const CmuStorageSessionOptions *o,
                                     Error **errp)
{
    const CmuStorageProfile *p = cmu_storage_public_profile();
    CmuStorageAdmission a = {0};
    NandConfig config;
    uint64_t perm, shared;
    bool ok = false;
    if (!context_ok(errp)) {
        return false;
    }
    if (!s || s != registered_session || s->attempted || s->closed || s->busy ||
        !o || !o->role || strcmp(o->role, p->role) ||
        !o->delegate_apbh_lifecycle || !o->delegate_gpmi_lifecycle) {
        error_setg(errp, "CMU storage requires a single fresh explicitly delegated attachment");
        return false;
    }
    s->attempted = true;
    s->busy = true;
    if (!machine_ok(s->machine, errp) || !candidate_ok(s, errp) ||
        !hash_file(s, s->machine->kernel_filename, p->elf_bytes, &s->elf_hash, errp) ||
        !hash_file(s, o->profile_filename, p->profile_bytes, &s->profile_hash, errp) ||
        !hash_file(s, o->parameters_filename, p->parameter_bytes, &s->parameter_hash, errp) ||
        !config_ok(&config, errp) || !graph_ok(s, true, errp) ||
        !lengths_ok(s, errp)) {
        goto out;
    }
    s->blk = blk_new_with_bs(s->raw_tmp, BLK_PERM_CONSISTENT_READ,
                             BLK_PERM_CONSISTENT_READ, errp);
    if (!s->blk) {
        goto out;
    }
    blk_get_perm(s->blk, &perm, &shared);
    if (perm != BLK_PERM_CONSISTENT_READ || shared != BLK_PERM_CONSISTENT_READ ||
        blk_get_attached_dev(s->blk) || blk_get_aio_context(s->blk) != qemu_get_aio_context()) {
        error_setg(errp, "CMU storage backend permissions/context differ");
        goto out;
    }
    if (!hash_medium(s, errp) || !lengths_ok(s, errp) || !graph_ok(s, false, errp)) {
        goto out;
    }
    a = (CmuStorageAdmission){
        .machine = p->machine, .role = o->role, .profile_id = p->id,
        .cpus = s->machine->smp.cpus, .ram_bytes = s->machine->ram_size,
        .elf_bytes = p->elf_bytes, .profile_bytes = p->profile_bytes,
        .parameter_bytes = p->parameter_bytes, .raw_bytes = p->raw_bytes,
        .elf_sha256 = s->elf_hash, .profile_sha256 = s->profile_hash,
        .parameter_sha256 = s->parameter_hash, .raw_sha256 = s->raw_hash,
    };
    if (!cmu_storage_admit_public(&a) || s->close_requested) {
        error_setg(errp, "CMU storage input tuple/digests differ or close was requested");
        goto out;
    }
    /* A pure ownership snapshot is not a lease across the reads above. */
    if (!machine_ok(s->machine, errp) || !candidate_ok(s, errp) ||
        !cmu_gpmi_attach_readonly(s->gpmi, s->blk, p->role, &config, errp)) {
        goto out;
    }
    s->attached_by_us = true; /* Rights over our backend, not the whole device. */
    if (blk_get_attached_dev(s->blk) != s->gpmi ||
        !cmu_gpmi_matches_apbh(s->gpmi, s->apbh) || s->close_requested) {
        error_setg(errp, "CMU storage connection changed before lifecycle adoption");
        goto out;
    }
    s->apbh_authority = o->delegate_apbh_lifecycle;
    s->gpmi_authority = o->delegate_gpmi_lifecycle;
    release_temporary_nodes(s);
    ok = true;
out:
    s->busy = false;
    return ok; /* Caller closes all acquired resources on failure. */
}

bool cmu_storage_session_close(CmuStorageSession *s, Error **errp)
{
    if (!context_ok(errp)) {
        return false;
    }
    if (!s || s != registered_session) {
        error_setg(errp, "Unknown CMU storage session");
        return false;
    }
    if (s->closed) {
        return true;
    }
    s->close_requested = true;
    if (s->busy) {
        error_setg(errp, "CMU storage verification/close still owns live resources");
        return false;
    }
    if ((s->apbh_authority || s->gpmi_authority) && runstate_is_running()) {
        error_setg(errp, "Stop guest producers before closing CMU storage devices");
        return false;
    }
    s->busy = true;
    if (s->apbh_authority && qdev_is_realized(s->apbh)) {
        qdev_unrealize(s->apbh);
    }
    if (s->gpmi_authority && qdev_is_realized(s->gpmi)) {
        qdev_unrealize(s->gpmi); /* Own wrapper drains borrowed NAND buffers. */
    }
    if (s->attached_by_us && s->blk && blk_get_attached_dev(s->blk) == s->gpmi) {
        /* Late adoption refusal: only release our own quiescent frontend;
         * never unrealize a device we did not acquire authority over. */
        if (!cmu_gpmi_is_quiescent(s->gpmi)) {
            error_setg(errp, "CMU storage late-adoption cleanup still has device work");
            goto failed;
        }
        if (!cmu_gpmi_detach_readonly(s->gpmi, errp)) {
            goto failed;
        }
    }
    if (s->blk && blk_get_attached_dev(s->blk)) {
        error_setg(errp, "CMU storage backend retains a device owner");
        goto failed;
    }
    if (s->gpmi_authority && !cmu_gpmi_is_quiescent(s->gpmi)) {
        error_setg(errp, "CMU storage still has controller/chip work");
        goto failed;
    }
    if (s->channel_close_failed || s->channel) {
        error_setg(errp, "CMU storage public input channel did not close cleanly");
        goto failed;
    }
    /* Drop our wrapper references while the independent backend owner still
     * exists. Device callbacks are detached, reads terminal, BHs deleted for
     * adopted devices. Borrowed foreign devices are merely unreferenced. */
    object_unref(OBJECT(s->gpmi));
    object_unref(OBJECT(s->apbh));
    s->gpmi = s->apbh = NULL;
    if (s->blk) {
        blk_unref(s->blk); /* Device ref already gone; owner ref is last. */
        s->blk = NULL;
    }
    release_temporary_nodes(s);
    object_unref(OBJECT(s->machine));
    s->machine = NULL;
    g_clear_pointer(&s->elf_hash, g_free);
    g_clear_pointer(&s->profile_hash, g_free);
    g_clear_pointer(&s->parameter_hash, g_free);
    g_clear_pointer(&s->raw_hash, g_free);
    s->apbh_authority = s->gpmi_authority = s->attached_by_us = false;
    s->closed = true;
    s->busy = false;
    return true;
failed:
    s->busy = false;
    return false; /* Keep references: no clean-close or graph-close permission. */
}

bool cmu_storage_session_free(CmuStorageSession *s, Error **errp)
{
    if (!context_ok(errp)) {
        return false;
    }
    if (!s || s != registered_session || !s->closed || s->busy) {
        error_setg(errp, "Close CMU storage session successfully before freeing it");
        return false;
    }
    registered_session = NULL;
    g_free(s);
    return true;
}

bool cmu_storage_session_close_active(Error **errp)
{
    CmuStorageSession *s;
    if (!context_ok(errp)) {
        return false;
    }
    s = registered_session;
    if (!s) {
        return true;
    }
    return cmu_storage_session_close(s, errp) && cmu_storage_session_free(s, errp);
}
