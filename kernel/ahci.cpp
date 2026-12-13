#include "kernel/ahci.hpp"

#include <stddef.h>
#include <stdint.h>

#include "arch/cpu.hpp"
#include "kernel/console.hpp"
#include "kernel/inventory.hpp"
#include "kernel/lifecycle.hpp"
#include "kernel/lifecycle_selftest.hpp"
#include "kernel/pci.hpp"
#include "kernel/physical_memory.hpp"
#include "kernel/string.hpp"
#include "kernel/timer.hpp"
#include "kernel/vmm.hpp"

namespace {

// PCI class of an AHCI HBA: mass storage, SATA, AHCI 1.0 programming interface.
constexpr uint8_t kClassMassStorage = 0x01;
constexpr uint8_t kSubclassSata = 0x06;
constexpr uint8_t kProgIfAhci = 0x01;
constexpr uint8_t kAbarIndex = 5;

constexpr uint8_t kPciCommandOffset = 0x04;
constexpr uint16_t kPciCommandMemory = 1u << 1;
constexpr uint16_t kPciCommandBusMaster = 1u << 2;
constexpr uint16_t kPciCommandInterruptDisable = 1u << 10;

// HBA registers (offsets from ABAR).
constexpr uint32_t kHbaCap = 0x00;
constexpr uint32_t kHbaGhc = 0x04;
constexpr uint32_t kHbaPortsImplemented = 0x0c;
constexpr uint32_t kHbaCap2 = 0x24;
constexpr uint32_t kHbaBohc = 0x28;
constexpr uint32_t kCapS64a = 1u << 31;
constexpr uint32_t kGhcAhciEnable = 1u << 31;
constexpr uint32_t kGhcInterruptEnable = 1u << 1;
constexpr uint32_t kGhcHbaReset = 1u << 0;
constexpr uint32_t kCap2BiosHandoff = 1u << 0;
constexpr uint32_t kBohcBiosOwned = 1u << 0;
constexpr uint32_t kBohcOsOwned = 1u << 1;

// Port registers (offsets from the port's 0x80-byte block).
constexpr uint32_t kPortBase = 0x100;
constexpr uint32_t kPortStride = 0x80;
constexpr uint32_t kPxClb = 0x00;
constexpr uint32_t kPxClbu = 0x04;
constexpr uint32_t kPxFb = 0x08;
constexpr uint32_t kPxFbu = 0x0c;
constexpr uint32_t kPxIs = 0x10;
constexpr uint32_t kPxIe = 0x14;
constexpr uint32_t kPxCmd = 0x18;
constexpr uint32_t kPxTfd = 0x20;
constexpr uint32_t kPxSig = 0x24;
constexpr uint32_t kPxSsts = 0x28;
constexpr uint32_t kPxSerr = 0x30;
constexpr uint32_t kPxCi = 0x38;

constexpr uint32_t kCmdStart = 1u << 0;
constexpr uint32_t kCmdSpinUp = 1u << 1;
constexpr uint32_t kCmdPowerOn = 1u << 2;
constexpr uint32_t kCmdFisReceiveEnable = 1u << 4;
constexpr uint32_t kCmdFisReceiveRunning = 1u << 14;
constexpr uint32_t kCmdListRunning = 1u << 15;

constexpr uint32_t kIsTaskFileError = 1u << 30;
constexpr uint32_t kIsFatalErrors = (1u << 30) | (1u << 29) | (1u << 28) | (1u << 27);

constexpr uint8_t kTfdErr = 1u << 0;
constexpr uint8_t kTfdDrq = 1u << 3;
constexpr uint8_t kTfdBsy = 1u << 7;

constexpr uint32_t kSstsDetPresent = 3;
constexpr uint32_t kSstsDetNoPhy = 1;
constexpr uint32_t kSigSataDisk = 0x00000101u;

// ATA commands. All data commands use 48-bit LBA.
constexpr uint8_t kAtaIdentify = 0xec;
constexpr uint8_t kAtaReadDmaExt = 0x25;
constexpr uint8_t kAtaWriteDmaExt = 0x35;
constexpr uint8_t kAtaFlushCacheExt = 0xea;
constexpr uint8_t kFisTypeRegH2d = 0x27;

// Per-port memory, one page: command list (32 headers x 32 bytes, 1 KiB
// aligned), received-FIS area (256 bytes, 256 aligned), and the one command
// table this driver uses (128-byte header + PRDT, 128 aligned).
constexpr size_t kCommandListOffset = 0;
constexpr size_t kReceivedFisOffset = 1024;
constexpr size_t kCommandTableOffset = 1280;
constexpr size_t kPrdtOffsetInTable = 0x80;

// DMA bounce buffer: one physically contiguous run, so one PRDT entry covers
// a whole request. 256 sectors is also what a 16-bit count of 0x100 carries.
constexpr uint32_t kMaxSectorsPerCommand = 256;
constexpr size_t kBounceBytes = static_cast<size_t>(kMaxSectorsPerCommand) * block::kSectorSize;
constexpr uint64_t kBouncePages = kBounceBytes / memory::kPageSize;

// Polling budgets, in register reads. Generous: a spin is an MMIO read, which
// under virtualization is a VM exit of a microsecond or more.
constexpr uint32_t kCommandSpins = 200000000u;
constexpr uint32_t kEngineSpins = 1000000u;

// HBAs and disks across all of them; disks are named ahci0 to ahci7 in the
// order they are found, HBAs in PCI scan order: an add-in card on a lower
// bus or slot than the board's controller names its disks first.
constexpr size_t kMaxControllers = 4;
constexpr size_t kMaxDisks = 8;

struct [[gnu::packed]] CommandHeader {
    uint16_t flags;          // CFL in bits 0-4, W (write) bit 6
    uint16_t prdt_length;
    uint32_t prd_byte_count;
    uint32_t table_base;
    uint32_t table_base_upper;
    uint32_t reserved[4];
};
static_assert(sizeof(CommandHeader) == 32);

struct [[gnu::packed]] PrdtEntry {
    uint32_t data_base;
    uint32_t data_base_upper;
    uint32_t reserved;
    uint32_t byte_count_flags; // byte count - 1 in bits 0-21
};
static_assert(sizeof(PrdtEntry) == 16);

struct Disk {
    volatile uint8_t* port;
    memory::PageAllocation port_memory;
    uint32_t sector_count;
    uint8_t port_index;
    char name[8];
    block::DeviceIdentity identity;
};

// One HBA, from its start to its stop (docs/kernel/DRIVER_LIFECYCLE.md).
struct Controller {
    pci::DeviceInfo pci;
    volatile uint8_t* abar;
    bool s64a; // 64-bit DMA addresses
    // The slot is taken: started, or failed with what it took kept.
    bool in_use;
    bool started;
    // Set while a failed start unwinds: the function is then given back as
    // a failed start, not as a clean stop.
    bool start_failing;
    // This HBA counts among the users of the shared bounce buffer.
    bool holds_bounce;
    lifecycle::Acquired acquired;
    Disk disks[kMaxDisks];
    size_t disk_count;
};

Controller g_controllers[kMaxControllers] = {};
// One bounce buffer for every disk: requests are polled to completion one at
// a time, whichever HBA they go to. Allocated by the first HBA that starts,
// freed when the last one stops.
memory::PageAllocation g_bounce = {};
size_t g_bounce_users = 0;

uint32_t read_reg(volatile uint8_t* base, uint32_t offset) {
    return *reinterpret_cast<volatile uint32_t*>(base + offset);
}

void write_reg(volatile uint8_t* base, uint32_t offset, uint32_t value) {
    *reinterpret_cast<volatile uint32_t*>(base + offset) = value;
}

void barrier() {
    arch::memory_barrier();
}

bool wait_clear(volatile uint8_t* base, uint32_t offset, uint32_t mask, uint32_t spins) {
    while ((read_reg(base, offset) & mask) != 0) {
        if (--spins == 0) {
            return false;
        }
    }
    return true;
}

bool address_fits(const Controller& controller, uint64_t physical) {
    return controller.s64a || (physical >> 32) == 0;
}

// Stops the command list and FIS receive engines (AHCI 1.3, 10.1.2).
bool stop_port(volatile uint8_t* port) {
    write_reg(port, kPxCmd, read_reg(port, kPxCmd) & ~kCmdStart);
    if (!wait_clear(port, kPxCmd, kCmdListRunning, kEngineSpins)) {
        return false;
    }
    write_reg(port, kPxCmd, read_reg(port, kPxCmd) & ~kCmdFisReceiveEnable);
    return wait_clear(port, kPxCmd, kCmdFisReceiveRunning, kEngineSpins);
}

bool start_port(volatile uint8_t* port) {
    if (!wait_clear(port, kPxTfd, kTfdBsy | kTfdDrq, kEngineSpins)) {
        return false;
    }
    write_reg(port, kPxCmd, read_reg(port, kPxCmd) | kCmdFisReceiveEnable);
    write_reg(port, kPxCmd, read_reg(port, kPxCmd) | kCmdStart);
    return true;
}

// After a task-file error the port stays stopped until software restarts it:
// clear the error state and start the engines again so the next request runs.
void recover_port(volatile uint8_t* port) {
    (void)stop_port(port);
    write_reg(port, kPxSerr, 0xffffffffu);
    write_reg(port, kPxIs, 0xffffffffu);
    (void)start_port(port);
}

// Issues one command in slot 0 and polls until the HBA clears it. `bytes` is
// the transfer through the bounce buffer, 0 for a non-data command.
bool issue(Disk& disk, uint8_t command, uint64_t lba, uint32_t sector_count, size_t bytes, bool write) {
    uint8_t* memory_base = static_cast<uint8_t*>(disk.port_memory.virtual_address);
    const uint64_t memory_physical = disk.port_memory.physical_address;
    auto* header = reinterpret_cast<CommandHeader*>(memory_base + kCommandListOffset);
    uint8_t* table = memory_base + kCommandTableOffset;
    auto* prdt = reinterpret_cast<PrdtEntry*>(table + kPrdtOffsetInTable);

    memset(table, 0, kPrdtOffsetInTable + sizeof(PrdtEntry));
    uint8_t* fis = table;
    fis[0] = kFisTypeRegH2d;
    fis[1] = 0x80; // C: this FIS carries a command
    fis[2] = command;
    fis[4] = static_cast<uint8_t>(lba);
    fis[5] = static_cast<uint8_t>(lba >> 8);
    fis[6] = static_cast<uint8_t>(lba >> 16);
    fis[7] = command == kAtaIdentify ? 0 : 0x40; // LBA mode
    fis[8] = static_cast<uint8_t>(lba >> 24);
    fis[9] = static_cast<uint8_t>(lba >> 32);
    fis[10] = static_cast<uint8_t>(lba >> 40);
    fis[12] = static_cast<uint8_t>(sector_count);
    fis[13] = static_cast<uint8_t>(sector_count >> 8);

    if (bytes != 0) {
        prdt->data_base = static_cast<uint32_t>(g_bounce.physical_address);
        prdt->data_base_upper = static_cast<uint32_t>(g_bounce.physical_address >> 32);
        prdt->byte_count_flags = static_cast<uint32_t>(bytes - 1u);
    }

    const uint64_t table_physical = memory_physical + kCommandTableOffset;
    memset(header, 0, sizeof(*header));
    header->flags = static_cast<uint16_t>(5u | (write ? (1u << 6) : 0u)); // CFL = 5 dwords
    header->prdt_length = bytes != 0 ? 1 : 0;
    header->table_base = static_cast<uint32_t>(table_physical);
    header->table_base_upper = static_cast<uint32_t>(table_physical >> 32);

    write_reg(disk.port, kPxIs, 0xffffffffu);
    if (!wait_clear(disk.port, kPxTfd, kTfdBsy | kTfdDrq, kEngineSpins)) {
        recover_port(disk.port);
        return false;
    }
    barrier();
    write_reg(disk.port, kPxCi, 1u);

    uint32_t spins = kCommandSpins;
    while ((read_reg(disk.port, kPxCi) & 1u) != 0) {
        if ((read_reg(disk.port, kPxIs) & kIsFatalErrors) != 0 || --spins == 0) {
            console::printf("ahci: %s command %x failed is=%x tfd=%x\n",
                disk.name, static_cast<unsigned>(command),
                static_cast<unsigned>(read_reg(disk.port, kPxIs)),
                static_cast<unsigned>(read_reg(disk.port, kPxTfd)));
            recover_port(disk.port);
            return false;
        }
    }
    barrier();
    if ((read_reg(disk.port, kPxIs) & kIsTaskFileError) != 0 ||
        (read_reg(disk.port, kPxTfd) & kTfdErr) != 0) {
        recover_port(disk.port);
        return false;
    }
    return true;
}

bool rw_sectors(void* context, uint32_t lba, uint32_t sector_count, void* buffer, bool write) {
    Disk& disk = *static_cast<Disk*>(context);
    auto* bytes = static_cast<uint8_t*>(buffer);
    uint8_t* bounce = static_cast<uint8_t*>(g_bounce.virtual_address);
    while (sector_count != 0) {
        const uint32_t chunk = sector_count < kMaxSectorsPerCommand ? sector_count : kMaxSectorsPerCommand;
        const size_t chunk_bytes = static_cast<size_t>(chunk) * block::kSectorSize;
        if (write) {
            memcpy(bounce, bytes, chunk_bytes);
        }
        if (!issue(disk, write ? kAtaWriteDmaExt : kAtaReadDmaExt, lba, chunk, chunk_bytes, write)) {
            return false;
        }
        if (!write) {
            memcpy(bytes, bounce, chunk_bytes);
        }
        lba += chunk;
        bytes += chunk_bytes;
        sector_count -= chunk;
    }
    return true;
}

bool read_op(void* context, uint32_t lba, uint32_t sector_count, void* buffer) {
    return rw_sectors(context, lba, sector_count, buffer, false);
}

bool write_op(void* context, uint32_t lba, uint32_t sector_count, const void* buffer) {
    return rw_sectors(context, lba, sector_count, const_cast<void*>(buffer), true);
}

bool flush_op(void* context) {
    Disk& disk = *static_cast<Disk*>(context);
    return issue(disk, kAtaFlushCacheExt, 0, 0, 0, false);
}

const block::DeviceOps kOps = {
    &read_op,
    &write_op,
    &flush_op,
    /*deferred_writes=*/true,
};

// Takes the HBA from the firmware if it advertises BIOS/OS handoff.
void claim_from_firmware(volatile uint8_t* abar) {
    if ((read_reg(abar, kHbaCap2) & kCap2BiosHandoff) == 0) {
        return;
    }
    write_reg(abar, kHbaBohc, read_reg(abar, kHbaBohc) | kBohcOsOwned);
    (void)wait_clear(abar, kHbaBohc, kBohcBiosOwned, kEngineSpins);
}

// Disks brought up on every HBA in use other than `self`: the names and the
// eight-disk limit run across all of them.
size_t disks_elsewhere(const Controller* self) {
    size_t count = 0;
    for (const Controller& controller : g_controllers) {
        if (&controller != self && controller.in_use) {
            count += controller.disk_count;
        }
    }
    return count;
}

// Stops a port that was started for a disk that will not be used, and frees
// its page. A port that does not stop keeps its page: the HBA may still
// write it.
void abandon_port(volatile uint8_t* port, uint8_t port_index, memory::PageAllocation& port_memory) {
    if (!stop_port(port)) {
        console::printf("ahci: port %u does not stop; its page is kept\n", static_cast<unsigned>(port_index));
        return;
    }
    (void)memory::free_allocation(port_memory);
}

// True once `offset` reads other than `value`, false at the deadline.
bool wait_change(volatile uint8_t* port, uint32_t offset, uint32_t mask, uint32_t value, uint64_t timeout_ns) {
    const uint64_t deadline = timer::monotonic_ns() + timeout_ns;
    while ((read_reg(port, offset) & mask) == value) {
        if (timer::monotonic_ns() >= deadline) {
            return false;
        }
        arch::cpu_relax();
    }
    return true;
}

// Spins the port up, points it at our command list and FIS area, takes the
// signature, and starts it. The link and the signature are not left to the
// firmware: after an HBA reset (recover) the port is spun down and PxSIG
// reads all ones until the device's first D2H FIS arrives, which the HBA
// only takes with FIS receive on (AHCI 1.3.1, 10.1.1 and 10.1.2). Returns
// false for anything that is not a SATA disk ready to take commands.
bool bring_up_port(Controller& controller, uint8_t port_index, size_t disk_number, Disk& disk) {
    volatile uint8_t* port = controller.abar + kPortBase + static_cast<uint32_t>(port_index) * kPortStride;
    write_reg(port, kPxCmd, read_reg(port, kPxCmd) | kCmdSpinUp | kCmdPowerOn);
    // A device seen with no link yet (DET 1) gets 10 ms to establish one; a
    // port with nothing behind it (DET 0) is not waited for.
    if ((read_reg(port, kPxSsts) & 0x0fu) == kSstsDetNoPhy) {
        (void)wait_change(port, kPxSsts, 0x0fu, kSstsDetNoPhy, 10000000ull);
    }
    if ((read_reg(port, kPxSsts) & 0x0fu) != kSstsDetPresent) {
        return false;
    }
    if (!stop_port(port)) {
        console::printf("ahci: port %u does not stop\n", static_cast<unsigned>(port_index));
        return false;
    }

    memory::PageAllocation port_memory = {};
    if (!memory::allocate_page(port_memory)) {
        return false;
    }
    if (!address_fits(controller, port_memory.physical_address)) {
        (void)memory::free_allocation(port_memory);
        return false;
    }
    memset(port_memory.virtual_address, 0, memory::kPageSize);
    const uint64_t list_physical = port_memory.physical_address + kCommandListOffset;
    const uint64_t fis_physical = port_memory.physical_address + kReceivedFisOffset;
    write_reg(port, kPxClb, static_cast<uint32_t>(list_physical));
    write_reg(port, kPxClbu, static_cast<uint32_t>(list_physical >> 32));
    write_reg(port, kPxFb, static_cast<uint32_t>(fis_physical));
    write_reg(port, kPxFbu, static_cast<uint32_t>(fis_physical >> 32));
    write_reg(port, kPxIe, 0);
    write_reg(port, kPxSerr, 0xffffffffu);
    write_reg(port, kPxIs, 0xffffffffu);
    write_reg(port, kPxCmd, read_reg(port, kPxCmd) | kCmdFisReceiveEnable);
    (void)wait_change(port, kPxSig, 0xffffffffu, 0xffffffffu, 500000000ull);
    if (read_reg(port, kPxSig) != kSigSataDisk) {
        abandon_port(port, port_index, port_memory);
        return false;
    }
    if (!start_port(port)) {
        console::printf("ahci: port %u does not start\n", static_cast<unsigned>(port_index));
        abandon_port(port, port_index, port_memory);
        return false;
    }

    disk = {};
    disk.port = port;
    disk.port_memory = port_memory;
    disk.port_index = port_index;
    disk.name[0] = 'a';
    disk.name[1] = 'h';
    disk.name[2] = 'c';
    disk.name[3] = 'i';
    disk.name[4] = static_cast<char>('0' + disk_number);
    disk.name[5] = 0;

    // IDENTIFY DEVICE: words 100-103 are the 48-bit sector count, 60-61 the
    // 28-bit one for drives without LBA48.
    if (!issue(disk, kAtaIdentify, 0, 0, block::kSectorSize, false)) {
        console::printf("ahci: port %u IDENTIFY failed\n", static_cast<unsigned>(port_index));
        abandon_port(port, port_index, port_memory);
        disk = {};
        return false;
    }
    const auto* identify = static_cast<const uint16_t*>(g_bounce.virtual_address);
    uint64_t sectors = static_cast<uint64_t>(identify[100]) |
        (static_cast<uint64_t>(identify[101]) << 16) |
        (static_cast<uint64_t>(identify[102]) << 32) |
        (static_cast<uint64_t>(identify[103]) << 48);
    if (sectors == 0) {
        sectors = static_cast<uint64_t>(identify[60]) | (static_cast<uint64_t>(identify[61]) << 16);
    }
    if (sectors == 0) {
        abandon_port(port, port_index, port_memory);
        disk = {};
        return false;
    }
    // block:: addresses 32-bit sector counts; a bigger disk is exposed up to
    // its first 2 TiB. full_sectors keeps the truth for whoever edits tables.
    disk.sector_count = sectors > 0xffffffffu ? 0xffffffffu : static_cast<uint32_t>(sectors);
    disk.identity.full_sectors = sectors;
    // Words 27-46: model, 10-19: serial.
    block::copy_ata_string(identify, 27, 20, disk.identity.model, sizeof(disk.identity.model));
    block::copy_ata_string(identify, 10, 10, disk.identity.serial, sizeof(disk.identity.serial));
    return true;
}

bool is_hba(const pci::DeviceInfo& info) {
    return info.class_code == kClassMassStorage && info.subclass == kSubclassSata && info.prog_if == kProgIfAhci;
}

/* ---- start and stop (docs/kernel/DRIVER_LIFECYCLE.md) ---------------------
 *
 * start() takes one HBA in stages, each pushing onto its controller's record
 * how to give back what it took; a failed stage quiesces the HBA and unwinds
 * exactly that, and stop() unwinds the rest once quiesce() has proved it
 * quiet. enumerate() registers the disks with block:: after start(); block::
 * cannot take a disk back yet, so only the self-test, which runs before
 * block:: probes, ever stops an HBA. */

constexpr char kDriverName[] = "ahci";
// claim, registers, controller, buffers, ports.
constexpr unsigned kStartStages = 5;

void release_function(void* context) {
    Controller& controller = *static_cast<Controller*>(context);
    if (controller.start_failing) {
        (void)inventory::pci_release_failed(controller.pci, kDriverName);
    } else {
        (void)inventory::pci_release(controller.pci, kDriverName);
    }
    // The register window stays mapped for the next start
    // (vm::map_device_registers).
    controller.abar = nullptr;
}

void release_bounce(void* context) {
    Controller& controller = *static_cast<Controller*>(context);
    if (!controller.holds_bounce) {
        return;
    }
    controller.holds_bounce = false;
    if (--g_bounce_users == 0) {
        (void)memory::free_allocation(g_bounce);
        g_bounce = {};
    }
}

// The ports' engines are already stopped (quiesce): their pages go.
void release_ports(void* context) {
    Controller& controller = *static_cast<Controller*>(context);
    for (size_t index = 0; index < controller.disk_count; ++index) {
        (void)memory::free_allocation(controller.disks[index].port_memory);
        controller.disks[index] = {};
    }
    controller.disk_count = 0;
}

bool stage_failed(unsigned stage, const char* name) {
    if (!lifecycle::injected(kDriverName, stage)) {
        return false;
    }
    console::printf("ahci: start stage %u (%s) failed by injection\n", stage, name);
    return true;
}

void set_bus_master(const pci::DeviceInfo& hba, bool on) {
    const uint16_t command = pci::read_config_u16(hba.bus, hba.slot, hba.function, kPciCommandOffset);
    pci::write_config_u16(hba.bus, hba.slot, hba.function, kPciCommandOffset,
        static_cast<uint16_t>(on ? (command | kPciCommandBusMaster) : (command & ~kPciCommandBusMaster)));
}

// Every port this driver started stopped and its interrupts masked, the
// HBA's interrupts off, bus mastering off, and all of it read back: true only
// when the HBA can neither interrupt nor reach memory.
bool quiesce(Controller& controller) {
    bool quiet = true;
    if (controller.abar != nullptr) {
        for (size_t index = 0; index < controller.disk_count; ++index) {
            volatile uint8_t* port = controller.disks[index].port;
            write_reg(port, kPxIe, 0);
            (void)stop_port(port);
            quiet = quiet && (read_reg(port, kPxCmd) &
                (kCmdStart | kCmdListRunning | kCmdFisReceiveEnable | kCmdFisReceiveRunning)) == 0 &&
                read_reg(port, kPxIe) == 0;
        }
        write_reg(controller.abar, kHbaGhc, read_reg(controller.abar, kHbaGhc) & ~kGhcInterruptEnable);
        quiet = quiet && (read_reg(controller.abar, kHbaGhc) & kGhcInterruptEnable) == 0;
    }
    set_bus_master(controller.pci, false);
    const uint16_t command = pci::read_config_u16(controller.pci.bus, controller.pci.slot,
        controller.pci.function, kPciCommandOffset);
    return quiet && (command & kPciCommandBusMaster) == 0 && !lifecycle::quiesce_injected(kDriverName);
}

Controller* controller_of(const pci::DeviceInfo& hba) {
    for (Controller& controller : g_controllers) {
        if (controller.in_use && controller.pci.bus == hba.bus && controller.pci.slot == hba.slot &&
            controller.pci.function == hba.function) {
            return &controller;
        }
    }
    return nullptr;
}

// The HBA's registers, its controller state, the DMA buffer and its disks, in
// that order. False with everything given back; the HBA is left alone if
// another driver holds it.
bool start(const pci::DeviceInfo& hba) {
    Controller* slot = nullptr;
    for (Controller& candidate : g_controllers) {
        if (!candidate.in_use) {
            slot = &candidate;
            break;
        }
    }
    if (slot == nullptr || controller_of(hba) != nullptr) {
        console::write_line("ahci: no controller slot left");
        return false;
    }
    Controller& controller = *slot;
    controller.pci = hba;
    controller.abar = nullptr;
    controller.s64a = false;
    controller.started = false;
    controller.start_failing = false;
    controller.holds_bounce = false;
    controller.disk_count = 0;

    unsigned stage = 1;
    if (stage_failed(stage, "claim") || !inventory::pci_claim(hba, kDriverName)) {
        return false;
    }
    controller.in_use = true;
    bool ok = controller.acquired.push("claim", &release_function, &controller);

    if (ok) {
        // The ABAR, claimed with its length and mapped for the rest of the
        // boot; memory decoding on.
        ++stage;
        ok = !stage_failed(stage, "registers");
        pci::BarInfo abar = {};
        if (ok && (!pci::bar_info(hba, kAbarIndex, abar) || abar.io_space || abar.base == 0)) {
            console::write_line("ahci: HBA without a memory ABAR");
            ok = false;
        }
        ok = ok && inventory::pci_claim_bar(hba, abar);
        void* abar_virtual = nullptr;
        if (ok && !vm::map_device_registers(abar.base, static_cast<size_t>(abar.size),
                vm::kPageWriteThrough | vm::kPageCacheDisable, &abar_virtual)) {
            console::write_line("ahci: cannot map ABAR");
            ok = false;
        }
        if (ok) {
            controller.abar = static_cast<volatile uint8_t*>(abar_virtual);
            const uint16_t command = pci::read_config_u16(hba.bus, hba.slot, hba.function, kPciCommandOffset);
            pci::write_config_u16(hba.bus, hba.slot, hba.function, kPciCommandOffset,
                static_cast<uint16_t>(command | kPciCommandMemory | kPciCommandInterruptDisable));
        }
    }
    if (ok) {
        // Taken from the firmware, in AHCI mode with interrupts off
        // (requests are completed by polling), bus mastering on. Nothing to
        // give back: quiesce() turns it all off.
        ++stage;
        ok = !stage_failed(stage, "controller");
        if (ok) {
            set_bus_master(hba, true);
            claim_from_firmware(controller.abar);
            controller.s64a = (read_reg(controller.abar, kHbaCap) & kCapS64a) != 0;
            write_reg(controller.abar, kHbaGhc,
                (read_reg(controller.abar, kHbaGhc) | kGhcAhciEnable) & ~kGhcInterruptEnable);
        }
    }
    if (ok) {
        // The shared bounce buffer, recorded first so a failed allocation is
        // undone too.
        ++stage;
        ok = !stage_failed(stage, "buffers") && controller.acquired.push("buffers", &release_bounce, &controller);
        if (ok && g_bounce_users == 0 && !memory::allocate_contiguous_pages(kBouncePages, g_bounce)) {
            console::write_line("ahci: no memory for the DMA buffer");
            ok = false;
        }
        if (ok) {
            ++g_bounce_users;
            controller.holds_bounce = true;
            if (!address_fits(controller, g_bounce.physical_address)) {
                console::printf("ahci: %x:%x.%u cannot reach the DMA buffer above 4 GiB\n",
                    static_cast<unsigned>(hba.bus), static_cast<unsigned>(hba.slot),
                    static_cast<unsigned>(hba.function));
                ok = false;
            }
        }
    }
    if (ok) {
        // Every implemented port with a SATA disk behind it, up to eight
        // disks across all HBAs. An HBA with none is still started.
        ++stage;
        ok = !stage_failed(stage, "ports") && controller.acquired.push("ports", &release_ports, &controller);
        if (ok) {
            const size_t first_disk = disks_elsewhere(&controller);
            const uint32_t implemented = read_reg(controller.abar, kHbaPortsImplemented);
            for (uint8_t port_index = 0; port_index < 32 && first_disk + controller.disk_count < kMaxDisks;
                 ++port_index) {
                if ((implemented & (1u << port_index)) != 0 &&
                    bring_up_port(controller, port_index, first_disk + controller.disk_count,
                        controller.disks[controller.disk_count])) {
                    ++controller.disk_count;
                }
            }
        }
    }
    if (!ok) {
        console::printf("ahci: could not start at %x:%x.%u (stage %u); everything it took is given back\n",
            static_cast<unsigned>(hba.bus), static_cast<unsigned>(hba.slot),
            static_cast<unsigned>(hba.function), stage);
        // Quiet first: a page the HBA may still write is never freed.
        if (!quiesce(controller)) {
            console::write_line("ahci: the HBA did not quiesce; it keeps what it took");
            inventory::pci_failed(hba);
            return false;
        }
        controller.start_failing = true;
        controller.acquired.unwind();
        controller.start_failing = false;
        controller.in_use = false;
        return false;
    }
    controller.started = true;
    inventory::pci_started(hba);
    return true;
}

// Quiet, then everything start() took given back. An HBA that will not
// quiesce keeps all of it and is listed as failed.
bool stop(const pci::DeviceInfo& hba) {
    Controller* controller = controller_of(hba);
    if (controller == nullptr || !controller->started) {
        return true;
    }
    if (!quiesce(*controller)) {
        console::write_line("ahci: the HBA did not quiesce; it keeps its pages");
        inventory::pci_failed(hba);
        return false;
    }
    controller->acquired.unwind();
    controller->started = false;
    controller->in_use = false;
    return true;
}

// An HBA listed FAILED with everything kept
// (docs/kernel/DRIVER_LIFECYCLE.md#recover): its own reset (GHC.HR, which
// stops every port's engines and puts the HBA's registers back to their
// power-on values), a bounded wait for it to read back 0, then quiesce read
// back. Quiet, everything is given back and the HBA started anew; still not
// quiet, it keeps it all.
bool recover(const pci::DeviceInfo& hba) {
    Controller* controller = controller_of(hba);
    if (controller == nullptr || !controller->started) {
        return false;
    }
    write_reg(controller->abar, kHbaGhc, read_reg(controller->abar, kHbaGhc) | kGhcHbaReset);
    // AHCI 1.3.1, 10.4.3: the HBA clears HR within a second.
    const uint64_t deadline = timer::monotonic_ns() + 1000000000ull;
    while ((read_reg(controller->abar, kHbaGhc) & kGhcHbaReset) != 0 && timer::monotonic_ns() < deadline) {
        arch::cpu_relax();
    }
    if (!quiesce(*controller)) {
        console::write_line("ahci: the HBA is still not quiet after its reset; it keeps its pages");
        inventory::pci_failed(hba);
        return false;
    }
    controller->acquired.unwind();
    controller->started = false;
    controller->in_use = false;
    return start(hba);
}

bool idle(const pci::DeviceInfo& hba) {
    return controller_of(hba) == nullptr;
}

// The nth AHCI function no other driver holds, in PCI scan order.
bool find_hba(size_t nth, pci::DeviceInfo& found) {
    if (!pci::ready()) {
        return false;
    }
    const size_t count = pci::device_count();
    for (size_t index = 0; index < count; ++index) {
        pci::DeviceInfo info = {};
        if (pci::device_info(index, info) && is_hba(info) && inventory::pci_available(info, kDriverName)) {
            if (nth == 0) {
                found = info;
                return true;
            }
            --nth;
        }
    }
    return false;
}

// Sector 0 of every disk the HBA found, read as block:: would. An HBA that
// found none has nothing to come up: the self-test runs on HBAs with disks.
bool bring_up(const pci::DeviceInfo& hba) {
    Controller* controller = controller_of(hba);
    if (controller == nullptr || controller->disk_count == 0) {
        return false;
    }
    static uint8_t sector[block::kSectorSize];
    for (size_t index = 0; index < controller->disk_count; ++index) {
        if (!rw_sectors(&controller->disks[index], 0, 1, sector, false)) {
            return false;
        }
    }
    return true;
}

const lifecycle::Subject kSubject = {
    kDriverName,
    kStartStages,
    &find_hba,
    &start,
    &bring_up,
    &stop,
    &idle,
    nullptr,
    &recover,
};

// Every AHCI function no other driver holds, each started with its own ports
// and its disks registered, in PCI scan order.
void enumerate() {
    if (!pci::ready()) {
        return;
    }
    const size_t count = pci::device_count();
    for (size_t index = 0; index < count; ++index) {
        pci::DeviceInfo hba = {};
        if (!pci::device_info(index, hba) || !is_hba(hba) || !inventory::pci_available(hba, kDriverName) ||
            !start(hba)) {
            continue;
        }
        // block:: holds the HBA and its disks for good.
        (void)inventory::pci_reference(hba, lifecycle::Holder::session);
        Controller& controller = *controller_of(hba);
        for (size_t disk_index = 0; disk_index < controller.disk_count; ++disk_index) {
            Disk& disk = controller.disks[disk_index];
            (void)block::register_device(kOps, &disk, disk.sector_count, /*writable=*/true, disk.name,
                &disk.identity);
            console::printf("ahci: %s port %u, %u sectors, \"%s\" serial \"%s\"\n", disk.name,
                static_cast<unsigned>(disk.port_index), static_cast<unsigned>(disk.sector_count),
                disk.identity.model, disk.identity.serial);
        }
    }
}

// Above ata (100), below virtio-blk (110): the three never serve the same disk,
// so this only fixes the device order if they coexist on different disks.
constexpr int kDriverPriority = 105;

const block::Driver kDriver = {
    "ahci",
    kDriverPriority,
    &enumerate,
    nullptr,
};

} // namespace

namespace ahci {

const block::Driver& driver() { return kDriver; }

const lifecycle::Subject& lifecycle_subject() { return kSubject; }

} // namespace ahci
