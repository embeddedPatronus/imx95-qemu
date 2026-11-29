/*
 * NXP i.MX95 NETC ENETC PCI PF
 *
 * Copyright (c) 2026 Gaurav Sharma <gaurav.sharma0394@gmail.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_NET_IMX95_ENETC_H
#define HW_NET_IMX95_ENETC_H

#include "hw/pci/pci_device.h"
#include "net/net.h"
#include "qom/object.h"

#define TYPE_NETC_ENETC "netc-enetc"
OBJECT_DECLARE_TYPE(NetcEnetcState, NetcEnetcClass, NETC_ENETC)

#define TYPE_IMX95_ENETC "imx95-enetc"

#define IMX95_ENETC_VENDOR_ID      0x1131
#define IMX95_ENETC_PF_DEVICE_ID   0xe101

#define ENETC_MAX_RINGS             8       /* per direction */
#define ENETC_MAFT_ENTRIES          4
#define ENETC_SI_REGS_WORDS         0x2000
#define ENETC_PORT_REGS_WORDS       (0x6000 / 4)

enum { ENETC_TX = 0, ENETC_RX = 1 };

typedef struct ENETCRing {
    uint32_t mr;
    uint64_t bar;
    uint32_t pir;
    uint32_t cir;
    uint32_t lenr;
    uint32_t bbsr;
    uint32_t ier;
    uint32_t icr0;
    uint32_t icr1;
    bool evt;                   /* an event is latched, SITXIDR/SIRXIDR */
} ENETCRing;

typedef struct ENETCMaftEntry {
    uint8_t mac[6];
    uint16_t si_bitmap;
    bool valid;
} ENETCMaftEntry;

/* NTMP table capability registers */
enum {
    TCAP_IPFT, TCAP_RPIT, TCAP_ISCIT, TCAP_ISIT, TCAP_SGIIT, TCAP_SGCLIT,
    TCAP_TGST, ENETC_NUM_TCAPS
};

/* The values differ between the SoCs, one table row each */
typedef struct NetcEnetcSoc {
    const char *name;           /* QOM type name of the SoC */
    uint32_t num_rings;         /* TX and RX rings, up to ENETC_MAX_RINGS */
    uint32_t ip_revision;       /* IPBRR0 */
    uint32_t ipbrr1;
    uint32_t ecapr0;
    uint32_t sicapr1;
    uint32_t psipmmr_reset;     /* PSIPVMR resets to the same value */
    struct {
        uint32_t msix_vectors;  /* MSIX_MSG_CTL[TABLE_SIZE] + 1 */
        uint32_t ecapr1;
    } instance[3];              /* per ENETC of the NETC */
    uint32_t table_caps[ENETC_NUM_TCAPS];
} NetcEnetcSoc;

struct NetcEnetcClass {
    PCIDeviceClass parent_class;

    const NetcEnetcSoc *soc;
};

struct NetcEnetcState {
    PCIDevice parent_obj;

    MemoryRegion bar;           /* BAR0: registers, MSI-X table and PBA */
    MemoryRegion regs_mr;
    NICState *nic;
    NICConf conf;
    uint32_t msi_devid;         /* DeviceID of the msi-map, or all-ones */
    uint32_t instance;          /* ENETC number in the NETC, 0 to 2 */
    uint32_t num_rings;
    uint32_t msix_vectors;      /* size of the MSI-X table */

    uint32_t simr;
    uint8_t mac[6];
    bool loopback;

    uint32_t si_regs[ENETC_SI_REGS_WORDS];
    uint32_t port_regs[ENETC_PORT_REGS_WORDS];

    ENETCRing ring[2][ENETC_MAX_RINGS];
    ENETCRing cbdr;
    ENETCMaftEntry maft[ENETC_MAFT_ENTRIES];

    uint32_t msi_tx_vector[ENETC_MAX_RINGS];
    uint32_t msi_rx_vector[ENETC_MAX_RINGS];
    uint32_t msi_si_vector;
};

#endif /* HW_NET_IMX95_ENETC_H */
