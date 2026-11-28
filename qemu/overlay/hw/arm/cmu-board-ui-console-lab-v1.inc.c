/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Original CMU qualification board fragment. Include ONCE at the end of
 * hw/arm/sabrelite.c, after its static board functions. Do not compile as a
 * separate translation unit. SABRE implementation/behavior remains upstream;
 * the guarded SPI choice must still recognize the cmu150 parent type.
 *
 * Incomplete CMU model, no hardware qualification or invented factory medium.
 * Shared native/browser code; native frame output is an opt-in fixed capture.
 */

#include "block/block.h"
#include "hw/core/sysbus.h"
#include "hw/i2c/i2c.h"
#include "hw/dma/cmu-apbh/apbh.h"
#include "hw/dma/cmu-apbh/gpmi.qemu.h"
#include "hw/dma/cmu-apbh/profile.h"
#include "hw/dma/cmu-apbh/session.qemu.h"
#include "hw/misc/cmu-caam/caam.qemu.h"
#include "hw/misc/cmu-vivante-control-v10/vivante_control.qemu.h"
#include "hw/misc/cmu-vivante-control-v10/vivante_queue.qemu.h"
#include "hw/misc/cmu-functional-fb-v1/functional_fb.qemu.h"
#include "hw/misc/cmu-functional-fb-v1/functional_fb_console.qemu.h"
#include "qemu/error-report.h"
#include "system/system.h"
#include "hw/sd/sd.h"
#include "hw/usb/usb.h"
#include "hw/misc/cmu-vip-startup-cadence-v5/vip_startup.qemu.h"
#include "hw/misc/cmu-host-blit-v1/host_blit.qemu.h"
#include "hw/misc/cmu-host-gl-v1/host_gl.qemu.h"

/* Creator ref is retained through initialization. A successful child property
 * adds a distinct parent ref; realization also has its upstream bus ownership.
 * Flags authorize unwind of OUR work only, never a pre-existing child/window.
 * Successful initialization drops creator refs and leaves named/bus ownership;
 * a successful session additionally owns its own pins and delegated teardown.
 */
typedef struct CmuBoardChild {
    DeviceState *dev;
    bool parented;
    bool mapped[2];
    bool irq_connected[2];
} CmuBoardChild;

/* This child is a plain DeviceState: never use SysBus release/mapping APIs. */
typedef struct CmuBoardConsoleChild {
    DeviceState *dev;
    bool parented;
} CmuBoardConsoleChild;

typedef struct CmuBoardDevices {
    CmuBoardChild apbh, gpmi, caam, vivante, vivante2d, vivantevg, framebuffer;
    CmuBoardConsoleChild console;
} CmuBoardDevices;

#define CMU_FUNCTIONAL_FB_ADDR 0x02600000u
#define CMU_FUNCTIONAL_FB_SIZE 0x00200000u
/* Original IPU0 sync/error GIC inputs; architectural IDs are these plus32. */
#define CMU_FUNCTIONAL_FB_SYNC_IRQ 6u
#define CMU_FUNCTIONAL_FB_ERROR_IRQ 5u

static void cmu150_board_fatal(Error *original, Error *cleanup)
{
    if (original) {
        error_report_err(original);
    }
    if (cleanup) {
        error_report_err(cleanup);
    }
    /* Terminal failure. In particular, failed session close must not fall
     * through to global graph destruction with live borrowed resources. */
    exit(EXIT_FAILURE);
}

static bool cmu150_storage_boot_ok(MachineState *machine, Error **errp)
{
    const CmuStorageProfile *profile = cmu_storage_public_profile();

    /* This check runs BEFORE sabrelite_init's synchronous arm_load_kernel.
     * Immutable runner-side actual-byte admission is also mandatory before
     * launching QEMU. The later session hashes are pre-execution checks,
     * NOT pre-loader checks. Closed runners reject extra argv/boot fields. */
    if (strcmp(object_get_typename(OBJECT(machine)),
               MACHINE_TYPE_NAME("cmu150-storage-test")) ||
        machine->smp.cpus != profile->cpus ||
        machine->ram_size != profile->ram_bytes ||
        (machine->maxram_size && machine->maxram_size != profile->ram_bytes) ||
        machine->ram_slots || !machine->kernel_filename ||
        strcmp(machine->kernel_filename, "/cmu-inputs/kernel.elf") ||
        (machine->kernel_cmdline && machine->kernel_cmdline[0]) ||
        (machine->initrd_filename && machine->initrd_filename[0]) ||
        (machine->dtb && machine->dtb[0]) ||
        (machine->dumpdtb && machine->dumpdtb[0]) ||
        (machine->shim_filename && machine->shim_filename[0]) ||
        (machine->firmware && machine->firmware[0]) || qtest_enabled()) {
        error_setg(errp, "CMU storage test requires one CPU, 128MiB, the fixed public kernel path and no extra boot inputs");
        return false;
    }
    return true;
}

static bool cmu150_prepare_child(MachineState *machine, CmuBoardChild *child,
                                 const char *name, const char *type, Error **errp)
{
    if (object_property_find(OBJECT(machine), name)) {
        error_setg(errp, "CMU board child '%s' already exists", name);
        return false;
    }
    child->dev = qdev_new(type); /* Creator reference, not consumed by realize. */
    if (!object_property_try_add_child(OBJECT(machine), name,
                                       OBJECT(child->dev), errp)) {
        return false;
    }
    child->parented = true;
    return true;
}

static bool cmu150_create_child(MachineState *machine, CmuBoardChild *child,
                                const char *name, const char *type, Error **errp)
{
    return cmu150_prepare_child(machine, child, name, type, errp) &&
           sysbus_realize(SYS_BUS_DEVICE(child->dev), errp);
}

