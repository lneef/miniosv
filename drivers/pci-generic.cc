/*
 * Copyright (C) 2013 Cloudius Systems, Ltd.
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

#include <osv/drivers_config.h>

#include <algorithm>
#include <span>

#include <osv/debug.hh>
#include <osv/pci.hh>

#include "drivers/acpi.hh"
#include "drivers/driver.hh"
#include "drivers/device.hh"
#include "drivers/pci-function.hh"
#include "drivers/pci-bridge.hh"
#include "drivers/pci-device.hh"

extern bool opt_pci_disabled;

namespace pci {

void pci_device_print(u8 bus, u8 slot, u8 func)
{
    pci_d("Config space of: %02x:%02x.%x",
        (unsigned int)bus, (unsigned int)slot, (unsigned int)func);

    for (u8 i = 0; i < 16; i++) {
        std::string row;
        for (u8 j = 0; j < 16; j++) {
            char buf[4];
            u8 val = read_pci_config_byte(bus, slot, func, i*16+j);
            snprintf(buf, sizeof(buf), "%02x ", val);
            row += buf;
        }

        pci_d(row.c_str());
    }
}

void pci_devices_print()
{
    if (opt_pci_disabled) {
        return;
    }

    u16 bus, slot, func;

    for (bus = 0; bus < 256; bus++) {
        for (slot = 0; slot < 32; slot++) {
            for (func = 0; func < 8; func++) {
                if (read_pci_config(bus, slot, func, PCI_CLASS_REVISION) == 0xffffffff)
                    continue;

                pci_device_print(bus, slot, func);

                // test for multiple functions
                if (func == 0 &&
                    !(read_pci_config_byte(bus, slot, func, PCI_HEADER_TYPE) & PCI_HEADER_MULTI_FUNC))
                        break;
            }
        }
    }
}

namespace {

constexpr u16 vendor_id_none = 0xffff;

// The highest bus of segment 0 that the MCFG table names, 0 without a table.
unsigned mcfg_last_bus()
{
    unsigned last_bus = 0;
#if CONF_drivers_acpi
    if (auto *table = reinterpret_cast<const acpi::mcfg*>(acpi::find_table(ACPI_SIG_MCFG))) {
        const std::span allocs(reinterpret_cast<const acpi::mcfg_alloc*>(table + 1),
                               (table->header.length - sizeof(*table)) / sizeof(acpi::mcfg_alloc));

        for (const auto &alloc : allocs) {
            if (alloc.pci_segment == 0)
                last_bus = std::max<unsigned>(last_bus, alloc.end_bus);
        }
    }
#endif
    return last_bus;
}

} // namespace

void pci_device_enumeration()
{
    // The firmware has numbered every bus, so the buses are scanned in order
    // instead of by following the bridges down from bus 0. That also finds
    // the other root buses, whose host bridges are ACPI namespace objects the
    // kernel cannot evaluate. The scan ends at the highest bus that the MCFG
    // table or a bridge names.
    unsigned last_bus = mcfg_last_bus();

    for (unsigned bus = 0; bus <= last_bus; bus++) {
        for (u8 slot = 0; slot < 32; slot++) {
            for (u8 func = 0; func < 8; func++) {
                if (read_pci_config_word(bus, slot, func, PCI_VENDOR_ID) == vendor_id_none) {
                    // A slot without function 0 is empty, above it the
                    // function numbers may have holes.
                    if (func == 0)
                        break;
                    continue;
                }

                function *dev;
                if (function::is_bridge(bus, slot, func)) {
                    dev = new bridge(bus, slot, func);
                    last_bus = std::max<unsigned>(last_bus,
                        read_pci_config_byte(bus, slot, func, PCI_CONFIG_SECONDARY_BUS));
                } else {
                    dev = new device(bus, slot, func);
                }

                if (dev->parse_pci_config()) {
                    device_manager::instance()->register_device(dev);
                } else {
                    pci_e("Error: couldn't parse device config space %02x:%02x.%x",
                          bus, slot, func);
                    delete dev;
                }

                // test for multiple functions
                if (func == 0 &&
                        !(read_pci_config_byte(bus, slot, func, PCI_HEADER_TYPE) & PCI_HEADER_MULTI_FUNC))
                    break;
            }
        }
    }
}

} /* namespace pci */
