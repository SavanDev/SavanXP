#include "kernel/kernel.hpp"

#include <stddef.h>
#include <stdint.h>

#include "arch/cpu.hpp"
#include "kernel/ac97.hpp"
#include "kernel/acpi.hpp"
#include "kernel/ahci.hpp"
#include "kernel/ata.hpp"
#include "kernel/audio.hpp"
#include "kernel/azalia.hpp"
#include "kernel/audio_device.hpp"
#include "kernel/block.hpp"
#include "kernel/boot_screen.hpp"
#include "kernel/clipboard.hpp"
#include "kernel/console.hpp"
#include "kernel/device.hpp"
#include "kernel/display.hpp"
#include "kernel/fb_gpu.hpp"
#include "kernel/framebuffer_layout.hpp"
#include "kernel/fat.hpp"
#include "kernel/sxfs3.hpp"
#include "kernel/fs.hpp"
#include "kernel/gpu_device.hpp"
#include "kernel/heap.hpp"
#include "kernel/input.hpp"
#include "kernel/inventory.hpp"
#include "kernel/iud.hpp"
#include "kernel/io_wait.hpp"
#include "kernel/lifecycle_selftest.hpp"
#include "kernel/ioapic.hpp"
#include "kernel/iommu.hpp"
#include "kernel/net.hpp"
#include "kernel/random.hpp"
#include "kernel/rtc.hpp"
#include "kernel/nvme.hpp"
#include "kernel/nic.hpp"
#include "kernel/panic.hpp"
#include "kernel/partition.hpp"
#include "kernel/pci.hpp"
#include "kernel/pnp.hpp"
#include "kernel/pcspeaker.hpp"
#include "kernel/physical_memory.hpp"
#include "kernel/power.hpp"
#include "kernel/process.hpp"
#include "kernel/process_detail.hpp"
#include "kernel/ps2.hpp"
#include "kernel/ramdisk.hpp"
#include "kernel/rtl8139.hpp"
#include "kernel/rtl8168.hpp"
#include "kernel/serial_dev.hpp"
#include "kernel/null_device.hpp"
#include "kernel/memory_type.hpp"
#include "kernel/smp.hpp"
#include "kernel/subsystem.hpp"
#include "kernel/storage.hpp"
#include "kernel/string.hpp"
#include "kernel/usb.hpp"
#include "kernel/sxfs.hpp"
#include "kernel/timer.hpp"
#include "kernel/tty.hpp"
#include "kernel/pty.hpp"
#include "kernel/uacpi_glue.hpp"
#include "kernel/ui.hpp"
#include "kernel/vfs.hpp"
#include "kernel/virtio_blk.hpp"
#include "kernel/virtio_gpu.hpp"
#include "kernel/virtio_input.hpp"
#include "kernel/virtio_net.hpp"
#include "kernel/virtio_sound.hpp"
#include "kernel/vmm.hpp"
#include "shared/version.h"
#include "build_number.h"

namespace
{

    const char *firmware_type_name(boot::FirmwareType firmware_type)
    {
        switch (firmware_type)
        {
        case boot::FirmwareType::x86_bios:
            return "x86 BIOS";
        case boot::FirmwareType::efi32:
            return "UEFI 32";
        case boot::FirmwareType::efi64:
            return "UEFI 64";
        case boot::FirmwareType::sbi:
            return "SBI";
        default:
            return "unknown";
        }
    }

    uint64_t mib_from_bytes(uint64_t value)
    {
        return value / (1024ULL * 1024ULL);
    }

    void copy_string_field(char *destination, size_t capacity, const char *source)
    {
        if (destination == nullptr || capacity == 0)
        {
            return;
        }

        size_t index = 0;
        while (source != nullptr && source[index] != '\0' && index + 1 < capacity)
        {
            destination[index] = source[index];
            ++index;
        }
        destination[index] = '\0';
    }

    struct MemorySummary
    {
        uint64_t usable_bytes;
        uint64_t reclaimable_bytes;
    };