static bool cmu150_create_gc320_child(MachineState *machine, CmuBoardChild *child,
                                      Error **errp)
{
    if (!cmu150_prepare_child(machine, child, "vivante-control-2d",
                              VIV_CONTROL_QOM_TYPE, errp)) {
        return false;
    }
    /* Closed virtual 2D target only. The component locks this choice at its
     * first realize entry, including failures; no live identity mutation. */
    if (!cmu_vivante_control_select_target(child->dev,
                                          VIV_CONTROL_VIRTUAL_GC320_RESET_CONTROL)) {
        error_setg(errp, "CMU virtual GC320 target selection failed before realize");
        return false;
    }
    return sysbus_realize(SYS_BUS_DEVICE(child->dev), errp);
}

static bool cmu150_create_queue_child(MachineState *machine, CmuBoardChild *child,
                                      Error **errp)
{
    if (!cmu150_prepare_child(machine, child, "vivante-control-2d",
                              VIV_QUEUE_QOM_TYPE, errp)) {
        return false;
    }
    if (!cmu_vivante_queue_configure_ram(child->dev, FSL_IMX6_MMDC_ADDR,
                                         machine->ram_size)) {
        error_setg(errp, "Functional virtual GPU rejected its declared RAM window");
        return false;
    }
    return sysbus_realize(SYS_BUS_DEVICE(child->dev), errp);
}

static bool cmu150_console_selected(MachineState *machine)
{
    return object_dynamic_cast(OBJECT(machine),
        MACHINE_TYPE_NAME("cmu150-ui-console-lab-v1")) != NULL;
}

static bool cmu150_create_console_child(MachineState *machine,
                                        CmuBoardConsoleChild *child, Error **errp)
{
    if (object_property_find(OBJECT(machine), "cmu-frame-console")) {
        error_setg(errp, "CMU completed-frame console child already exists");
        return false;
    }
    child->dev = qdev_new(FFB_CONSOLE_QOM_TYPE);
    if (!object_property_try_add_child(OBJECT(machine), "cmu-frame-console",
                                       OBJECT(child->dev), errp)) {
        return false;
    }
    child->parented = true;
    return qdev_realize(child->dev, NULL, errp);
}

static void cmu150_release_console_child(CmuBoardConsoleChild *child)
{
    if (!child->dev) {
        return;
    }
    cmu_functional_fb_console_close(child->dev);
    if (qdev_is_realized(child->dev)) {
        qdev_unrealize(child->dev);
    }
    if (child->parented) {
        object_unparent(OBJECT(child->dev));
        child->parented = false;
    }
    /* An already-bound producer owns a separate immutable context pin. */
    object_unref(OBJECT(child->dev));
    child->dev = NULL;
}

static bool cmu150_create_framebuffer_child(MachineState *machine,
                                            CmuBoardChild *child,
                                            CmuBoardConsoleChild *console, Error **errp)
{
    if (!cmu150_prepare_child(machine, child, "cmu-functional-framebuffer",
                              FFB_QOM_TYPE, errp)) {
        return false;
    }
    if (cmu150_console_selected(machine) &&
        !cmu150_create_console_child(machine, console, errp)) {
        return false;
    }
    if (object_dynamic_cast(OBJECT(machine),
                            MACHINE_TYPE_NAME("cmu150-functional-ui-frame-ram-v2"))) {
        qdev_prop_set_bit(child->dev, "programmed-ram-v2", true);
    }
    if (!cmu_functional_fb_configure_ram(child->dev, FSL_IMX6_MMDC_ADDR,
                                         machine->ram_size)) {
        error_setg(errp, "Functional framebuffer rejected its declared RAM window");
        return false;
    }
    if (console->dev &&
        !cmu_functional_fb_console_bind(console->dev, child->dev, errp)) {
        return false;
    }
    return sysbus_realize(SYS_BUS_DEVICE(child->dev), errp);
}

static bool cmu150_map_owned(CmuBoardChild *child, unsigned index,
                             hwaddr address, uint64_t size, Error **errp)
{
    SysBusDevice *dev = SYS_BUS_DEVICE(child->dev);
    MemoryRegionSection existing;

    if (index >= G_N_ELEMENTS(child->mapped) || !sysbus_has_mmio(dev, index) ||
        memory_region_size(sysbus_mmio_get_region(dev, index)) != size ||
        dev->mmio[index].addr != (hwaddr)-1) {
        error_setg(errp, "CMU device window does not match its closed SoC resource");
        return false;
    }
    existing = memory_region_find(get_system_memory(), address, size);
    if (existing.mr) {
        memory_region_unref(existing.mr);
        error_setg(errp, "CMU device window at 0x%" HWADDR_PRIx " is occupied", address);
        return false;
    }
    sysbus_mmio_map(dev, index, address);
    child->mapped[index] = true;
    return true;
}

static bool cmu150_connect_owned_irq(CmuBoardChild *child, unsigned output,
                                     FslIMX6State *soc, unsigned input,
                                     Error **errp)
{
    SysBusDevice *dev = SYS_BUS_DEVICE(child->dev);
    if (output >= G_N_ELEMENTS(child->irq_connected) || !sysbus_has_irq(dev, output) ||
        sysbus_is_irq_connected(dev, output)) {
        error_setg(errp, "CMU device IRQ output is missing or already owned");
        return false;
    }
    /* SoC external interrupt inputs, NOT architectural GIC IDs (+32). */
    sysbus_connect_irq(dev, output,
                       qdev_get_gpio_in(DEVICE(&soc->a9mpcore), input));
    child->irq_connected[output] = true;
    return true;
}

