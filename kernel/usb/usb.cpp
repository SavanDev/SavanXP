// The USB core: finds devices on the controllers' ports, reads their
// descriptors, configures them and hands their interfaces to the class
// drivers. See docs/roadmaps/done/USB_ROADMAP.md.

#include "kernel/usb.hpp"

#include <stddef.h>
#include <stdint.h>

#include "arch/cpu.hpp"
#include "kernel/console.hpp"
#include "kernel/inventory.hpp"
#include "kernel/inventory_rules.hpp"
#include "kernel/string.hpp"
#include "kernel/timer.hpp"
#include "usb_internal.hpp"

namespace {

using usb::Device;
using usb::Speed;

usb::Device g_devices[usb::kMaxDevices] = {};
const usb::ClassDriver* g_class_drivers[usb::kMaxClassDrivers] = {};
size_t g_class_driver_count = 0;
bool g_ready = false;

Device* allocate_device() {
    for (Device& device : g_devices) {
        if (!device.present) {
            const uint32_t generation = device.generation + 1;
            memset(&device, 0, sizeof(device));
            device.generation = generation;
            device.present = true;
            return &device;
        }
    }
    return nullptr;
}

void free_device(Device& device) {
    const uint32_t generation = device.generation + 1;
    memset(&device, 0, sizeof(device));
    device.generation = generation;
}

// "uhci1 port 1" for root port 1 of the second UHCI controller, "uhci1 port
// 1.3" for port 3 of a hub on that root port.
void format_path(const Device& device, char* out, size_t capacity) {
    size_t prefix = 0;
    const char* name = usb::hc::controller_name(device.controller);
    for (size_t i = 0; name[i] != 0 && prefix + 1 < capacity; ++i) {
        out[prefix++] = name[i];
    }
    unsigned local = usb::hc::local_index(device.controller);
    char index_digits[4] = {};
    size_t digit_count = 0;
    do {
        index_digits[digit_count++] = static_cast<char>('0' + local % 10);
        local /= 10;
    } while (local != 0 && digit_count < sizeof(index_digits));
    while (digit_count > 0 && prefix + 1 < capacity) {
        out[prefix++] = index_digits[--digit_count];
    }
    for (const char* text = " port "; *text != 0 && prefix + 1 < capacity; ++text) {
        out[prefix++] = *text;
    }
    out += prefix;
    capacity -= prefix;

    char reversed[32] = {};
    size_t length = 0;
    const Device* node = &device;
    while (node != nullptr && length + 4 < sizeof(reversed)) {
        const unsigned port = node->parent != nullptr ? node->parent_port : node->root_port;
        char digits[4] = {};
        size_t count = 0;
        unsigned value = port;
        do {
            digits[count++] = static_cast<char>('0' + value % 10);
            value /= 10;
        } while (value != 0 && count < sizeof(digits));
        for (size_t i = 0; i < count; ++i) {
            reversed[length++] = digits[i];
        }
        node = node->parent;
        if (node != nullptr) {
            reversed[length++] = '.';
        }
    }
    size_t written = 0;
    for (size_t i = length; i > 0 && written + 1 < capacity; --i) {
        out[written++] = reversed[i - 1];
    }
    out[written] = 0;
}

} // namespace

// ASCII of a string descriptor in US English, '?' for anything else.
void usb::read_string(Device& device, uint8_t index, char* out, size_t capacity) {
    out[0] = 0;
    if (index == 0) {
        return;
    }
    uint8_t buffer[255] = {};
    if (usb::get_descriptor(device, usb::kDescriptorString, index, buffer, sizeof(buffer)) != usb::status_ok ||
        buffer[0] < 2) {
        return;
    }
    size_t length = 0;
    for (size_t i = 2; i + 1 < buffer[0] && length + 1 < capacity; i += 2) {
        const uint16_t c = static_cast<uint16_t>(buffer[i] | (buffer[i + 1] << 8));
        out[length++] = c >= 0x20 && c < 0x7f ? static_cast<char>(c) : '?';
    }
    while (length > 0 && out[length - 1] == ' ') {
        --length;
    }
    out[length] = 0;
}