    // What the bootloader handed over and what framebuffer::adopt made of it
    // (FB1, docs/roadmaps/open/FRAMEBUFFER_ROADMAP.md). The mode is always the
    // bootloader's choice: nothing before a display backend sets one.
    void log_boot_framebuffer(const boot::BootInfo &boot_info)
    {
        const boot::FramebufferInfo &fb = boot_info.framebuffer;
        if (!fb.delivered)
        {
            console::printf("framebuffer: none from the bootloader, serial output only\n");
            return;
        }
        console::printf("framebuffer: %llux%llu pitch=%llu bpp=%u model=%u masks r%u@%u g%u@%u b%u@%u, mode chosen by the bootloader\n",
            fb.width, fb.height, fb.pitch,
            static_cast<unsigned>(fb.bpp), static_cast<unsigned>(fb.memory_model),
            static_cast<unsigned>(fb.red_mask_size), static_cast<unsigned>(fb.red_mask_shift),
            static_cast<unsigned>(fb.green_mask_size), static_cast<unsigned>(fb.green_mask_shift),
            static_cast<unsigned>(fb.blue_mask_size), static_cast<unsigned>(fb.blue_mask_shift));

        // adopt() left the delivered fields alone, so checking them again as
        // delivered gives back its verdict, and the reason when it said no.
        boot::FramebufferInfo as_delivered = fb;
        as_delivered.available = true;
        const framebuffer::Result check = framebuffer::validate(as_delivered);
        if (check.reason != framebuffer::Reject::none)
        {
            console::printf("framebuffer: rejected (%s); no splash or screen console, serial output only\n",
                framebuffer::reject_name(check.reason));
            return;
        }

        const uint64_t address = reinterpret_cast<uint64_t>(fb.address);
        if (fb.region_bytes != 0)
        {
            console::printf("framebuffer: accepted %s, visible %llu KiB, mapped %llu KiB from the memory map region at phys 0x%llx\n",
                framebuffer::format_name(check.layout.format),
                check.layout.visible_bytes / 1024u, fb.mapped_bytes / 1024u,
                address - boot_info.hhdm_offset);
        }
        else
        {
            console::printf("framebuffer: accepted %s, visible %llu KiB, mapped %llu KiB (no memory map region holds it; physical address unknown)\n",
                framebuffer::format_name(check.layout.format),
                check.layout.visible_bytes / 1024u, fb.mapped_bytes / 1024u);
        }
        if (check.layout.format == framebuffer::Format::xbgr8888)
        {
            console::printf("framebuffer: BGR layout; the console, the splash and the display backend convert from XRGB as they write\n");
        }
    }

    // FB2 (docs/roadmaps/open/FRAMEBUFFER_ROADMAP.md): the memory type the
    // boot framebuffer really has, and whether every core would see the same.
    // After smp::initialize, which is when the APs have recorded theirs.
    void log_framebuffer_cache(const boot::BootInfo &boot_info)
    {
        const boot::FramebufferInfo &fb = boot_info.framebuffer;
        if (!fb.available)
        {
            return;
        }
        const uint64_t address = reinterpret_cast<uint64_t>(fb.address);
        // The same justification as the boot log's physical address: only a
        // memory map region says the HHDM view is where this framebuffer lives.
        const bool physical_known = fb.region_bytes != 0 && address > boot_info.hhdm_offset;
        const memory_type::Audit audit = memory_type::audit_kernel_range(
            address, fb.mapped_bytes, physical_known, address - boot_info.hhdm_offset);
        memory_type::log_audit("framebuffer:", audit);

        uint32_t checked = 0;
        const uint32_t differ = smp::memory_type_mismatches(checked);
        if (checked == 0)
        {
            return;
        }
        if (differ == 0)
        {
            console::printf("framebuffer: PAT and MTRRs identical on the BSP and %u AP%s\n", checked, checked == 1 ? "" : "s");
        }
        else
        {
            console::printf("framebuffer: warning: %u of %u AP%s have another PAT or other MTRRs; a copy there may get another memory type\n",
                differ, checked, checked == 1 ? "" : "s");
        }
    }

