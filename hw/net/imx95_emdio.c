/*
 * NXP i.MX95 NETC external MDIO (EMDIO) PCI function
 *
 * It implements the EMDIO register block and handles
 * Clause 22 and Clause 45 reads and writes, including
 * the post-increment read.
 *
 * Copyright (c) 2026 Gaurav Sharma <gaurav.sharma0394@gmail.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/pcie.h"
#include "migration/vmstate.h"
#include "hw/net/imx95_emdio.h"
#include "trace.h"

#define EMDIO_BAR_SIZE          0x20000
#define EMDIO_CFG               0x1c00
#define EMDIO_CTL               0x1c04
#define EMDIO_DATA              0x1c08
#define EMDIO_ADDR              0x1c0c
#define EMDIO_STAT              0x1c10
#define EMDIO_MDIO_CFG          0x1c40

#define CFG_BSY1                BIT(31)
#define CFG_ADDR_ERR            BIT(28)
#define CFG_WRITABLE            (BIT(29) | BIT(23) | BIT(22) | 0xfffc)
#define CFG_CMP                 BIT(30)
#define CFG_ENC45               BIT(6)
#define CFG_RD_ER               BIT(1)
#define CFG_BSY2                BIT(0)
#define CFG_WHOAMI_MASK         0x00070000

#define CTL_READ                BIT(15)
#define CTL_POST_INC            BIT(14)

/* PHY: Clause 22 registers */
#define MII_BMCR                0
#define MII_BMSR                1
#define MII_PHYSID1             2
#define MII_PHYSID2             3
#define MII_ADVERTISE           4
#define MII_LPA                 5
#define MII_CTRL1000            9
#define MII_STAT1000            10
#define MII_ESTATUS             15
#define ESTATUS_1000_FULL_HALF  0x3000
#define MII_PAGE                0x1f
#define BMCR_ANRESTART          0x0200
#define BMCR_ANENABLE           0x1000
#define BMCR_RESET              0x8000
#define BMSR_LSTATUS            0x0004
#define BMSR_ANEGCAPABLE        0x0008
#define BMSR_ANEGCOMPLETE       0x0020
#define BMSR_RESET_VALUE        0x7949
#define LPA_ALL                 0xc1e1  /* partner: 10/100 FD/HD, pause, ACK */
#define STAT1000_LP_FULL        0x0800
#define STAT1000_LP_HALF        0x0400
#define PHYID1_RTL              0x001c
#define PHYID2_RTL8211F         0xc916

/* Paged vendor status: page 0xa43, register 0x12 */
#define PHYSR_PAGE              0xa43
#define PHYSR_REG               0x12
#define PHYSR_FULL_1000         0x0028  /* duplex bit 3, speed 1000 */

/* Clause 45 */
#define MDIO_MMD_VEND2          31
#define MDIO_DEVID1             2
#define MDIO_DEVID2             3

/* EMDIO_CFG reset, WHOAMI bits 18-16 */
static const NetcEmdioSoc emdio_socs[] = {
    { .name = TYPE_IMX95_EMDIO, .cfg_reset = 0x00031448 },
};

static const NetcEmdioSoc *emdio_soc(NetcEmdioState *s)
{
    return NETC_EMDIO_GET_CLASS(s)->soc;
}

static void emdio_phy_reset(EmdioPhy *p, unsigned addr)
{
    memset(p, 0, sizeof(*p));
    p->bmcr = BMCR_ANENABLE;
    p->advertise = 0x01e1;
    p->ctrl1000 = 0x0200;
    p->addr = addr;
}

static EmdioPhy *emdio_find_phy(NetcEmdioState *s, unsigned addr, bool c45)
{
    uint32_t mask = c45 ? s->c45_phy_mask : s->c22_phy_mask;

    if (addr >= EMDIO_MAX_PHYS || !(mask & BIT(addr))) {
        return NULL;
    }
    return &s->phy[addr];
}

/* check if the link is up */
static bool emdio_phy_link(EmdioPhy *p)
{
    return !(p->bmcr & 0x0800);     /* not power down */
}