static void cmu150_release_child(CmuBoardChild *child)
{
    SysBusDevice *dev;
    if (!child->dev) {
        return;
    }
    dev = SYS_BUS_DEVICE(child->dev);
    for (unsigned i = 0; i < G_N_ELEMENTS(child->irq_connected); ++i) {
        if (child->irq_connected[i]) {
            sysbus_connect_irq(dev, i, NULL);
            child->irq_connected[i] = false;
        }
    }
    for (unsigned i = G_N_ELEMENTS(child->mapped); i-- > 0;) {
        if (child->mapped[i]) {
            /* Pinned SYSBUS has no unmap API. Mirror its public mapping ledger
             * while removing only the region that THIS initializer mapped. */
            memory_region_del_subregion(get_system_memory(),
                                         sysbus_mmio_get_region(dev, i));
            dev->mmio[i].addr = (hwaddr)-1;
            child->mapped[i] = false;
        }
    }
    if (child->parented) {
        object_unparent(OBJECT(child->dev)); /* Also drops upstream bus ownership. */
        child->parented = false;
    }
    object_unref(OBJECT(child->dev)); /* Release creator ref last. */
    child->dev = NULL;
}

static void cmu150_unwind_devices(CmuBoardDevices *devices)
{
    /* Only fresh board-created devices reach here. A failed session was closed
     * successfully first. Corrected GPMI removes only its owned peer and drains
     * issued reads before APBH's BH is deleted. No borrowed foreign teardown. */
    /* Caller has already detached the CCM clock reference. */
    if (devices->framebuffer.dev && qdev_is_realized(devices->framebuffer.dev)) {
        qdev_unrealize(devices->framebuffer.dev);
    }
    /* Stop the producer before closing/releasing its plain console sink. */
    cmu150_release_console_child(&devices->console);
    if (devices->vivantevg.dev && qdev_is_realized(devices->vivantevg.dev)) {
        qdev_unrealize(devices->vivantevg.dev); /* Independent timer and state. */
    }
    if (devices->vivante2d.dev && qdev_is_realized(devices->vivante2d.dev)) {
        qdev_unrealize(devices->vivante2d.dev); /* Independent timer and state. */
    }
    if (devices->vivante.dev && qdev_is_realized(devices->vivante.dev)) {
        qdev_unrealize(devices->vivante.dev); /* Cancel/free timer before unmap. */
    }
    if (devices->caam.dev && qdev_is_realized(devices->caam.dev)) {
        qdev_unrealize(devices->caam.dev);
    }
    if (devices->gpmi.dev && qdev_is_realized(devices->gpmi.dev)) {
        qdev_unrealize(devices->gpmi.dev);
    }
    if (devices->apbh.dev && qdev_is_realized(devices->apbh.dev)) {
        qdev_unrealize(devices->apbh.dev);
    }
    cmu150_release_child(&devices->gpmi);
    cmu150_release_child(&devices->apbh);
    cmu150_release_child(&devices->caam);
    cmu150_release_child(&devices->vivantevg);
    cmu150_release_child(&devices->vivante2d);
    cmu150_release_child(&devices->vivante);
    cmu150_release_child(&devices->framebuffer);
}

static bool cmu150_vivante_fixed_inputs(DeviceState *dev, const char *instance,
                                       const char *target, Error **errp)
{
    /* Explicit diagnostic inputs: no engine accepts jobs or borrows callbacks.
     * Fixed virtual rail/clock, not an assertion of actual CCM/silicon state. */
    static const VivControlInputs pins = {true, true, true, 0};
    if (!cmu_vivante_control_set_inputs(dev, &pins)) {
        error_setg(errp, "CMU Vivante reset-control rejected fixed virtual inputs");
        return false;
    }
    info_report("CMU_VIVANTE_INPUT_POLICY name=fixed-virtual-run-v1 instance=%s target=%s "
                "powered=1 clocked=1 quiescent=1 busy=0 ccm_binding=none "
                "hardware=unqualified revision=unsupported features=unsupported "
                "jobs=unsupported dma=unsupported irq=unsupported", instance, target);
    return true;
}

static bool cmu150_queue_fixed_inputs(DeviceState *dev, Error **errp)
{
    /* External rails/clock are fixed; the adapter derives its own engine work. */
    static const VivControlInputs pins = {true, true, true, 0};
    if (!cmu_vivante_queue_set_inputs(dev, &pins)) {
        error_setg(errp, "Functional virtual GPU rejected fixed external inputs");
        return false;
    }
    info_report("CMU_VIRTUAL_GPU_POLICY profile=functional-virtual-gpu-queue-v1 "
                "physical=unqualified engine_work=derived pixels=unsupported");
    return true;
}

static const CmuStorageSessionOptions cmu150_storage_options = {
    .role = "nand-raw",
    .profile_filename = "/cmu-inputs/profile.json",
    .parameters_filename = "/cmu-inputs/parameters.bin",
    .delegate_apbh_lifecycle = true,
    .delegate_gpmi_lifecycle = true,
};

static bool cmu150_storage_attach(MachineState *machine, DeviceState *apbh,
                                  DeviceState *gpmi, Error **errp)
{
    CmuStorageSession *session;
    Error *original = NULL;
    Error *cleanup = NULL;

    /* The runner preopens the sole named raw/file graph from the fixed
     * /cmu-inputs/nand-raw.bin. This board never opens the medium path.
     * Only these freshly created, board-owned devices may be delegated. */
    session = cmu_storage_session_new(machine, apbh, gpmi, &original);
    if (!session) {
        error_propagate(errp, original);
        return false;
    }
    if (!cmu_storage_session_attach_named(session, &cmu150_storage_options, &original)) {
        if (!cmu_storage_session_close(session, &cleanup) ||
            !cmu_storage_session_free(session, &cleanup)) {
            cmu150_board_fatal(original, cleanup); /* Retain resources, no graph close. */
        }
        error_propagate(errp, original);
        return false;
    }
    /* Success transfers lifecycle authority to the registered session. Do not
     * retain/free this alias: the shared close_active hook consumes it. */
    return true;
}