namespace {

// Reads the device's first configuration, whole.
bool read_configuration(Device& device) {
    usb::ConfigurationDescriptor header = {};
    if (usb::get_descriptor(device, usb::kDescriptorConfiguration, 0, &header, sizeof(header)) != usb::status_ok ||
        header.total_length < sizeof(header)) {
        return false;
    }
    uint16_t length = header.total_length;
    if (length > usb::kMaxConfiguration) {
        length = usb::kMaxConfiguration;
    }
    if (usb::get_descriptor(device, usb::kDescriptorConfiguration, 0, device.configuration, length) !=
        usb::status_ok) {
        return false;
    }
    device.configuration_length = length;
    return true;
}

// The class driver that took the interface, or nullptr.
const usb::ClassDriver* claim(Device& device, const usb::InterfaceDescriptor& interface, const uint8_t* extra,
    size_t extra_length) {
    for (size_t i = 0; i < g_class_driver_count; ++i) {
        const usb::ClassDriver& driver = *g_class_drivers[i];
        if (!driver.probe(device, interface, extra, extra_length)) {
            continue;
        }
        for (const usb::ClassDriver*& slot : device.drivers) {
            if (slot == nullptr || slot == &driver) {
                slot = &driver;
                break;
            }
        }
        return &driver;
    }
    return nullptr;
}

// Keeps what the inventory lists about an interface offered to the drivers.
void record_interface(Device& device, const usb::InterfaceDescriptor& interface, const usb::ClassDriver* driver) {
    if (device.interface_count >= usb::kMaxInterfaces) {
        return;
    }
    usb::InterfaceRecord& record = device.interfaces[device.interface_count++];
    record.inventory_id = inventory::allocate_id();
    record.number = interface.interface_number;
    record.interface_class = interface.interface_class;
    record.interface_subclass = interface.interface_subclass;
    record.interface_protocol = interface.interface_protocol;
    record.driver = driver;
}

// Offers every interface (alternate setting 0) to the class drivers.
void offer_interfaces(Device& device) {
    const uint8_t* bytes = device.configuration;
    const size_t total = device.configuration_length;
    size_t offset = 0;
    while (offset + 2 <= total) {
        const uint8_t length = bytes[offset];
        if (length < 2 || offset + length > total) {
            break;
        }
        if (bytes[offset + 1] != usb::kDescriptorInterface || length < sizeof(usb::InterfaceDescriptor)) {
            offset += length;
            continue;
        }
        usb::InterfaceDescriptor interface = {};
        memcpy(&interface, bytes + offset, sizeof(interface));
        size_t end = offset + length;
        while (end + 2 <= total && bytes[end] >= 2 && bytes[end + 1] != usb::kDescriptorInterface) {
            end += bytes[end];
        }
        if (end > total) {
            end = total;
        }
        if (interface.alternate_setting == 0) {
            const usb::ClassDriver* driver = claim(device, interface, bytes + offset + length, end - offset - length);
            record_interface(device, interface, driver);
            if (driver == nullptr) {
                console::printf("usb: %x:%x interface %u class %x.%x.%x: no driver\n",
                    static_cast<unsigned>(device.descriptor.vendor_id),
                    static_cast<unsigned>(device.descriptor.product_id),
                    static_cast<unsigned>(interface.interface_number), static_cast<unsigned>(interface.interface_class),
                    static_cast<unsigned>(interface.interface_subclass),
                    static_cast<unsigned>(interface.interface_protocol));
            }
        }
        offset = end;
    }
}

// The root ports in `ports`: what was on them goes, what is there now is
// attached. `debounce` waits out the bouncing of a plug just pushed in
// (USB 2.0, 7.1.7.3); what is there at boot has long settled.
void scan_root_ports(uint8_t controller, uint64_t ports, bool debounce) {
    for (uint8_t port = 1; port <= usb::hc::port_count(controller) && port <= 64; ++port) {
        if ((ports & (1ull << (port - 1))) == 0) {
            continue;
        }
        // Whatever was on the port before is gone or about to be replaced.
        for (Device& device : g_devices) {
            if (device.present && device.parent == nullptr && device.controller == controller &&
                device.root_port == port) {
                usb::detach(device);
            }
        }
        if (!usb::hc::port_connected(controller, port)) {
            continue;
        }
        if (debounce) {
            usb::delay_ms(100);
        }
        const Speed speed = usb::hc::reset_port(controller, port);
        if (speed == Speed::unknown) {
            continue;
        }
        (void)usb::attach(controller, port, nullptr, 0, speed);
    }
}

} // namespace

