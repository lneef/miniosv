/* This file is generated automatically. */
#ifndef OSV_DRIVERS_CONFIG_H
#define OSV_DRIVERS_CONFIG_H

#define CONF_drivers_acpi 1
#define CONF_drivers_pci 1
/* Needs a write-combining mapping, which only x64 has. */
#ifdef __x86_64__
#define CONF_drivers_ena 1
#else
#define CONF_drivers_ena 0
#endif

#endif