static uint16_t emdio_c22_read(EmdioPhy *p, unsigned reg)
{
    switch (reg) {
    case MII_BMCR:
        return p->bmcr;
    case MII_BMSR:
        return emdio_phy_link(p) ?
               (BMSR_RESET_VALUE | BMSR_LSTATUS | BMSR_ANEGCOMPLETE) :
               (BMSR_RESET_VALUE & ~BMSR_LSTATUS);
    case MII_PHYSID1:
        return PHYID1_RTL;
    case MII_PHYSID2:
        return PHYID2_RTL8211F;
    case MII_ADVERTISE:
        return p->advertise;
    case MII_LPA:
        return LPA_ALL;
    case MII_CTRL1000:
        return p->ctrl1000;
    case MII_STAT1000:
        return STAT1000_LP_FULL | STAT1000_LP_HALF;
    case MII_ESTATUS:
        return ESTATUS_1000_FULL_HALF;
    case MII_PAGE:
        return p->page;
    default:
        break;
    }
    if (p->page == PHYSR_PAGE && reg == PHYSR_REG) {
        return PHYSR_FULL_1000;
    }
    return p->paged[p->page & 0xff][reg & 0x1f];
}

static void emdio_c22_write(EmdioPhy *p, unsigned reg, uint16_t val)
{
    switch (reg) {
    case MII_BMCR:
        if (val & BMCR_RESET) {
            unsigned a = p->addr;

            emdio_phy_reset(p, a);
            return;
        }
        p->bmcr = val & ~BMCR_ANRESTART;
        return;
    case MII_ADVERTISE:
        p->advertise = val;
        return;
    case MII_CTRL1000:
        p->ctrl1000 = val;
        return;
    case MII_PAGE:
        p->page = val;
        return;
    default:
        break;
    }
    p->paged[p->page & 0xff][reg & 0x1f] = val;
}

static uint16_t emdio_c45_read(EmdioPhy *p, unsigned dev, unsigned reg)
{
    if (dev == MDIO_MMD_VEND2 && reg == 0xa434) {
        return PHYSR_FULL_1000;
    }
    if (reg == MDIO_DEVID1) {
        return PHYID1_RTL;
    }
    if (reg == MDIO_DEVID2) {
        return PHYID2_RTL8211F;
    }
    return 0;
}

static void emdio_transaction(NetcEmdioState *s, bool read)
{
    unsigned port = (s->ctl >> 5) & 0x1f;
    unsigned dev = s->ctl & 0x1f;
    bool c45 = s->cfg & CFG_ENC45;
    EmdioPhy *p = emdio_find_phy(s, port, c45);

    trace_imx95_emdio_xfer(c45, read, port, dev, s->addr_reg, s->data);
    if (read) {
        if (!p) {
            s->cfg |= CFG_RD_ER;
            s->data = 0xffff;
        } else {
            s->cfg &= ~CFG_RD_ER;
            s->data = c45 ? emdio_c45_read(p, dev, s->addr_reg) :
                            emdio_c22_read(p, dev);
        }
    } else if (p && !c45) {
        emdio_c22_write(p, dev, s->data);
    }
    s->cfg |= CFG_CMP;
}

static uint64_t emdio_read(void *opaque, hwaddr addr, unsigned size)
{
    NetcEmdioState *s = opaque;
    uint32_t v = 0;

    switch (addr & ~3ULL) {
    case EMDIO_CFG:
        v = s->cfg;
        break;
    case EMDIO_CTL:
        v = s->ctl & ~(CTL_READ | CTL_POST_INC);
        break;
    case EMDIO_DATA:
        v = s->data;
        break;
    case EMDIO_ADDR:
        v = s->addr_reg;
        break;
    case EMDIO_STAT:
    case EMDIO_MDIO_CFG:
        v = addr == EMDIO_MDIO_CFG ? 0x10 : 0;
        break;
    default:
        break;
    }
    return extract64(v, (addr & 3) * 8, size * 8);
}

static void emdio_write(void *opaque, hwaddr addr, uint64_t val,
                        unsigned size)
{
    NetcEmdioState *s = opaque;
    hwaddr word = addr & ~3ULL;
    uint32_t v = val;

    if (size < 4) {
        v = deposit32(emdio_read(s, word, 4), (addr & 3) * 8, size * 8, val);
    }
    switch (word) {
    case EMDIO_CFG: {
        /* CMP and ADDR_ERR are write-1-to-clear */
        uint32_t sticky = s->cfg & (CFG_CMP | CFG_ADDR_ERR | CFG_RD_ER);

        sticky &= ~(v & (CFG_CMP | CFG_ADDR_ERR));
        s->cfg = sticky | (v & CFG_WRITABLE) |
                 (emdio_soc(s)->cfg_reset & CFG_WHOAMI_MASK);
        break;
    }
    case EMDIO_CTL:
        s->ctl = v & ~(CTL_READ | CTL_POST_INC | BIT(31));
        if (v & CTL_READ) {
            emdio_transaction(s, true);
        } else if (v & CTL_POST_INC) {
            emdio_transaction(s, true);
            s->addr_reg = (s->addr_reg + 1) & 0xffff;
        }
        break;
    case EMDIO_DATA:
        s->data = v & 0xffff;
        emdio_transaction(s, false);
        break;
    case EMDIO_ADDR:
        s->addr_reg = v & 0xffff;
        break;
    default:
        break;
    }
}