static bool cmu150_init_devices(MachineState *machine, bool storage_test,
                                Error **errp)
{
    CmuBoardDevices devices = {0};
    FslIMX6State *soc;
    Object *soc_object;
    const bool related_soc_ui = object_dynamic_cast(OBJECT(machine),
        MACHINE_TYPE_NAME("cmu150-related-soc-ui-v1")) != NULL;
    const bool functional_gpu = object_dynamic_cast(OBJECT(machine),
        MACHINE_TYPE_NAME("cmu150-functional-gpu-queue-v1")) != NULL;
    const bool functional_fb = object_dynamic_cast(OBJECT(machine),
        MACHINE_TYPE_NAME("cmu150-functional-framebuffer-v1")) != NULL;
    const CmuStorageProfile *profile = cmu_storage_public_profile();

    if (object_property_find(OBJECT(machine), "apbh") ||
        object_property_find(OBJECT(machine), "gpmi") ||
        object_property_find(OBJECT(machine), "caam") ||
        object_property_find(OBJECT(machine), "vivante-control") ||
        object_property_find(OBJECT(machine), "vivante-control-2d") ||
        object_property_find(OBJECT(machine), "vivante-control-vg") ||
        (functional_fb && object_property_find(OBJECT(machine), "cmu-functional-framebuffer")) ||
        (cmu150_console_selected(machine) && object_property_find(OBJECT(machine), "cmu-frame-console"))) {
        error_setg(errp, "CMU board requires fresh named apbh/gpmi/caam/vivante-control/vivante-control-2d/vivante-control-vg children");
        return false;
    }
    if (storage_test) {
        if (!cmu150_storage_boot_ok(machine, errp)) {
            return false;
        }
    } else if (bdrv_find_node(profile->raw_node) || bdrv_find_node(profile->file_node)) {
        error_setg(errp, "Reserved NAND test nodes are not admitted by this CMU machine");
        return false;
    }

    sabrelite_binfo.board_id = 3837;
    sabrelite_init(machine); /* Includes synchronous public kernel loading. */
    soc_object = object_resolve_path_component(OBJECT(machine), "soc");
    if (!soc_object || !object_dynamic_cast(soc_object, TYPE_FSL_IMX6)) {
        error_setg(errp, "CMU board is missing the pinned i.MX6 SoC");
        return false;
    }
    soc = FSL_IMX6(soc_object);
    /* Complete the fallible temperature setup before any session can acquire
     * storage lifecycle ownership. Later board setup failures roll it back. */
    {
        uint16_t raw_count;
        /* Explicit virtual points: count1500 at25C, count1300 at125C.
         * These are model inputs, never CMU factory calibration/OCOTP data. */
        if (!tempmon_count_from_mc(1500, 1300, 125000, 25000, &raw_count) ||
            !cmu_imx6_tempmon_enable(&soc->ccm, raw_count,
                qdev_get_gpio_in(DEVICE(&soc->a9mpcore), FSL_IMX6_TEMP_IRQ), errp)) {
            return false;
        }
    }
    /* Every CAAM failure is handled before the optional storage session takes
     * authority. The separate secure-memory ROM is not changed or overlapped. */
    if (!cmu150_create_child(machine, &devices.caam, "caam", CAAM_QOM_TYPE, errp) ||
        !cmu150_map_owned(&devices.caam, 0, FSL_IMX6_CAAM_ADDR,
                          FSL_IMX6_CAAM_SIZE, errp) ||
        !cmu150_connect_owned_irq(&devices.caam, 0, soc, FSL_IMX6_CAAM0_IRQ, errp) ||
        !cmu150_connect_owned_irq(&devices.caam, 1, soc, FSL_IMX6_CAAM1_IRQ, errp) ||
        !cmu_imx6_caam_clock_enable(&soc->ccm, devices.caam.dev, errp) ||
        !cmu150_create_child(machine, &devices.vivante, "vivante-control",
                             VIV_CONTROL_QOM_TYPE, errp) ||
        !cmu150_map_owned(&devices.vivante, 0, FSL_IMX6_GPU_3D_ADDR,
                          FSL_IMX6_GPU_3D_SIZE, errp) ||
        !cmu150_vivante_fixed_inputs(devices.vivante.dev, "3d",
                                     VIV_CONTROL_PROFILE, errp) ||
        !(functional_gpu ? cmu150_create_queue_child(machine, &devices.vivante2d, errp)
                         : cmu150_create_gc320_child(machine, &devices.vivante2d, errp)) ||
        !cmu150_map_owned(&devices.vivante2d, 0, FSL_IMX6_GPU_2D_ADDR,
                          FSL_IMX6_GPU_2D_SIZE, errp) ||
        (functional_gpu &&
         !cmu150_connect_owned_irq(&devices.vivante2d, 0, soc, FSL_IMX6_R2D_IRQ, errp)) ||
        !(functional_gpu ? cmu150_queue_fixed_inputs(devices.vivante2d.dev, errp)
                         : cmu150_vivante_fixed_inputs(devices.vivante2d.dev, "2d",
                                                       VIV_CONTROL_GC320_PROFILE, errp)) ||
        (functional_fb &&
         (!cmu150_create_framebuffer_child(machine, &devices.framebuffer, &devices.console, errp) ||
          !cmu150_map_owned(&devices.framebuffer, 0, CMU_FUNCTIONAL_FB_ADDR,
                            CMU_FUNCTIONAL_FB_SIZE, errp) ||
          !cmu150_connect_owned_irq(&devices.framebuffer, 0, soc,
                                    CMU_FUNCTIONAL_FB_SYNC_IRQ, errp) ||
          !cmu150_connect_owned_irq(&devices.framebuffer, 1, soc,
                                    CMU_FUNCTIONAL_FB_ERROR_IRQ, errp))) ||
        /* The selected OEM DL/SOLO resource branch has no VG resource.
         * Ordinary CMU machines retain their independent VG instance. */
        (!related_soc_ui &&
         (!cmu150_create_child(machine, &devices.vivantevg, "vivante-control-vg",
                              VIV_CONTROL_QOM_TYPE, errp) ||
          !cmu150_map_owned(&devices.vivantevg, 0, FSL_IMX6_OPENVG_ADDR,
                            FSL_IMX6_OPENVG_SIZE, errp) ||
          !cmu150_vivante_fixed_inputs(devices.vivantevg.dev, "vg",
                                      VIV_CONTROL_PROFILE, errp))) ||
        !cmu150_create_child(machine, &devices.apbh, "apbh", APBH_QOM_TYPE, errp) ||
        !cmu150_create_child(machine, &devices.gpmi, "gpmi", GPMI_QOM_TYPE, errp) ||
        !cmu150_map_owned(&devices.apbh, 0, FSL_IMX6_APBH_BRIDGE_DMA_ADDR,
                          FSL_IMX6_APBH_BRIDGE_DMA_SIZE, errp) ||
        !cmu150_map_owned(&devices.gpmi, 0, FSL_IMX6_GPMI_ADDR,
                          FSL_IMX6_GPMI_SIZE, errp) ||
        !cmu150_map_owned(&devices.gpmi, 1, FSL_IMX6_BCH_ADDR,
                          FSL_IMX6_BCH_SIZE, errp) ||
        !cmu150_connect_owned_irq(&devices.apbh, 0, soc,
                                  FSL_IMX6_APBH_BRIDGE_DMA_IRQ, errp) ||
        !cmu150_connect_owned_irq(&devices.gpmi, 0, soc, FSL_IMX6_GPMI_IRQ, errp) ||
        !cmu150_connect_owned_irq(&devices.gpmi, 1, soc, FSL_IMX6_BCH_IRQ, errp) ||
        !cmu_gpmi_connect_apbh(devices.gpmi.dev, devices.apbh.dev, errp) ||
        (storage_test && !cmu150_storage_attach(machine, devices.apbh.dev,
                                               devices.gpmi.dev, errp))) {
        cmu_imx6_caam_clock_disable(&soc->ccm, devices.caam.dev);
        cmu_imx6_tempmon_disable(&soc->ccm);
        cmu150_unwind_devices(&devices);
        return false;
    }
    /* Named children/bus (and, only for the test, session) retain their refs. */
    object_unref(OBJECT(devices.gpmi.dev));
    object_unref(OBJECT(devices.apbh.dev));
    object_unref(OBJECT(devices.caam.dev));
    object_unref(OBJECT(devices.vivante.dev));
    object_unref(OBJECT(devices.vivante2d.dev));
    if (devices.vivantevg.dev) {
        object_unref(OBJECT(devices.vivantevg.dev));
    }
    if (devices.framebuffer.dev) {
        object_unref(OBJECT(devices.framebuffer.dev));
    }
    if (devices.console.dev) {
        object_unref(OBJECT(devices.console.dev));
    }
    return true;
}