    MemorySummary summarize_memory(const boot::BootInfo &boot_info)
    {
        MemorySummary summary = {};
        for (size_t index = 0; index < boot_info.memory_map_entries; ++index)
        {
            const boot::MemoryRegion &entry = boot_info.memory_map[index];
            if (entry.type == boot::MemoryRegionType::usable)
            {
                summary.usable_bytes += entry.length;
            }
            else if (entry.type == boot::MemoryRegionType::acpi_reclaimable ||
                     entry.type == boot::MemoryRegionType::bootloader_reclaimable)
            {
                summary.reclaimable_bytes += entry.length;
            }
        }
        return summary;
    }

} // namespace

[[noreturn]] void kernel_main(const boot::BootInfo &boot_info)
{
    arch::initialize_cpu();
    // Reloj monotono antes que nada: hasta que este calibrado el kernel no
    // tiene forma de medir el tiempo (los ticks necesitan interrupciones, y
    // recien se habilitan bastante mas adelante), y el splash no puede animar
    // su barra durante todo ese tramo.
    timer::calibrate_monotonic();

    // `verbose` keeps the boot log on screen instead of the splash: on a
    // machine without a serial port it is the only way to see where a boot
    // stops.
    const bool verbose = boot::has_option(boot_info.cmdline, "verbose");
    if (!verbose)
    {
        boot_screen::initialize(boot_info.framebuffer);
    }
    if (boot_screen::ready())
    {
        console::set_framebuffer_console_enabled(false);
        boot_screen::show("Preparing CPU");
    }

    console::printf("%s %s booting...\n", SAVANXP_SYSTEM_NAME, SAVANXP_FULL_VERSION_STRING);
    console::printf("boot: options \"%s\"\n", boot_info.cmdline != nullptr ? boot_info.cmdline : "");
    // BIOS or UEFI, and which loader: the first thing to know about a run on a
    // machine whose screen is all there is (docs/hardware/REAL_HARDWARE.md).
    console::printf("boot: firmware %s, loader %s %s\n",
        firmware_type_name(boot_info.firmware_type),
        boot_info.bootloader_name != nullptr ? boot_info.bootloader_name : "unknown",
        boot_info.bootloader_version != nullptr ? boot_info.bootloader_version : "");
    log_boot_framebuffer(boot_info);

    boot_screen::show("Initializing physical memory");
    memory::initialize(boot_info);
    if (!memory::ready())
    {
        panic("pmm: no usable memory");
    }

    boot_screen::show("Initializing heap");
    heap::initialize();
    if (!heap::ready())
    {
        panic("heap: bootstrap failed");
    }

    boot_screen::show("Enabling virtual memory");
    vm::initialize(boot_info);
    if (!vm::ready())
    {
        panic("vmm: bootstrap failed");
    }

    boot_screen::show("Detecting firmware");
    acpi::initialize(boot_info);
    // Con la FADT ya parseada, el reloj de pared se pasa al PM timer si la
    // maquina lo expone: es el que va al ritmo del tiempo virtual y de los
    // devices emulados, mientras que el TSC va al del host (ver timer.hpp).
    timer::adopt_pm_timer();
    // Reports the IOMMU the firmware describes, then turns translation on
    // with the iommu boot option, before any driver starts DMA
    // (docs/kernel/IOMMU.md).
    iommu::discover(boot_info);
    iommu::start(boot_info);

    tty::initialize();
    input::initialize();
    timer::initialize(1000);
    // IOAPIC despues del Local APIC (lo levanta timer::initialize) y de la ACPI:
    // parsea la MADT y deja el ruteo de GSIs listo para SCI e INTx (_PRT). Si no
    // hay MADT/IOAPIC cae en silencio y el sistema sigue con el PIC legacy.
    ioapic::initialize(boot_info.acpi_rsdp_address, boot_info.hhdm_offset);
    // The APs, once the BSP's local APIC is up and the GSIs are routed
    // (docs/roadmaps/open/SMP_ROADMAP.md).
    smp::initialize(boot_info);
    smp::selftest_ipi();
    smp::selftest_tlb();
    log_framebuffer_cache(boot_info);
    // Con el IOAPIC listo, habilitar el modo ACPI y rutear la SCI (boton de power).
    acpi::start_sci();
    // Traer uACPI hasta cargar/inicializar el namespace (interpreta el AML de la
    // DSDT). Todavia no toma los eventos: convive con acpi::start_sci.
    boot_screen::show("Starting ACPI");
    uacpi_glue::bringup(boot_info.acpi_rsdp_address, boot_info.hhdm_offset);
    uacpi_glue::dump_pci_routing();
    boot_screen::show("Scanning PCI bus");
    pci::initialize();
    // Ids for the computer and every function, before any driver takes one
    // (docs/kernel/DEVICE_INVENTORY.md), followed by the central PnP match registry.
    inventory::initialize();
    pnp::initialize();
    if (boot::has_option(boot_info.cmdline, "iommu-selftest"))
    {
        iommu::selftest();
    }
    // Before any class core takes a device: the drivers written to the start
    // and stop contracts, started and stopped over and over
    // (docs/kernel/DRIVER_LIFECYCLE.md).
    size_t lifecycle_length = 0;
    if (const char* lifecycle_names =
            boot::option_value(boot_info.cmdline, "lifecycle-selftest", lifecycle_length))
    {
        lifecycle::run_boot_selftest(lifecycle_names, lifecycle_length);
    }
    if (boot::has_option(boot_info.cmdline, "dma-io-selftest"))
    {
        io::run_boot_selftest();
    }
    // USB before input and storage: its class drivers register keyboards,
    // pointers and disks like any other driver (docs/roadmaps/done/USB_ROADMAP.md).
    boot_screen::show("Starting USB");
    // `nousb` leaves every USB controller to the firmware, and with it a
    // legacy BIOS's PS/2 emulation of a USB keyboard: the way to boot a
    // machine whose controller the drivers cannot handle.
    if (boot::has_option(boot_info.cmdline, "nousb"))
    {
        console::write_line("usb: disabled by the nousb boot option");
        inventory::pci_boot_option(0x0c, 0x03);
    }
    else
    {
        usb::initialize();
    }
    boot_screen::show("Initializing input");
    virtio_input::initialize(boot_info.framebuffer);
    ps2::initialize();
    usb::start_input();
    process::initialize();
    if (subsystem::dispatcher_for(subsystem::Id::posix) == nullptr ||
        subsystem::dispatcher_for(subsystem::Id::native) == nullptr ||
        subsystem::dispatcher_for(subsystem::Id::posix) ==
            subsystem::dispatcher_for(subsystem::Id::native))
    {
        panic("subsystem: dispatch registration incomplete");
    }
    boot_screen::show("Loading userland");
    vfs::initialize(boot_info.initramfs_address, static_cast<size_t>(boot_info.initramfs_size));
    vfs::set_change_observer([](const vfs::Vnode& directory, uint32_t mask) {
        object::notify_directory_change(directory, mask, &process::notify_object_signal);
    });
    device::initialize();
    pty::initialize();
    boot_screen::show("Preparing display");
    // Elegir el backend de display: cada driver se registra y bind_best corre
    // sus probes por prioridad, quedandose con el primero que reclame el
    // hardware (virtio-gpu si el probe PCI lo encontro, si no el framebuffer
    // plano sobre el scanout lineal de Limine, caso VirtualBox/VGA). Sumar un
    // backend nuevo es una linea mas aca y no una rama nueva. El nodo /dev/gpu0
    // lo registra gpu_device sobre el backend elegido.
    display::register_driver(virtio_gpu::driver());
    display::register_driver(fb_gpu::driver());
    if (const display::Driver* bound = display::bind_best(boot_info.framebuffer))
    {
        console::printf("display: backend '%s'\n", bound->name);
    }
    else
    {
        console::printf("display: no driver claimed the hardware\n");
    }
    // The firmware's framebuffer has no PCI function of its own to list:
    // the GPU behind it stays unclaimed, which is what it is.
    if (display::bound_driver() == &fb_gpu::driver() && boot_info.framebuffer.available)
    {
        inventory::PlatformDevice framebuffer = {};
        framebuffer.device_class = SXN_DEVICE_CLASS_DISPLAY;
        framebuffer.state = SXN_DEVICE_STARTED;
        framebuffer.flags = SXN_DEVICE_FIRMWARE;
        framebuffer.name = "Firmware framebuffer";
        framebuffer.driver = "framebuffer";
        framebuffer.location = "boot";
        framebuffer.resources[0].kind = SXN_DEVICE_RESOURCE_MEMORY;
        framebuffer.resources[0].start =
            reinterpret_cast<uint64_t>(boot_info.framebuffer.address) - boot_info.hhdm_offset;
        framebuffer.resources[0].length = boot_info.framebuffer.pitch * boot_info.framebuffer.height;
        framebuffer.resource_count = 1;
        (void)inventory::platform_add(framebuffer);
    }
    gpu_device::initialize();
    ui::initialize(boot_info.framebuffer);
    boot_screen::show("Initializing devices");
    pcspeaker::initialize();
    power::initialize();
    clipboard::initialize();
    serial_dev::initialize();
    null_device::initialize();
    // Probe all audio backends; priority sets the initial defaults only.
    // audio_device registers /dev/audio0 when either PCM direction is available.
    audio::register_driver(virtio_sound::driver());
    audio::register_driver(ac97::driver());
    audio::register_driver(azalia::driver());
    if (const audio::Driver* bound = audio::bind_best())
    {
        console::printf("audio: backend '%s'\n", bound->name);
    }
    else
    {
        console::printf("audio: no driver claimed any sound hardware\n");
    }
    audio_device::initialize();
    if (boot::has_option(boot_info.cmdline, "require-confinement"))
    {
        iud::set_require_confinement(true);
    }
    // An enabled USB tether takes precedence over PCI NICs. Each probe
    // recognizes the device; net:: brings up the selected interface.
    if (!boot::has_option(boot_info.cmdline, "rndis-only"))
    {
        nic::register_driver(virtio_net::driver());
        if (!boot::has_option(boot_info.cmdline, "iud-rtl8139"))
        {
            rtl8139::leave_transmit_buffer_unmapped(boot::has_option(boot_info.cmdline, "rtl8139-unmapped-tx"));
            nic::register_driver(rtl8139::driver());
        }
        nic::register_driver(rtl8168::driver());
    }
    nic::register_driver(usb::rndis_nic_driver());
    if (const nic::Driver* bound = nic::bind_best())
    {
        console::printf("nic: driver '%s'\n", bound->name);
    }
    else
    {
        console::write("nic: no driver claimed the hardware\n");
    }
    net::initialize();
    // The generator after PCI, so virtio-rng can seed it, and before any
    // process asks it for bytes (docs/kernel/RANDOM.md).
    random::initialize();
    // Storage: the same driver registry as display and audio, except that the
    // devices of every driver COEXIST, so probe_all runs every enumerate
    // instead of stopping at the first. Priority fixes the device order:
    // virtio-blk, NVMe, AHCI and ATA come before the ramdisk (QEMU attaches
    // disk.img through exactly one of them: virtio-blk-pci with --virtio,
    // otherwise the q35 AHCI controller, or the one SAVANXP_DISK_BUS names), so a
    // persistent disk wins and a pure ISO boot mounts the ramdisk. Which device
    // becomes the root is decided by fs::mount_any below, in this same order.
    block::register_driver(virtio_blk::driver());
    // NVMe disks are read-only unless the boot entry says `nvme-rw`
    // (docs/kernel/NVME.md).
    nvme::set_writable(boot::has_option(boot_info.cmdline, "nvme-rw"));
    block::register_driver(nvme::driver());
    block::register_driver(ahci::driver());
    block::register_driver(ata::driver());
    block::register_driver(ramdisk::driver());
    block::register_driver(usb::storage_driver());
    // Ultimo en la fila (prioridad negativa): rebana en devices propios
    // las particiones MBR/GPT de los discos que enumeraron los de arriba.
    block::register_driver(partition::driver());
    // LiveCD: si Limine cargo la imagen de disco como modulo, ofrecersela al
    // driver de ramdisk antes de enumerar.
    //
    // Writable but ephemeral: apps that create files and directories on the
    // root volume (Doom prepares /games/doom/savegames) need a read-write
    // filesystem. Writes go in place to the module's memory, which is ordinary
    // RAM mapped read-write by Limine's HHDM (the kernel reuses its CR3); the
    // changes last for the session and are lost on reboot, which is what a
    // LiveCD should do. Real persistence comes with installing to a disk.
    if (boot_info.disk_image_address != nullptr && boot_info.disk_image_size != 0)
    {
        ramdisk::attach_image(
            const_cast<void *>(boot_info.disk_image_address),
            boot_info.disk_image_size,
            /*writable=*/true,
            "livecd");
    }
    const size_t block_devices = block::probe_all();
    console::printf("block: %u device(s)", static_cast<unsigned>(block_devices));
    for (size_t index = 0; index < block_devices; ++index)
    {
        block::DeviceInfo device_info = {};
        if (block::device_info(index, device_info))
        {
            console::printf(
                " %s(%s)", device_info.name, device_info.writable ? "rw" : "ro");
        }
    }
    console::write("\n");
    boot_screen::show("Mounting storage");
    // The filesystem registry: fs:: decides WHICH device is mounted and WHERE,
    // and each driver only says whether it recognises the format. mount_any
    // walks the block devices (partitions included) and keeps the first one a
    // driver claims, mounted at "/". Only drivers marked can_be_root are tried
    // there, so a FAT boot drive ahead of the system disk is never the root.
    fs::initialize();
    sxfs::initialize();
    fs::register_driver(sxfs::driver());
    fs::register_driver(sxfs3::driver());
    fs::register_driver(fat::driver());
    size_t root_length = 0;
    const char* root = boot::option_value(boot_info.cmdline, "root", root_length);
    size_t root_mount = fs::kInvalidMount;
    size_t system_disk = block::kInvalidDevice;
    if (root == nullptr) {
        root_mount = fs::mount_any(fs::kRootMountPoint);
    } else {
        constexpr char partuuid[] = "PARTUUID=";
        constexpr size_t prefix_size = sizeof(partuuid) - 1;
        if (root_length > prefix_size && memcmp(root, partuuid, prefix_size) == 0) {
            const size_t device = partition::device_by_partuuid(root + prefix_size, root_length - prefix_size);
            if (device != block::kInvalidDevice) {
                block::DeviceInfo info = {};
                if (block::device_info(device, info)) {
                    console::printf("storage: root PARTUUID selects %s\n", info.name);
                }
                partition::Info slice = {};
                if (partition::info(device, slice)) {
                    system_disk = slice.parent_index;
                }
                root_mount = fs::mount(device, fs::kRootMountPoint);
            }
        }
        if (root_mount == fs::kInvalidMount) {
            console::write_line("storage: requested root volume unavailable");
        }
    }

    if (!vfs::ready())
    {
        panic("vfs: initramfs unavailable");
    }
    // attach is separate from mount because the metadata is read before vfs::
    // is ready to receive vnodes.
    const bool disk_mounted = fs::attach(root_mount);
    rtc::initialize_timezone(disk_mounted);
    // Installed systems use the EFI partition on the selected system disk.
    if (disk_mounted) {
        (void)storage::mount_boot_volume(system_disk);
    }

    const MemorySummary memory = summarize_memory(boot_info);
    savanxp_system_info system_info = {};
    copy_string_field(system_info.bootloader_name, sizeof(system_info.bootloader_name), boot_info.bootloader_name);
    copy_string_field(system_info.bootloader_version, sizeof(system_info.bootloader_version), boot_info.bootloader_version);
    copy_string_field(system_info.firmware, sizeof(system_info.firmware), firmware_type_name(boot_info.firmware_type));
    system_info.input_ready = input::keyboard_available() ? 1u : 0u;
    system_info.framebuffer_ready = ui::framebuffer_available() ? 1u : 0u;
    system_info.net_present = net::present() ? 1u : 0u;
    system_info.speaker_ready = pcspeaker::ready() ? 1u : 0u;
    system_info.block_ready = block::ready() ? 1u : 0u;
    system_info.sxfs_mounted = disk_mounted ? 1u : 0u;
    switch (timer::backend())
    {
    case timer::Backend::local_apic:
        system_info.timer_backend = SAVANXP_TIMER_LOCAL_APIC;
        break;
    case timer::Backend::pit:
        system_info.timer_backend = SAVANXP_TIMER_PIT;
        break;
    case timer::Backend::none:
    default:
        system_info.timer_backend = SAVANXP_TIMER_NONE;
        break;
    }
    system_info.timer_frequency_hz = timer::frequency_hz();
    system_info.framebuffer_width = ui::framebuffer_info().width;
    system_info.framebuffer_height = ui::framebuffer_info().height;
    system_info.framebuffer_bpp = ui::framebuffer_info().bpp;
    system_info.pci_device_count = static_cast<uint32_t>(pci::device_count());
    fs::VolumeStats root_stats = {};
    (void)fs::stats(root_mount, root_stats);
    system_info.sxfs_file_count = static_cast<uint32_t>(root_stats.file_count);
    system_info.memory_usable_bytes = memory.usable_bytes;
    system_info.memory_reclaimable_bytes = memory.reclaimable_bytes;
    system_info.memory_total_pages = memory::total_page_count();
    system_info.sxfs_total_bytes = root_stats.total_bytes;
    system_info.sxfs_used_bytes = root_stats.used_bytes;
    system_info.sxfs_free_bytes = root_stats.free_bytes;
    system_info.initramfs_size = boot_info.initramfs_size;
    process::set_boot_system_info(system_info);

    console::printf(
        "boot ready: %u MiB usable, %u MiB reclaimable, video %ux%u\n",
        static_cast<unsigned>(mib_from_bytes(memory.usable_bytes)),
        static_cast<unsigned>(mib_from_bytes(memory.reclaimable_bytes)),
        system_info.framebuffer_width,
        system_info.framebuffer_height);
    // The system runs from its disk. Without one, the initramfs under /rescue
    // still holds an init and a shell (docs/kernel/FILESYSTEMS.md).
    const char* init_path = disk_mounted ? "/bin/init" : "/rescue/bin/init";
    // Every driver has started: exclusive PCI claims, on the records alone
    // (docs/kernel/DEVICE_INVENTORY.md).
    if (boot::has_option(boot_info.cmdline, "inventory-selftest"))
    {
        inventory::selftest();
    }
    // Every class core has taken its devices: those of the drivers the
    // lifecycle self-test named are held, and refuse a stop
    // (docs/kernel/DRIVER_LIFECYCLE.md#references).
    lifecycle::run_held_selftest();
    console::printf(
        "handoff: starting %s (%s, root %s)\n",
        init_path,
        system_info.net_present != 0 ? "net online" : "net absent",
        disk_mounted ? "mounted" : "offline");
    console::write_line("");

    boot_screen::show("Starting session");
    process::start_init(init_path);
}