static const MemoryRegionOps emdio_ops = {
    .read = emdio_read,
    .write = emdio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void emdio_reset(DeviceState *dev)
{
    NetcEmdioState *s = NETC_EMDIO(dev);

    s->cfg = emdio_soc(s)->cfg_reset;
    s->ctl = 0;
    s->data = 0;
    s->addr_reg = 0;
    for (unsigned i = 0; i < EMDIO_MAX_PHYS; i++) {
        emdio_phy_reset(&s->phy[i], i);
    }
}

static void emdio_realize(PCIDevice *pci_dev, Error **errp)
{
    NetcEmdioState *s = NETC_EMDIO(pci_dev);
    int ret;

    memory_region_init_io(&s->bar, OBJECT(s), &emdio_ops, s,
                          "imx95.emdio-bar0", EMDIO_BAR_SIZE);
    pci_register_bar(pci_dev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_TYPE_32, &s->bar);
    pci_dev->config[PCI_CLASS_PROG] = 0x01;
    ret = pcie_endpoint_cap_init(pci_dev, 0x40);
    if (ret < 0) {
        error_setg(errp, "imx95-emdio: cannot add the PCIe capability");
    }
}

static const Property emdio_properties[] = {
    DEFINE_PROP_UINT32("c22-phy-mask", NetcEmdioState, c22_phy_mask, 0),
    DEFINE_PROP_UINT32("c45-phy-mask", NetcEmdioState, c45_phy_mask, 0),
};

static const VMStateDescription vmstate_emdio_phy = {
    .name = "imx95-emdio-phy",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16(bmcr, EmdioPhy),
        VMSTATE_UINT16(advertise, EmdioPhy),
        VMSTATE_UINT16(ctrl1000, EmdioPhy),
        VMSTATE_UINT16(page, EmdioPhy),
        VMSTATE_UINT8(addr, EmdioPhy),
        VMSTATE_UINT16_2DARRAY(paged, EmdioPhy, 256, 32),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_emdio = {
    .name = TYPE_NETC_EMDIO,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, NetcEmdioState),
        VMSTATE_UINT32(cfg, NetcEmdioState),
        VMSTATE_UINT32(ctl, NetcEmdioState),
        VMSTATE_UINT32(data, NetcEmdioState),
        VMSTATE_UINT32(addr_reg, NetcEmdioState),
        VMSTATE_STRUCT_ARRAY(phy, NetcEmdioState, EMDIO_MAX_PHYS, 1,
                             vmstate_emdio_phy, EmdioPhy),
        VMSTATE_END_OF_LIST()
    },
};

static void emdio_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(oc);

    k->realize = emdio_realize;
    k->vendor_id = IMX95_EMDIO_VENDOR_ID;
    k->device_id = IMX95_EMDIO_DEVICE_ID;
    k->subsystem_vendor_id = IMX95_EMDIO_VENDOR_ID;
    k->subsystem_id = IMX95_EMDIO_DEVICE_ID;
    k->revision = 0x04;
    k->class_id = PCI_CLASS_SYSTEM_OTHER;
    dc->desc = "NXP NETC external MDIO";
    dc->vmsd = &vmstate_emdio;
    device_class_set_props(dc, emdio_properties);
    device_class_set_legacy_reset(dc, emdio_reset);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static void emdio_soc_class_init(ObjectClass *oc, const void *data)
{
    NETC_EMDIO_CLASS(oc)->soc = data;
}

static const TypeInfo emdio_base_info = {
    .name = TYPE_NETC_EMDIO,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(NetcEmdioState),
    .class_size = sizeof(NetcEmdioClass),
    .class_init = emdio_class_init,
    .abstract = true,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_PCIE_DEVICE },
        { }
    },
};

static void emdio_register_types(void)
{
    type_register_static(&emdio_base_info);
    for (unsigned i = 0; i < ARRAY_SIZE(emdio_socs); i++) {
        const TypeInfo ti = {
            .name = emdio_socs[i].name,
            .parent = TYPE_NETC_EMDIO,
            .class_init = emdio_soc_class_init,
            .class_data = &emdio_socs[i],
        };

        type_register_static(&ti);
    }
}

type_init(emdio_register_types)