/* Existing CMU and I2C class identity/inheritance are retained. The new GPMI
 * peer has no production medium; no factory identity or contents are inferred. */
static void cmu150_probe_init(MachineState *machine)
{
    Error *error = NULL;
    if (!cmu150_init_devices(machine, false, &error)) {
        cmu150_board_fatal(error, NULL);
    }
}

static void cmu150_probe_machine_init(MachineClass *mc)
{
    sabrelite_machine_init(mc);
    mc->desc = "CMU150 NA324A ATAG boot-ABI probe (SABRE Lite devices; incomplete)";
    mc->init = cmu150_probe_init;
}
DEFINE_MACHINE_ARM("cmu150", cmu150_probe_machine_init)

static void cmu150_i2c_test_init(MachineState *machine)
{
    FslIMX6State *soc;

    cmu150_probe_init(machine);
    soc = FSL_IMX6(object_resolve_path_component(OBJECT(machine), "soc"));
    i2c_slave_create_simple(soc->i2c[1].bus, "cmu-i2c-test-peer", 0x52);
}

static void cmu150_i2c_test_class_init(ObjectClass *klass, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(klass);
    (void)data;
    mc->desc = "CMU150 inert I2C regression fixture; not a production board";
    mc->init = cmu150_i2c_test_init;
}

static const TypeInfo cmu150_i2c_test_type = {
    .name = MACHINE_TYPE_NAME("cmu150-i2c-test"),
    .parent = MACHINE_TYPE_NAME("cmu150"),
    .class_init = cmu150_i2c_test_class_init,
};

static void cmu150_i2c_test_register_type(void)
{
    type_register_static(&cmu150_i2c_test_type);
}
type_init(cmu150_i2c_test_register_type)

static void cmu150_storage_test_init(MachineState *machine)
{
    Error *error = NULL;
    if (!cmu150_init_devices(machine, true, &error)) {
        cmu150_board_fatal(error, NULL);
    }
}

static void cmu150_storage_test_class_init(ObjectClass *klass, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(klass);
    const CmuStorageProfile *profile = cmu_storage_public_profile();
    (void)data;
    mc->desc = "CMU150 synthetic read-only storage probe; not a production board";
    mc->init = cmu150_storage_test_init;
    mc->max_cpus = 1;
    mc->default_cpus = 1;
    mc->default_ram_size = profile->ram_bytes;
}

static const TypeInfo cmu150_storage_test_type = {
    .name = MACHINE_TYPE_NAME("cmu150-storage-test"),
    .parent = MACHINE_TYPE_NAME("cmu150"),
    .class_init = cmu150_storage_test_class_init,
};

static void cmu150_storage_test_register_type(void)
{
    type_register_static(&cmu150_storage_test_type);
}
type_init(cmu150_storage_test_register_type)

/* Declared related-SoC UI test profile only. This is not a globally coherent
 * i.MX6DL/SOLO model, GPU renderer, or observed CMU revision. Inherited CMU
 * init selects the same 3D/GC320 2D controls and omits VG for this type. */
static void cmu150_related_soc_ui_class_init(ObjectClass *klass, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(klass);
    (void)data;
    mc->desc = "CMU150 related-SoC UI test v1 (declared DL/SOLO revision 1.0; incomplete)";
}