namespace usb {

const char* speed_name(Speed speed) {
    switch (speed) {
    case Speed::low: return "low";
    case Speed::full: return "full";
    case Speed::high: return "high";
    case Speed::super: return "super";
    case Speed::super_plus: return "super+";
    default: return "?";
    }
}

const char* status_name(int status) {
    switch (status) {
    case status_ok: return "ok";
    case status_stall: return "stall";
    case status_timeout: return "timeout";
    case status_no_device: return "no device";
    default: return "error";
    }
}

void delay_ms(uint32_t milliseconds) {
    const uint64_t end = timer::monotonic_ns() + static_cast<uint64_t>(milliseconds) * 1000000u;
    while (timer::monotonic_ns() < end) {
        arch::cpu_relax();
    }
}

bool register_class_driver(const ClassDriver& driver) {
    if (g_class_driver_count >= kMaxClassDrivers) {
        return false;
    }
    g_class_drivers[g_class_driver_count++] = &driver;
    return true;
}

Device* device_at(size_t index) {
    return index < kMaxDevices && g_devices[index].present ? &g_devices[index] : nullptr;
}

size_t device_index(const Device& device) {
    return static_cast<size_t>(&device - g_devices);
}

void* driver_data(Device& device, const ClassDriver& driver) {
    for (size_t i = 0; i < 4; ++i) {
        if (device.drivers[i] == &driver) {
            return device.driver_data[i];
        }
    }
    return nullptr;
}

void set_driver_data(Device& device, const ClassDriver& driver, void* data) {
    for (size_t i = 0; i < 4; ++i) {
        if (device.drivers[i] == &driver || device.drivers[i] == nullptr) {
            device.drivers[i] = &driver;
            device.driver_data[i] = data;
            return;
        }
    }
}

int get_descriptor(Device& device, uint8_t type, uint8_t index, void* buffer, uint16_t length) {
    SetupPacket setup = {};
    setup.request_type = kRequestIn;
    setup.request = kRequestGetDescriptor;
    setup.value = static_cast<uint16_t>((type << 8) | index);
    setup.index = type == kDescriptorString ? 0x0409 : 0;
    setup.length = length;
    return hc::control(device, setup, buffer);
}

int clear_halt(Device& device, uint8_t endpoint_address) {
    SetupPacket setup = {};
    setup.request_type = kRequestToEndpoint;
    setup.request = kRequestClearFeature;
    setup.value = kFeatureEndpointHalt;
    setup.index = endpoint_address;
    return hc::control(device, setup, nullptr);
}

Device* attach(uint8_t controller, uint8_t root_port, Device* parent, uint8_t parent_port, Speed speed) {
    Device* slot = allocate_device();
    if (slot == nullptr) {
        console::write_line("usb: device table full");
        return nullptr;
    }
    Device& device = *slot;
    device.controller = controller;
    device.root_port = root_port;
    device.speed = speed;
    device.parent = parent;
    device.parent_port = parent_port;
    if (parent != nullptr) {
        const uint8_t port = parent_port > 15 ? 15 : parent_port;
        device.depth = static_cast<uint8_t>(parent->depth + 1);
        device.route = parent->route | (static_cast<uint32_t>(port) << (4 * parent->depth));
        // A low- or full-speed device behind a high-speed hub talks through
        // that hub's transaction translator.
        if (speed == Speed::low || speed == Speed::full) {
            if (parent->speed == Speed::high) {
                device.tt_slot = parent->slot;
                device.tt_port = parent_port;
            } else {
                device.tt_slot = parent->tt_slot;
                device.tt_port = parent->tt_port;
            }
        }
    }

    char path[40] = {};
    format_path(device, path, sizeof(path));
    if (!hc::enable_device(device)) {
        console::printf("usb: %s: cannot address the device\n", path);
        free_device(device);
        return nullptr;
    }
    // A full-speed device's endpoint 0 may take more than 8 bytes; the
    // first 8 bytes of the descriptor say how many.
    if (get_descriptor(device, kDescriptorDevice, 0, &device.descriptor, 8) != status_ok) {
        console::printf("usb: %s: no device descriptor\n", path);
        hc::disable_device(device);
        free_device(device);
        return nullptr;
    }
    if (speed == Speed::full && device.descriptor.max_packet_size0 != 8 &&
        (device.descriptor.max_packet_size0 == 16 || device.descriptor.max_packet_size0 == 32 ||
            device.descriptor.max_packet_size0 == 64)) {
        (void)hc::set_max_packet0(device, device.descriptor.max_packet_size0);
    }
    if (get_descriptor(device, kDescriptorDevice, 0, &device.descriptor, sizeof(device.descriptor)) != status_ok ||
        !read_configuration(device)) {
        console::printf("usb: %s: cannot read the descriptors\n", path);
        hc::disable_device(device);
        free_device(device);
        return nullptr;
    }
    usb::ConfigurationDescriptor configuration = {};
    memcpy(&configuration, device.configuration, sizeof(configuration));
    SetupPacket setup = {};
    setup.request = kRequestSetConfiguration;
    setup.value = configuration.configuration_value;
    if (hc::control(device, setup, nullptr) != status_ok) {
        console::printf("usb: %s: SET_CONFIGURATION failed\n", path);
        hc::disable_device(device);
        free_device(device);
        return nullptr;
    }

    usb::read_string(device, device.descriptor.product_index, device.product, sizeof(device.product));
    usb::read_string(device, device.descriptor.manufacturer_index, device.manufacturer, sizeof(device.manufacturer));
    console::printf("usb: %s %x:%x class %x %s-speed \"%s\"\n", path,
        static_cast<unsigned>(device.descriptor.vendor_id), static_cast<unsigned>(device.descriptor.product_id),
        static_cast<unsigned>(device.descriptor.device_class), speed_name(speed), device.product);
    device.inventory_id = inventory::allocate_id();
    offer_interfaces(device);
    inventory::changed();
    return &device;
}

void detach(Device& device) {
    if (!device.present) {
        return;
    }
    for (Device& child : g_devices) {
        if (child.present && child.parent == &device) {
            detach(child);
        }
    }
    for (const ClassDriver* driver : device.drivers) {
        if (driver != nullptr && driver->detach != nullptr) {
            driver->detach(device);
        }
    }
    char path[40] = {};
    format_path(device, path, sizeof(path));
    console::printf("usb: %s: %x:%x removed\n", path, static_cast<unsigned>(device.descriptor.vendor_id),
        static_cast<unsigned>(device.descriptor.product_id));
    hc::disable_device(device);
    free_device(device);
    inventory::changed();
}

void describe(inventory::Sink& sink) {
    if (!g_ready) {
        return;
    }
    // By depth, so a hub always comes before what hangs from it.
    for (uint8_t depth = 0; depth <= kMaxHubDepth; ++depth) {
        for (Device& device : g_devices) {
            if (!device.present || device.depth != depth || device.inventory_id == 0) {
                continue;
            }
            sxn_device_info record = {};
            record.id = device.inventory_id;
            record.parent_id = device.parent != nullptr ? device.parent->inventory_id : hc::inventory_id(device.controller);
            if (record.parent_id == 0) {
                record.parent_id = inventory::root_id();
            }
            record.bus = SXN_DEVICE_BUS_USB;
            record.device_class = device.hub ? SXN_DEVICE_CLASS_USB : SXN_DEVICE_CLASS_USB_DEVICE;
            // Addressed, described and configured by the USB core itself.
            record.state = SXN_DEVICE_STARTED;
            record.flags = SXN_DEVICE_REMOVABLE;
            record.vendor_id = device.descriptor.vendor_id;
            record.product_id = device.descriptor.product_id;
            record.class_code = device.descriptor.device_class;
            record.subclass = device.descriptor.device_subclass;
            record.protocol = device.descriptor.device_protocol;
            record.bus_number = device.controller;
            record.device_number = device.depth;
            record.function_number = device.parent != nullptr ? device.parent_port : device.root_port;
            record.usb_speed = static_cast<uint8_t>(device.speed);
            record.usb_version = device.descriptor.usb_version;
            record.device_version = device.descriptor.device_version;
            inventory::copy_text(record.name, sizeof(record.name), device.product);
            inventory::copy_text(record.manufacturer, sizeof(record.manufacturer), device.manufacturer);
            inventory::copy_text(record.driver, sizeof(record.driver), "usb");
            format_path(device, record.location, sizeof(record.location));
            inventory::emit(sink, record);

            for (uint8_t index = 0; index < device.interface_count; ++index) {
                const InterfaceRecord& interface = device.interfaces[index];
                sxn_device_info child = {};
                child.id = interface.inventory_id;
                child.parent_id = device.inventory_id;
                child.bus = SXN_DEVICE_BUS_USB_INTERFACE;
                child.device_class = inventory::classify_usb_interface(
                    interface.interface_class, interface.interface_subclass, interface.interface_protocol);
                const bool claimed = interface.driver != nullptr || interface.iud_claimed;
                child.state = claimed ? SXN_DEVICE_STARTED : SXN_DEVICE_UNBOUND;
                child.reason = claimed ? SXN_DEVICE_REASON_NONE : SXN_DEVICE_REASON_NOT_CLAIMED;
                child.flags = SXN_DEVICE_REMOVABLE | (interface.iud_claimed ? SXN_DEVICE_IUD_CONFINED : 0u);
                child.vendor_id = device.descriptor.vendor_id;
                child.product_id = device.descriptor.product_id;
                child.class_code = interface.interface_class;
                child.subclass = interface.interface_subclass;
                child.protocol = interface.interface_protocol;
                child.bus_number = device.controller;
                child.device_number = device.depth;
                child.function_number = interface.number;
                child.usb_speed = static_cast<uint8_t>(device.speed);
                if (interface.driver != nullptr) {
                    inventory::copy_text(child.driver, sizeof(child.driver), interface.driver->name);
                } else if (interface.iud_claimed) {
                    inventory::copy_text(child.driver, sizeof(child.driver), interface.iud_driver);
                }
                format_path(device, child.location, sizeof(child.location));
                inventory::emit(sink, child);
            }
        }
    }
}

void initialize() {
    if (hc::initialize() == 0) {
        return;
    }
    g_ready = true;
    register_hub_driver();
    register_hid_driver();
    register_storage_driver();
    register_rndis_driver();
    for (uint8_t controller = 0; controller < hc::controller_count(); ++controller) {
        // Every port once: what is there at boot. Its change bits go with it.
        (void)hc::take_port_changes(controller, true);
        scan_root_ports(controller, ~0ull, false);
    }
}

bool ready() {
    return g_ready;
}

void poll() {
    // A stick's read owns the controllers until it ends; its own wait drains
    // their events, and the reports it queues are turned into input then.
    if (!g_ready || storage_reading_unlocked()) {
        return;
    }
    hc::poll();
    for (size_t i = 0; i < g_class_driver_count; ++i) {
        if (g_class_drivers[i]->poll != nullptr) {
            g_class_drivers[i]->poll();
        }
    }
}

bool service() {
    if (!g_ready || storage_reading_unlocked()) {
        return false;
    }
    hc::poll();
    bool worked = false;
    for (uint8_t controller = 0; controller < hc::controller_count(); ++controller) {
        if (!hc::port_events_pending(controller)) {
            continue;
        }
        const uint64_t changes = hc::take_port_changes(controller, false);
        if (changes != 0) {
            scan_root_ports(controller, changes, true);
        }
        worked = true;
    }
    for (size_t i = 0; i < g_class_driver_count; ++i) {
        if (g_class_drivers[i]->service != nullptr && g_class_drivers[i]->service()) {
            worked = true;
        }
    }
    return worked;
}

} // namespace usb
