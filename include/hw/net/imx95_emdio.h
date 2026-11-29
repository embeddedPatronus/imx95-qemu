/*
 * NXP i.MX95 NETC external MDIO (EMDIO) PCI function
 *
 * Copyright (c) 2026 Gaurav Sharma <gaurav.sharma0394@gmail.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_NET_IMX95_EMDIO_H
#define HW_NET_IMX95_EMDIO_H

#include "hw/pci/pci_device.h"
#include "qom/object.h"

#define TYPE_NETC_EMDIO "netc-emdio"
OBJECT_DECLARE_TYPE(NetcEmdioState, NetcEmdioClass, NETC_EMDIO)

#define TYPE_IMX95_EMDIO "imx95-emdio"

#define IMX95_EMDIO_VENDOR_ID  0x1131
#define IMX95_EMDIO_DEVICE_ID  0xee00

#define EMDIO_MAX_PHYS          32

typedef struct EmdioPhy {
    uint16_t bmcr;
    uint16_t advertise;
    uint16_t ctrl1000;
    uint16_t page;
    uint8_t addr;
    uint16_t paged[256][32];
} EmdioPhy;

/* The values differ between the SoCs, one table row each */
typedef struct NetcEmdioSoc {
    const char *name;           /* QOM type name of the SoC */
    uint32_t cfg_reset;         /* EMDIO_CFG at reset, WHOAMI differs */
} NetcEmdioSoc;

struct NetcEmdioClass {
    PCIDeviceClass parent_class;

    const NetcEmdioSoc *soc;
};

struct NetcEmdioState {
    PCIDevice parent_obj;

    MemoryRegion bar;
    uint32_t c22_phy_mask;      /* PHY addresses that answer Clause 22 */
    uint32_t c45_phy_mask;      /* port addresses that answer Clause 45 */

    uint32_t cfg;
    uint32_t ctl;
    uint32_t data;
    uint32_t addr_reg;

    EmdioPhy phy[EMDIO_MAX_PHYS];
};

#endif /* HW_NET_IMX95_EMDIO_H */