static const TypeInfo cmu150_related_soc_ui_type = {
    .name = MACHINE_TYPE_NAME("cmu150-related-soc-ui-v1"),
    .parent = MACHINE_TYPE_NAME("cmu150"),
    .class_init = cmu150_related_soc_ui_class_init,
};

static void cmu150_related_soc_ui_register_type(void)
{
    type_register_static(&cmu150_related_soc_ui_type);
}
type_init(cmu150_related_soc_ui_register_type)

/* Functional virtual GPU compatibility, retaining the declared related SoC.
 * No physical-chip semantics or pixel renderer is implied by registration. */
static void cmu150_functional_gpu_class_init(ObjectClass *klass, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(klass);
    (void)data;
    mc->desc = "CMU150 functional virtual GPU queue v1 (related-SoC software test)";
}

static const TypeInfo cmu150_functional_gpu_type = {
    .name = MACHINE_TYPE_NAME("cmu150-functional-gpu-queue-v1"),
    .parent = MACHINE_TYPE_NAME("cmu150-related-soc-ui-v1"),
    .class_init = cmu150_functional_gpu_class_init,
};

static void cmu150_functional_gpu_register_type(void)
{
    type_register_static(&cmu150_functional_gpu_type);
}
type_init(cmu150_functional_gpu_register_type)

/* Explicit functional display for local software tests, retaining queue and
 * related-SoC parents. Capture remains off until the owner arms it via QMP. */
static void cmu150_functional_fb_class_init(ObjectClass *klass, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(klass);
    (void)data;
    mc->desc = "CMU150 functional BG23 framebuffer v1 (lab software test)";
}

static const TypeInfo cmu150_functional_fb_type = {
    .name = MACHINE_TYPE_NAME("cmu150-functional-framebuffer-v1"),
    .parent = MACHINE_TYPE_NAME("cmu150-functional-gpu-queue-v1"),
    .class_init = cmu150_functional_fb_class_init,
};

static void cmu150_functional_fb_register_type(void)
{
    type_register_static(&cmu150_functional_fb_type);
}
type_init(cmu150_functional_fb_register_type)

/* Timer readback/rate consistency for the explicitly selected UI lab. */
static void cmu150_ui_gpt_class_init(ObjectClass *klass, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(klass);
    (void)data;
    mc->desc = "CMU150 functional UI GPT clock v1 (lab software test)";
}

static const TypeInfo cmu150_ui_gpt_type = {
    .name = MACHINE_TYPE_NAME("cmu150-functional-ui-gpt-clock-v1"),
    .parent = MACHINE_TYPE_NAME("cmu150-functional-framebuffer-v1"),
    .class_init = cmu150_ui_gpt_class_init,
};

static void cmu150_ui_gpt_register_type(void)
{
    type_register_static(&cmu150_ui_gpt_type);
}
type_init(cmu150_ui_gpt_register_type)

/* Selected functional virtual panel control; physical link semantics unqualified. */
static void cmu150_ui_panel_class_init(ObjectClass *klass, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(klass);
    (void)data;
    mc->desc = "CMU150 functional UI serial panel v1 (lab software test)";
}
static const TypeInfo cmu150_ui_panel_type = {
    .name = MACHINE_TYPE_NAME("cmu150-functional-ui-panel-v1"),
    .parent = MACHINE_TYPE_NAME("cmu150-functional-ui-gpt-clock-v1"),
    .class_init = cmu150_ui_panel_class_init,
};
static void cmu150_ui_panel_register_type(void)
{
    type_register_static(&cmu150_ui_panel_type);
}
type_init(cmu150_ui_panel_register_type)

static void cmu150_ui_frame_ram_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    (void)data;
    mc->desc = "CMU150 functional UI programmed frame RAM v2 (lab software test)";
}

static const TypeInfo cmu150_ui_frame_ram_info = {
    .name = MACHINE_TYPE_NAME("cmu150-functional-ui-frame-ram-v2"),
    .parent = MACHINE_TYPE_NAME("cmu150-functional-ui-panel-v1"),
    .class_init = cmu150_ui_frame_ram_class_init,
};

static void cmu150_ui_frame_ram_register_types(void)
{
    type_register_static(&cmu150_ui_frame_ram_info);
}
type_init(cmu150_ui_frame_ram_register_types)

/* One selected peer in one machine. The containing-SoC pin intentionally lasts
 * until process exit, including after our terminal close. It prevents borrowed
 * embedded SSI/GPIO storage from disappearing during global cleanup. */
typedef struct CmuVipStartupBoard {
    CmuBoardChild child;
    DeviceState *controller_pin;
    bool realized;
    Notifier exit_notifier;
} CmuVipStartupBoard;

static bool cmu150_vip_startup_close(CmuVipStartupBoard *s, Error **errp)
{
    if (s->realized) {
        if (!cmu_vip_startup_close(s->child.dev, errp) ||
            !cmu_vip_startup_release_lifetime(s->child.dev,
                                             &s->controller_pin, errp)) {
            return false; /* Preserve every owner on uncertain close. */
        }
        qdev_unrealize(s->child.dev);
        s->realized = false;
    }
    if (s->child.dev) {
        if (s->child.parented) {
            object_unparent(OBJECT(s->child.dev));
            s->child.parented = false;
        }
        object_unref(OBJECT(s->child.dev));
        s->child.dev = NULL;
    }
    return true;
}

static void cmu150_vip_startup_exit(Notifier *notifier, void *data)
{
    CmuVipStartupBoard *s = container_of(notifier, CmuVipStartupBoard, exit_notifier);
    Error *error = NULL;
    (void)data;

    /* QEMU exit notifiers run under BQL after VM shutdown on normal exit.
     * This type is not user-creatable; global user-device cleanup leaves it
     * alone. Do not free the process-lifetime controller pin/state. */
    if (!cmu150_vip_startup_close(s, &error)) {
        cmu150_board_fatal(error, NULL);
    }
}

static void cmu150_ui_vip_startup_init(MachineState *machine)
{
    CmuVipStartupBoard *s;
    FslIMX6State *soc;
    BusState *bus;
    Error *error = NULL;
    Error *cleanup = NULL;

    cmu150_probe_init(machine);
    soc = FSL_IMX6(object_resolve_path_component(OBJECT(machine), "soc"));
    bus = qdev_get_child_bus(DEVICE(&soc->spi[1]), "spi");
    if (!bus || bus->num_children) {
        error_setg(&error, "CMU internal VIP lab requires the vacant ECSPI2 SSI bus");
        cmu150_board_fatal(error, NULL);
    }
    /* The closed board recipe has no other GPIO2_10 input producer. The
     * adapter verifies same-SoC/mapped controllers and vacant output pins. */
    s = g_new0(CmuVipStartupBoard, 1);
    if (!cmu150_prepare_child(machine, &s->child, "cmu-vip-startup",
                              TYPE_CMU_VIP_STARTUP, &error)) {
        goto fail;
    }
    if (!object_property_set_str(OBJECT(s->child.dev), "startup-profile",
                                  CMU_VIP_STARTUP_PROFILE, &error)) {
        goto fail;
    }
    qdev_prop_set_uint8(s->child.dev, "cs", 0);
    if (object_dynamic_cast(OBJECT(machine),
                            MACHINE_TYPE_NAME("cmu150-ui-vip-reset-lab-v2")) &&
        !object_property_set_bool(OBJECT(s->child.dev), "raw-reset-active-low",
                                   true, &error)) {
        goto fail;
    }
    if (object_dynamic_cast(OBJECT(machine),
                            MACHINE_TYPE_NAME("cmu150-ui-vip-records-lab-v3")) &&
        !object_property_set_bool(OBJECT(s->child.dev), "fixed-20-byte-records",
                                   true, &error)) {
        goto fail;
    }
    /* Fixed lab comparison; every earlier machine keeps one-second idle. */
    if (object_dynamic_cast(OBJECT(machine),
                            MACHINE_TYPE_NAME("cmu150-ui-vip-idle250-lab-v1")) &&
        !object_property_set_bool(OBJECT(s->child.dev), "idle-poll-250ms",
                                   true, &error)) {
        goto fail;
    }
    if (!qdev_realize(s->child.dev, bus, &error)) {
        goto fail;
    }
    s->realized = true;
    if (!cmu_vip_startup_bind_gpio(s->child.dev, DEVICE(&soc->gpio[1]),
                                  DEVICE(&soc->gpio[3]), &error)) {
        goto fail;
    }
    s->exit_notifier.notify = cmu150_vip_startup_exit;
    qemu_add_exit_notifier(&s->exit_notifier);
    return;

fail:
    if (!cmu150_vip_startup_close(s, &cleanup)) {
        cmu150_board_fatal(error, cleanup);
    }
    cmu150_board_fatal(error, NULL);
}

static void cmu150_ui_vip_startup_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    (void)data;
    mc->desc = "CMU150 limited internal VIP startup peer v1 (CAN-present lab)";
    mc->init = cmu150_ui_vip_startup_init;
}

static const TypeInfo cmu150_ui_vip_startup_type = {
    .name = MACHINE_TYPE_NAME("cmu150-ui-vip-startup-lab-v1"),
    .parent = MACHINE_TYPE_NAME("cmu150-functional-ui-frame-ram-v2"),
    .class_init = cmu150_ui_vip_startup_class_init,
};

static void cmu150_ui_vip_startup_register_types(void)
{
    type_register_static(&cmu150_ui_vip_startup_type);
}
type_init(cmu150_ui_vip_startup_register_types)

/* Runtime-grounded raw reset mapping only; no physical polarity claim. */
static void cmu150_ui_vip_reset_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    (void)data;
    mc->desc = "CMU150 internal VIP startup with raw active-low reset v2 (lab)";
}

static const TypeInfo cmu150_ui_vip_reset_type = {
    .name = MACHINE_TYPE_NAME("cmu150-ui-vip-reset-lab-v2"),
    .parent = MACHINE_TYPE_NAME("cmu150-ui-vip-startup-lab-v1"),
    .class_init = cmu150_ui_vip_reset_class_init,
};

static void cmu150_ui_vip_reset_register_types(void)
{
    type_register_static(&cmu150_ui_vip_reset_type);
}
type_init(cmu150_ui_vip_reset_register_types)

/* Exact application20B/cs_change1 and observed heldCS ground this LAB policy.
 * It is not a recovered physical VIP or OEM-driver framing contract. */
static void cmu150_ui_vip_records_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    (void)data;
    mc->desc = "CMU150 internal VIP fixed20-byte records v3 (CAN-present lab)";
}

static const TypeInfo cmu150_ui_vip_records_type = {
    .name = MACHINE_TYPE_NAME("cmu150-ui-vip-records-lab-v3"),
    .parent = MACHINE_TYPE_NAME("cmu150-ui-vip-reset-lab-v2"),
    .class_init = cmu150_ui_vip_records_class_init,
};

static void cmu150_ui_vip_records_register_types(void)
{
    type_register_static(&cmu150_ui_vip_records_type);
}
type_init(cmu150_ui_vip_records_register_types)

/* The empty hub owns only its ordinary USB device. Retain the containing SoC
 * to process exit so the embedded upstream HCD/bus outlives terminal detach. */
typedef struct CmuEmptyHubBoard {
    CmuBoardChild child;
    Object *controller_pin;
    Notifier exit_notifier;
} CmuEmptyHubBoard;

static void cmu150_empty_hub_close(CmuEmptyHubBoard *s)
{
    if (s->child.dev) {
        if (s->child.parented) {
            /* Ordinary device_unparent owns USB unrealize, detach and port
             * release; never invoke those paths a second time ourselves. */
            object_unparent(OBJECT(s->child.dev));
            s->child.parented = false;
        }
        object_unref(OBJECT(s->child.dev));
        s->child.dev = NULL;
    }
}

static void cmu150_empty_hub_exit(Notifier *notifier, void *data)
{
    CmuEmptyHubBoard *s = container_of(notifier, CmuEmptyHubBoard, exit_notifier);
    (void)data;
    cmu150_empty_hub_close(s);
    /* The bounded board state and controller pin last until process death. */
}

static void cmu150_ui_empty_hub_init(MachineState *machine)
{
    CmuEmptyHubBoard *s;
    FslIMX6State *soc;
    USBBus *bus;
    Error *error = NULL;

    cmu150_ui_vip_startup_init(machine);
    soc = FSL_IMX6(object_resolve_path_component(OBJECT(machine), "soc"));
    if (!sysbus_has_mmio(SYS_BUS_DEVICE(&soc->usb[1]), 0) ||
        SYS_BUS_DEVICE(&soc->usb[1])->mmio[0].addr != 0x02184200) {
        error_setg(&error, "CMU empty hub requires the mapped second Chipidea HCD");
        cmu150_board_fatal(error, NULL);
    }
    bus = &SYS_BUS_EHCI(DEVICE(&soc->usb[1]))->ehci.bus;
    s = g_new0(CmuEmptyHubBoard, 1);
    if (!cmu150_prepare_child(machine, &s->child, "cmu-empty-hs-hub-v1",
                              "usb-hub", &error)) {
        goto fail;
    }
    if (!object_property_set_str(OBJECT(s->child.dev), "port", "1", &error) ||
        !object_property_set_uint(OBJECT(s->child.dev), "ports", 3, &error) ||
        !object_property_set_bool(OBJECT(s->child.dev), "port-power", true, &error) ||
        !object_property_set_bool(OBJECT(s->child.dev), "cmu-empty-hs-v1", true, &error)) {
        goto fail;
    }
    s->controller_pin = OBJECT(soc);
    object_ref(s->controller_pin);
    if (!qdev_realize(s->child.dev, BUS(bus), &error)) {
        goto fail;
    }
    /* Stateless host-native 2D/quad rasterizer offload at 0x02290000 (opt-in by guest). */
    sysbus_create_simple(TYPE_CMU_HOST_BLIT, CMU_HOST_BLIT_ADDR, NULL);
    /* Host GLES2 command-stream passthrough at 0x022A0000 (WebGL2 / Host GL). */
    sysbus_create_simple(TYPE_CMU_HOST_GL, CMU_HOST_GL_ADDR, NULL);
    /* Optional SD cards on uSDHC2/uSDHC3 (sdhci-esdhc-imx.1/.2 -> /dev/mmcblk*)
     * enabling fast on-demand ext2 block rootfs without initramfs unpack. */
    for (int sd_i = 0; sd_i < 2; sd_i++) {
        DriveInfo *sd_dinfo = drive_get(IF_SD, 0, sd_i);
        if (sd_dinfo) {
            BusState *sd_bus = qdev_get_child_bus(DEVICE(&soc->esdhc[sd_i + 1]), "sd-bus");
            if (sd_bus) {
                DeviceState *card = qdev_new(TYPE_SD_CARD);
                qdev_prop_set_drive_err(card, "drive",
                                        blk_by_legacy_dinfo(sd_dinfo),
                                        &error_fatal);
                qdev_realize_and_unref(card, sd_bus, &error_fatal);
            }
        }
    }
    s->exit_notifier.notify = cmu150_empty_hub_exit;
    qemu_add_exit_notifier(&s->exit_notifier);
    return;

fail:
    cmu150_empty_hub_close(s);
    cmu150_board_fatal(error, NULL);
}

static void cmu150_ui_empty_hub_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    (void)data;
    mc->desc = "CMU150 internal empty HS hub v1 (CAN-present UI lab)";
    mc->init = cmu150_ui_empty_hub_init;
}

static const TypeInfo cmu150_ui_empty_hub_type = {
    .name = MACHINE_TYPE_NAME("cmu150-ui-empty-hub-lab-v1"),
    .parent = MACHINE_TYPE_NAME("cmu150-ui-vip-records-lab-v3"),
    .class_init = cmu150_ui_empty_hub_class_init,
};

static void cmu150_ui_empty_hub_register_types(void)
{
    type_register_static(&cmu150_ui_empty_hub_type);
}
type_init(cmu150_ui_empty_hub_register_types)

/* Fixed idle-poll comparison only; same CAN-present software and other models. */
static void cmu150_ui_vip_idle250_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    (void)data;
    mc->desc = "CMU150 internal VIP lab with 250 ms idle notification polls";
}

static const TypeInfo cmu150_ui_vip_idle250_type = {
    .name = MACHINE_TYPE_NAME("cmu150-ui-vip-idle250-lab-v1"),
    .parent = MACHINE_TYPE_NAME("cmu150-ui-empty-hub-lab-v1"),
    .class_init = cmu150_ui_vip_idle250_class_init,
};

static void cmu150_ui_vip_idle250_register_types(void)
{
    type_register_static(&cmu150_ui_vip_idle250_type);
}
type_init(cmu150_ui_vip_idle250_register_types)

/* Optional completed-RAM-frame presentation; inherited device semantics unchanged. */
static void cmu150_console_class_init(ObjectClass *klass, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(klass);
    (void)data;
    mc->desc = "CMU150 original-software lab with completed-frame console v1";
}

static const TypeInfo cmu150_console_type = {
    .name = MACHINE_TYPE_NAME("cmu150-ui-console-lab-v1"),
    .parent = MACHINE_TYPE_NAME("cmu150-ui-vip-idle250-lab-v1"),
    .class_init = cmu150_console_class_init,
};

static void cmu150_console_register_type(void)
{
    type_register_static(&cmu150_console_type);
}
type_init(cmu150_console_register_type)
