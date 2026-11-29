/*
 * NXP i.MX95 NETC ENETC PCI PF
 *
 * It implements the ENETC's register block through BAR0.
 * That covers the station interface and BD rings, the port
 * and global registers, and the MSI-X table.
 *
 * Copyright (c) 2026 Gaurav Sharma <gaurav.sharma0394@gmail.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "hw/pci/msi.h"
#include "hw/pci/msix.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/pcie.h"
#include "migration/vmstate.h"
#include "net/checksum.h"
#include "net/eth.h"
#include "net/net.h"
#include "hw/net/imx95_enetc.h"
#include "trace.h"

/* BAR0 layout */
#define ENETC_SI_END            0x8000
#define ENETC_BDR_BASE          0x8000
#define ENETC_BDR_END           0x9000
#define ENETC_PORT_BASE         0x10000
#define ENETC_GLOBAL_BASE       0x20000
#define ENETC_REGS_SIZE         0x30000
#define ENETC_MSIX_TABLE        0x30000
#define ENETC_MSIX_PBA          0x38000
#define ENETC_BAR_SIZE          0x40000

/* Station interface registers */
#define SIMR                    0x000
#define SIMR_EN                 BIT(31)
#define SISR                    0x004
#define SIPCAPR0                0x020
#define SIPMAR0                 0x080
#define SIPMAR1                 0x084
#define SICBDRMR                0x800
#define SICBDRMR_EN             BIT(31)
#define SICBDRBAR0              0x810
#define SICBDRBAR1              0x814
#define SICBDRPIR               0x818
#define SICBDRCIR               0x81c
#define SICBDRLENR              0x820
#define SICAPR0                 0x900
#define SICAPR1                 0x904
#define SITXIDR                 0xa18
#define SIRXIDR                 0xa28
#define SIMSIVR                 0xa30
#define SIMSITRV(n)             (0xb00 + (n) * 4)
#define SIMSIRRV(n)             (0xb80 + (n) * 4)

/* BD ring registers, relative to the ring */
#define BDR_MR                  0x00
#define BDR_MR_EN               BIT(31)
#define BDR_SR                  0x04
#define RBBSR                   0x08
#define RBCIR                   0x0c
#define BDR_BAR0                0x10
#define BDR_BAR1                0x14
#define BDR_PIR                 0x18
#define TBCIR                   0x1c
#define BDR_LENR                0x20
#define BDR_IER                 0xa0
#define BDR_IER_EVT             BIT(0)
#define BDR_ICR0                0xa8
#define BDR_ICR1                0xac

/* Port registers, relative to 0x10000 */
#define ECAPR0                  0x0000
#define ECAPR1                  0x0004
#define ECAPR2                  0x0008
#define PMR                     0x0010
#define PSIPMMR                 0x0200
#define PSIPMMR_UP              BIT(0)
#define PSIPMMR_MP              BIT(16)
#define PSIPVMR                 0x0204
#define PSIMAFCAPR              0x0280
#define IPFTCAPR                0x1644
#define RPITCAPR                0x1814
#define ISCITCAPR                0x1824
#define ISITCAPR                0x1834
#define SGIITCAPR               0x1864
#define SGCLITCAPR              0x1874
#define TGSTCAPR                0x18d4
#define PSIPMAR0_SI0            0x2000
#define PSIPMAR1_SI0            0x2004
#define PSICFGR0_SI0            0x2010
#define PSIUMHFR0_SI0           0x2050
#define PSIUMHFR1_SI0           0x2054
#define PSIMMHFR0_SI0           0x2058
#define PSIMMHFR1_SI0           0x205c
#define PCAPR                   0x4000
#define PMCAPR                  0x4004
#define PMAR0                   0x4020
#define PMAR1                   0x4024
#define POR                     0x4100
#define POR_TXDIS               BIT(0)
#define POR_RXDIS               BIT(1)
#define PSR                     0x4104
#define PM_CMD_CFG              0x5008
#define PM_MAXFRM               0x5014
#define PM_IF_STATUS            0x5304
#define PM_CMD_CFG_TX_EN        BIT(0)
#define PM_CMD_CFG_RX_EN        BIT(1)
#define PM_CMD_CFG_LOOP_EN      BIT(10)
#define PM_CMD_CFG_LPBK_MODE    0x1800
#define PM_CMD_CFG_LPBK_MAC     0x0800
#define PM_IEVENT               0x5040
#define PM_IEVENT_TX_EMPTY      BIT(5)
#define PM_IEVENT_RX_EMPTY      BIT(6)

/* Global registers, relative to 0x20000 */
#define IPBRR0                  0x0bf8
#define IPBRR1                  0x0bfc

#define TXBD_FLAGS_L4CS         BIT(0)
#define TXBD_FLAGS_EX           BIT(6)
#define TXBD_FLAGS_F            BIT(7)
#define TXBD_E_FLAGS_VLAN_INS   BIT(0)
#define TXBD_L4T_UDP            1
#define TXBD_L4T_TCP            2

#define RXBD_LSTATUS_R          BIT(30)
#define RXBD_LSTATUS_F          BIT(31)

#define CBD_SIZE                32
#define NTMP_CMD_DELETE         BIT(0)
#define NTMP_CMD_ADD            BIT(3)
#define NTMP_MAFT_ID            1
#define NTMP_RESP_RR            BIT(15)

#define ENETC_MAX_FRAME         9600
#define ENETC_RX_BUF_DEFAULT    2048

/* the three ENETCs differ in the MSI-X size */
static const NetcEnetcSoc enetc_socs[] = {
    {
        .name = TYPE_IMX95_ENETC,
        .num_rings = 8,
        .ip_revision = 0x0401,          /* ENETC 4.1 */
        .ipbrr1 = 0x00000100,
        .ecapr0 = 0x00002720,
        .sicapr1 = 0x00060000,
        .psipmmr_reset = 0x00070007,
        .instance = {
            { 24, 0x02019070 },
            { 24, 0x02019070 },
            { 27, 0x0201c070 },
        },
        .table_caps = {
            0x0ed10018, 0x00100004, 0x00100010, 0x00100010, 0x00100004,
            0x00100018, 0x00010040,
        },
    },
};

static const NetcEnetcSoc *enetc_soc(NetcEnetcState *s)
{
    return NETC_ENETC_GET_CLASS(s)->soc;
}

/* Size of the NTMP tables, read by the driver at probe */
static uint32_t enetc_table_cap(NetcEnetcState *s, uint32_t off)
{
    static const uint32_t regs[ENETC_NUM_TCAPS] = {
        IPFTCAPR, RPITCAPR, ISCITCAPR, ISITCAPR, SGIITCAPR, SGCLITCAPR,
        TGSTCAPR,
    };

    for (unsigned i = 0; i < ENETC_NUM_TCAPS; i++) {
        if (regs[i] == off) {
            return enetc_soc(s)->table_caps[i];
        }
    }
    return 0;
}

static uint32_t enetc_port_reg(NetcEnetcState *s, uint32_t off)
{
    return s->port_regs[off / 4];
}

static unsigned enetc_mac_hash_idx(const uint8_t *addr)
{
    uint64_t fold = 0;
    unsigned res = 0;

    for (unsigned i = 0; i < ETH_ALEN; i++) {
        fold |= (uint64_t)addr[i] << (8 * i);
    }
    for (unsigned i = 0; i < 6; i++) {
        uint64_t mask = 0;

        for (unsigned j = 0; j < 8; j++) {
            mask |= BIT_ULL(j * 6);
        }
        res |= (ctpop64(fold & (mask << i)) & 1) << i;
    }
    return res;
}

static void enetc_notify(NetcEnetcState *s, unsigned vector)
{
    PCIDevice *pdev = PCI_DEVICE(s);
    MemTxAttrs attrs = {};
    MSIMessage msg;

    if (vector >= s->msix_vectors || !msix_enabled(pdev) ||
        !pdev->msix_entry_used[vector]) {
        return;
    }
    if (msix_is_masked(pdev, vector)) {
        msix_set_pending(pdev, vector);
        return;
    }
    msg = msix_get_message(pdev, vector);
    if (s->msi_devid == 0xffffffff) {
        msi_send_message(pdev, msg);
        return;
    }
    attrs.requester_id = s->msi_devid;
    address_space_stl_le(&pdev->bus_master_as, msg.address, msg.data, attrs,
                         NULL);
}

/* A ring event is latched and sent while the ring interrupt is enabled */
static void enetc_ring_event(NetcEnetcState *s, ENETCRing *r,
                             unsigned vector)
{
    r->evt = true;
    if (r->ier & BDR_IER_EVT) {
        enetc_notify(s, vector);
    }
}


static void enetc_cbdr_process(NetcEnetcState *s)
{
    ENETCRing *c = &s->cbdr;
    PCIDevice *pdev = PCI_DEVICE(s);
    uint32_t len = c->lenr & ~7U;

    if (!(c->mr & SICBDRMR_EN) || !len) {
        return;
    }
    while (c->cir != c->pir) {
        uint8_t cbd[CBD_SIZE];
        hwaddr cbd_addr = c->bar + (hwaddr)c->cir * CBD_SIZE;
        uint16_t err = 0;

        if (pci_dma_read(pdev, cbd_addr, cbd, CBD_SIZE) != MEMTX_OK) {
            break;
        }
        if (cbd[14] == NTMP_MAFT_ID) {
            /* Request data: common request (4 bytes), entry ID (4) */
            uint32_t req_len = ldl_le_p(cbd + 8) >> 20;
            uint8_t req[20] = {};

            if (pci_dma_read(pdev, ldq_le_p(cbd), req,
                             MIN(req_len, sizeof(req))) != MEMTX_OK) {
                err = 1;
            } else {
                uint32_t eid = ldl_le_p(req + 4);

                if (eid >= ENETC_MAFT_ENTRIES) {
                    err = 2;
                } else if (cbd[12] & NTMP_CMD_ADD) {
                    memcpy(s->maft[eid].mac, req + 8, ETH_ALEN);
                    s->maft[eid].si_bitmap = lduw_le_p(req + 16);
                    s->maft[eid].valid = true;
                } else if (cbd[12] & NTMP_CMD_DELETE) {
                    s->maft[eid].valid = false;
                }
            }
        }
        trace_imx95_enetc_cbdr(cbd[14], cbd[12], err);
        /* writeback of the response header: matched count, status */
        stw_le_p(cbd + 28, err ? 0 : 1);
        stw_le_p(cbd + 30, NTMP_RESP_RR | err);
        pci_dma_write(pdev, cbd_addr, cbd, CBD_SIZE);
        c->cir = (c->cir + 1) % len;
    }
}


static bool enetc_rx_accept(NetcEnetcState *s, const uint8_t *dst)
{
    uint32_t pmmr = enetc_port_reg(s, PSIPMMR);
    unsigned idx;

    if (is_broadcast_ether_addr(dst)) {
        return true;
    }
    idx = enetc_mac_hash_idx(dst);
    if (is_multicast_ether_addr(dst)) {
        uint64_t mh = ((uint64_t)enetc_port_reg(s, PSIMMHFR1_SI0) << 32) |
                      enetc_port_reg(s, PSIMMHFR0_SI0);

        return (pmmr & PSIPMMR_MP) || (mh & BIT_ULL(idx));
    } else {
        uint64_t uh = ((uint64_t)enetc_port_reg(s, PSIUMHFR1_SI0) << 32) |
                      enetc_port_reg(s, PSIUMHFR0_SI0);

        if ((pmmr & PSIPMMR_UP) || !memcmp(dst, s->mac, ETH_ALEN)) {
            return true;
        }
        for (unsigned i = 0; i < ENETC_MAFT_ENTRIES; i++) {
            if (s->maft[i].valid && !memcmp(dst, s->maft[i].mac, ETH_ALEN)) {
                return true;
            }
        }
        return uh & BIT_ULL(idx);
    }
}

static uint32_t enetc_rx_avail(ENETCRing *r)
{
    uint32_t len = r->lenr & ~7U;

    return len ? (r->cir + len - r->pir) % len : 0;
}

static bool enetc_can_receive(NetClientState *nc)
{
    NetcEnetcState *s = qemu_get_nic_opaque(nc);
    ENETCRing *r = &s->ring[ENETC_RX][0];

    return (s->simr & SIMR_EN) && (r->mr & BDR_MR_EN) &&
           (enetc_port_reg(s, PM_CMD_CFG) & PM_CMD_CFG_RX_EN) &&
           !(enetc_port_reg(s, POR) & POR_RXDIS) && enetc_rx_avail(r) > 0;
}

static ssize_t enetc_receive(NetClientState *nc, const uint8_t *buf,
                             size_t size)
{
    NetcEnetcState *s = qemu_get_nic_opaque(nc);
    PCIDevice *pdev = PCI_DEVICE(s);
    ENETCRing *r = &s->ring[ENETC_RX][0];
    uint32_t len = r->lenr & ~7U;
    uint32_t bufsz = r->bbsr ? r->bbsr : ENETC_RX_BUF_DEFAULT;
    size_t off = 0;
    unsigned nbd;
    uint16_t csum;

    if (!enetc_can_receive(nc) || size < ETH_HLEN || size > ENETC_MAX_FRAME) {
        return size;
    }
    if (!enetc_rx_accept(s, buf)) {
        return size;
    }
    nbd = DIV_ROUND_UP(size, bufsz);
    if (nbd > enetc_rx_avail(r)) {
        return size;            /* out of buffers: dropped */
    }

    csum = net_raw_checksum((uint8_t *)buf + ETH_HLEN, size - ETH_HLEN);
    while (off < size) {
        uint8_t bd[16];
        hwaddr bd_addr = r->bar + (hwaddr)r->pir * 16;
        size_t chunk = MIN(size - off, bufsz);
        bool last = off + chunk >= size;

        if (pci_dma_read(pdev, bd_addr, bd, 16) != MEMTX_OK) {
            return size;
        }
        pci_dma_write(pdev, ldq_le_p(bd), buf + off, chunk);
        memset(bd, 0, sizeof(bd));
        stw_le_p(bd, csum);
        stw_le_p(bd + 8, chunk);
        stl_le_p(bd + 12, RXBD_LSTATUS_R | (last ? RXBD_LSTATUS_F : 0));
        pci_dma_write(pdev, bd_addr, bd, 16);
        r->pir = (r->pir + 1) % len;
        off += chunk;
    }
    trace_imx95_enetc_rx(size, nbd);
    enetc_ring_event(s, r, s->msi_rx_vector[0]);
    return size;
}


/* The L4 checksum, pseudo header included, written into the frame */
static void enetc_l4_csum(uint8_t *f, size_t flen, unsigned l3_start,
                          unsigned l3_hlen, bool ipv6, unsigned l4t)
{
    uint8_t *ip = f + l3_start;
    unsigned l4_off = l3_start + l3_hlen;
    unsigned proto = l4t == TXBD_L4T_TCP ? 6 : 17;
    unsigned csum_off = l4t == TXBD_L4T_TCP ? 16 : 6;
    uint32_t sum;
    size_t l4_len;
    uint16_t c;

    if (l4t != TXBD_L4T_TCP && l4t != TXBD_L4T_UDP) {
        return;
    }
    if (l4_off + csum_off + 2 > flen) {
        return;
    }
    l4_len = flen - l4_off;
    if (!ipv6) {
        size_t tot = lduw_be_p(ip + 2);

        if (l3_hlen < 20 || tot < l3_hlen) {
            return;
        }
        l4_len = MIN(l4_len, tot - l3_hlen);
        sum = net_checksum_add(8, ip + 12);
    } else {
        size_t pl = lduw_be_p(ip + 4);

        if (l3_hlen < 40) {
            return;
        }
        l4_len = MIN(l4_len, pl + 40 - l3_hlen);
        sum = net_checksum_add(32, ip + 8);
    }
    sum += proto + l4_len;
    stw_be_p(f + l4_off + csum_off, 0);
    sum += net_checksum_add(l4_len, f + l4_off);
    c = net_checksum_finish(sum);
    if (l4t == TXBD_L4T_UDP && c == 0) {
        c = 0xffff;
    }
    stw_be_p(f + l4_off + csum_off, c);
}

static void enetc_tx_run(NetcEnetcState *s, unsigned n)
{
    ENETCRing *r = &s->ring[ENETC_TX][n];
    PCIDevice *pdev = PCI_DEVICE(s);
    uint32_t len = r->lenr & ~7U;
    uint8_t *frame;
    size_t flen = 0;
    bool vlan = false, csum = false, ipv6 = false, sent = false;
    uint16_t vid = 0;
    unsigned l3s = 0, l3h = 0, l4t = 0;

    if (!(r->mr & BDR_MR_EN) || !len || !(s->simr & SIMR_EN)) {
        return;
    }
    frame = g_malloc(ENETC_MAX_FRAME + 4);
    while (r->cir != r->pir) {
        uint8_t bd[16];
        hwaddr a = r->bar + (hwaddr)r->cir * 16;
        uint32_t avail = (r->pir + len - r->cir) % len;
        uint8_t flags;
        uint16_t blen;
        bool last;

        if (pci_dma_read(pdev, a, bd, 16) != MEMTX_OK) {
            break;
        }
        flags = bd[15];
        if ((flags & TXBD_FLAGS_EX) && avail < 2) {
            break;
        }
        blen = lduw_le_p(bd + 8);
        if (flen + blen > ENETC_MAX_FRAME) {
            flen = 0;               /* oversized: dropped */
            blen = 0;
        }
        if (blen) {
            pci_dma_read(pdev, ldq_le_p(bd), frame + flen, blen);
        }
        if (flen == 0 && (flags & TXBD_FLAGS_L4CS)) {
            csum = true;
            l3s = bd[12] & 0x7f;
            l3h = (bd[13] & 0x7f) * 4;
            ipv6 = bd[13] & 0x80;
            l4t = bd[14] >> 5;
        }
        flen += blen;
        last = flags & TXBD_FLAGS_F;
        r->cir = (r->cir + 1) % len;

        if (flags & TXBD_FLAGS_EX) {
            uint8_t ext[16];
            hwaddr ea = r->bar + (hwaddr)r->cir * 16;

            if (pci_dma_read(pdev, ea, ext, 16) == MEMTX_OK) {
                if (ext[14] & TXBD_E_FLAGS_VLAN_INS) {
                    vlan = true;
                    vid = lduw_le_p(ext + 6);
                }
                last |= ext[15] & TXBD_FLAGS_F;
            }
            r->cir = (r->cir + 1) % len;
        }
        if (!last) {
            continue;
        }

        if (flen >= ETH_HLEN) {
            if (csum) {
                enetc_l4_csum(frame, flen, l3s, l3h, ipv6, l4t);
            }
            if (vlan) {
                memmove(frame + 16, frame + 12, flen - 12);
                stw_be_p(frame + 12, ETH_P_VLAN);
                stw_be_p(frame + 14, vid);
                flen += 4;
            }
            if ((enetc_port_reg(s, PM_CMD_CFG) & PM_CMD_CFG_TX_EN) &&
                !(enetc_port_reg(s, POR) & POR_TXDIS)) {
                if (s->loopback) {
                    enetc_receive(qemu_get_queue(s->nic), frame, flen);
                } else {
                    qemu_send_packet(qemu_get_queue(s->nic), frame, flen);
                }
            }
            trace_imx95_enetc_tx(flen);
        }
        flen = 0;
        vlan = csum = ipv6 = false;
        sent = true;
    }
    g_free(frame);
    if (sent) {
        enetc_ring_event(s, r, s->msi_tx_vector[n]);
    }
}

static uint32_t enetc_bdr_read(NetcEnetcState *s, unsigned type,
                               unsigned n, uint32_t off)
{
    ENETCRing *r = &s->ring[type][n];

    switch (off) {
    case BDR_MR:
        return r->mr;
    case RBBSR:
        return type == ENETC_RX ? r->bbsr : 0;
    case RBCIR:
        return type == ENETC_RX ? r->cir : 0;
    case BDR_BAR0:
        return extract64(r->bar, 0, 32);
    case BDR_BAR1:
        return extract64(r->bar, 32, 32);
    case BDR_PIR:
        return r->pir;
    case TBCIR:
        return type == ENETC_TX ? r->cir : 0;
    case BDR_LENR:
        return r->lenr;
    case BDR_IER:
        return r->ier;
    case BDR_ICR0:
        return r->icr0;
    case BDR_ICR1:
        return r->icr1;
    default:
        return 0;
    }
}

static void enetc_bdr_write(NetcEnetcState *s, unsigned type, unsigned n,
                            uint32_t off, uint32_t val)
{
    ENETCRing *r = &s->ring[type][n];

    switch (off) {
    case BDR_MR:
        r->mr = val;
        if (type == ENETC_RX) {
            qemu_flush_queued_packets(qemu_get_queue(s->nic));
        }
        break;
    case RBBSR:
        if (type == ENETC_RX) {
            r->bbsr = val;
        }
        break;
    case RBCIR:
        if (type == ENETC_RX) {
            r->cir = val & 0xffff;
            qemu_flush_queued_packets(qemu_get_queue(s->nic));
        }
        break;
    case BDR_BAR0:
        r->bar = deposit64(r->bar, 0, 32, val);
        break;
    case BDR_BAR1:
        r->bar = deposit64(r->bar, 32, 32, val);
        break;
    case BDR_PIR:
        r->pir = val & 0xffff;
        if (type == ENETC_TX) {
            enetc_tx_run(s, n);
        }
        break;
    case TBCIR:
        if (type == ENETC_TX) {
            r->cir = val & 0xffff;
        }
        break;
    case BDR_LENR:
        r->lenr = val;
        break;
    case BDR_IER:
        r->ier = val;
        if (r->evt && (val & BDR_IER_EVT)) {
            enetc_notify(s, type == ENETC_RX ? s->msi_rx_vector[n] :
                                               s->msi_tx_vector[n]);
        }
        break;
    case BDR_ICR0:
        r->icr0 = val;
        break;
    case BDR_ICR1:
        r->icr1 = val;
        break;
    default:
        break;
    }
}

static uint32_t enetc_psi_rings(NetcEnetcState *s, bool rx)
{
    uint32_t v = enetc_port_reg(s, PSICFGR0_SI0);
    uint32_t n = rx ? (v >> 16) & 0xff : v & 0xff;

    return n ? MIN(n, s->num_rings) : s->num_rings;
}

static uint32_t enetc_si_read(NetcEnetcState *s, uint32_t off)
{
    switch (off) {
    case SIMR:
        return s->simr;
    case SISR:
        return 0x1e;
    case SIPCAPR0:
        return 0;           /* no RSS, RFS, LSO or RSC */
    case SIPMAR0:
        return ldl_le_p(s->mac);
    case SIPMAR1:
        return lduw_le_p(s->mac + 4);
    case SICBDRMR:
        return s->cbdr.mr;
    case SICBDRBAR0:
        return extract64(s->cbdr.bar, 0, 32);
    case SICBDRBAR1:
        return extract64(s->cbdr.bar, 32, 32);
    case SICBDRPIR:
        return s->cbdr.pir;
    case SICBDRCIR:
        return s->cbdr.cir;
    case SICBDRLENR:
        return s->cbdr.lenr;
    case SICAPR0:
        return 0x10000000 | (enetc_psi_rings(s, true) << 16) |
               enetc_psi_rings(s, false);
    case SICAPR1:
        return enetc_soc(s)->sicapr1;
    case SIMSIVR:
        return s->msi_si_vector;
    case SITXIDR: {
        uint32_t v = 0;

        for (unsigned i = 0; i < s->num_rings; i++) {
            if (s->ring[ENETC_TX][i].evt) {
                v |= BIT(i) | BIT(16 + i);
            }
        }
        return v;
    }
    case SIRXIDR: {
        uint32_t v = 0;

        for (unsigned i = 0; i < s->num_rings; i++) {
            if (s->ring[ENETC_RX][i].evt) {
                v |= BIT(i);
            }
        }
        return v;
    }
    default:
        break;
    }
    if (off >= SIMSITRV(0) && off < SIMSITRV(s->num_rings)) {
        return s->msi_tx_vector[(off - SIMSITRV(0)) / 4];
    }
    if (off >= SIMSIRRV(0) && off < SIMSIRRV(s->num_rings)) {
        return s->msi_rx_vector[(off - SIMSIRRV(0)) / 4];
    }
    return s->si_regs[off / 4];
}

static void enetc_si_write(NetcEnetcState *s, uint32_t off, uint32_t val)
{
    switch (off) {
    case SIMR:
        s->simr = val;
        qemu_flush_queued_packets(qemu_get_queue(s->nic));
        return;
    case SICBDRMR:
        s->cbdr.mr = val;
        return;
    case SICBDRBAR0:
        s->cbdr.bar = deposit64(s->cbdr.bar, 0, 32, val);
        return;
    case SICBDRBAR1:
        s->cbdr.bar = deposit64(s->cbdr.bar, 32, 32, val);
        return;
    case SICBDRPIR:
        s->cbdr.pir = val & 0xffff;
        enetc_cbdr_process(s);
        return;
    case SICBDRCIR:
        s->cbdr.cir = val & 0xffff;
        return;
    case SICBDRLENR:
        s->cbdr.lenr = val;
        return;
    case SIMSIVR:
        s->msi_si_vector = val;
        return;
    case SITXIDR:
        for (unsigned i = 0; i < s->num_rings; i++) {
            if (val & (BIT(i) | BIT(16 + i))) {
                s->ring[ENETC_TX][i].evt = false;
            }
        }
        return;
    case SIRXIDR:
        for (unsigned i = 0; i < s->num_rings; i++) {
            if (val & BIT(i)) {
                s->ring[ENETC_RX][i].evt = false;
            }
        }
        return;
    default:
        break;
    }
    if (off >= SIMSITRV(0) && off < SIMSITRV(s->num_rings)) {
        s->msi_tx_vector[(off - SIMSITRV(0)) / 4] = val;
    } else if (off >= SIMSIRRV(0) && off < SIMSIRRV(s->num_rings)) {
        s->msi_rx_vector[(off - SIMSIRRV(0)) / 4] = val;
    } else {
        s->si_regs[off / 4] = val;
    }
}

static uint32_t enetc_port_read(NetcEnetcState *s, uint32_t off)
{
    switch (off) {
    case ECAPR0:
        return enetc_soc(s)->ecapr0;
    case ECAPR1:
        return enetc_soc(s)->instance[s->instance].ecapr1;
    case ECAPR2:
        return (s->num_rings << 16) | s->num_rings;
    case PSIMAFCAPR:
        return ENETC_MAFT_ENTRIES;
    case IPFTCAPR:
    case RPITCAPR:
    case ISCITCAPR:
    case ISITCAPR:
    case SGIITCAPR:
    case SGCLITCAPR:
    case TGSTCAPR:
        return enetc_table_cap(s, off);
    case PCAPR:
    case PMCAPR:
    case PSR:
        return 0;
    case PSIPMAR0_SI0:
    case PMAR0:
        return ldl_le_p(s->mac);
    case PSIPMAR1_SI0:
    case PMAR1:
        return lduw_le_p(s->mac + 4);
    case PM_IEVENT:
        return PM_IEVENT_TX_EMPTY | PM_IEVENT_RX_EMPTY;
    default:
        break;
    }
    return off / 4 < ENETC_PORT_REGS_WORDS ? s->port_regs[off / 4] : 0;
}

static void enetc_port_write(NetcEnetcState *s, uint32_t off, uint32_t val)
{
    if (off / 4 >= ENETC_PORT_REGS_WORDS) {
        return;
    }
    switch (off) {
    case ECAPR0 ... ECAPR2:
    case PSIMAFCAPR:
    case PSR:
    case PM_IEVENT:
        return;
    case PMAR0:
        stl_le_p(s->mac, val);
        break;
    case PMAR1:
        stw_le_p(s->mac + 4, val);
        break;
    case PM_CMD_CFG:
        s->loopback = (val & PM_CMD_CFG_LOOP_EN) &&
                      (val & PM_CMD_CFG_LPBK_MODE) == PM_CMD_CFG_LPBK_MAC;
        qemu_flush_queued_packets(qemu_get_queue(s->nic));
        break;
    case POR:
        qemu_flush_queued_packets(qemu_get_queue(s->nic));
        break;
    default:
        break;
    }
    s->port_regs[off / 4] = val;
}

static uint32_t enetc_read_word(NetcEnetcState *s, hwaddr addr)
{
    if (addr < ENETC_SI_END) {
        return enetc_si_read(s, addr);
    } else if (addr >= ENETC_BDR_BASE && addr < ENETC_BDR_END) {
        uint32_t rel = addr - ENETC_BDR_BASE;
        unsigned type = (rel >> 8) & 1;
        unsigned ring = rel >> 9;

        return ring < s->num_rings ?
               enetc_bdr_read(s, type, ring, rel & 0xff) : 0;
    } else if (addr >= ENETC_PORT_BASE && addr < ENETC_GLOBAL_BASE) {
        return enetc_port_read(s, addr - ENETC_PORT_BASE);
    } else if (addr >= ENETC_GLOBAL_BASE) {
        switch (addr - ENETC_GLOBAL_BASE) {
        case IPBRR0:
            return enetc_soc(s)->ip_revision;
        case IPBRR1:
            return enetc_soc(s)->ipbrr1;
        default:
            return 0;
        }
    }
    return 0;
}

static uint64_t enetc_read(void *opaque, hwaddr addr, unsigned size)
{
    NetcEnetcState *s = opaque;

    return extract64(enetc_read_word(s, addr & ~3ULL), (addr & 3) * 8,
                     size * 8);
}

static void enetc_write(void *opaque, hwaddr addr, uint64_t val,
                        unsigned size)
{
    NetcEnetcState *s = opaque;
    hwaddr word = addr & ~3ULL;
    uint32_t v = val;

    if (size < 4) {
        v = deposit32(enetc_read_word(s, word), (addr & 3) * 8, size * 8, val);
    }
    if (word < ENETC_SI_END) {
        enetc_si_write(s, word, v);
    } else if (word >= ENETC_BDR_BASE && word < ENETC_BDR_END) {
        uint32_t rel = word - ENETC_BDR_BASE;
        unsigned type = (rel >> 8) & 1;
        unsigned ring = rel >> 9;

        if (ring < s->num_rings) {
            enetc_bdr_write(s, type, ring, rel & 0xff, v);
        }
    } else if (word >= ENETC_PORT_BASE && word < ENETC_GLOBAL_BASE) {
        enetc_port_write(s, word - ENETC_PORT_BASE, v);
    }
}

static const MemoryRegionOps enetc_ops = {
    .read = enetc_read,
    .write = enetc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static NetClientInfo enetc_net_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .can_receive = enetc_can_receive,
    .receive = enetc_receive,
};

static void enetc_reset(DeviceState *dev)
{
    NetcEnetcState *s = NETC_ENETC(dev);

    memset(s->si_regs, 0, sizeof(s->si_regs));
    memset(s->port_regs, 0, sizeof(s->port_regs));
    memset(s->ring, 0, sizeof(s->ring));
    memset(&s->cbdr, 0, sizeof(s->cbdr));
    memset(s->maft, 0, sizeof(s->maft));
    memset(s->msi_tx_vector, 0, sizeof(s->msi_tx_vector));
    memset(s->msi_rx_vector, 0, sizeof(s->msi_rx_vector));
    s->msi_si_vector = 0;
    s->simr = SIMR_EN;
    s->loopback = false;
    s->port_regs[PMR / 4] = 0x00010000;
    s->port_regs[POR / 4] = POR_TXDIS | POR_RXDIS;
    s->port_regs[PSIPMMR / 4] = enetc_soc(s)->psipmmr_reset;
    s->port_regs[PSIPVMR / 4] = enetc_soc(s)->psipmmr_reset;
    s->port_regs[PSICFGR0_SI0 / 4] = (s->num_rings << 16) | s->num_rings;
    s->port_regs[PM_CMD_CFG / 4] = 0x00008000;
    s->port_regs[PM_MAXFRM / 4] = 0x00000600;
    s->port_regs[PM_IF_STATUS / 4] = 0x00004000;
    memcpy(s->mac, s->conf.macaddr.a, ETH_ALEN);
}

static void enetc_realize(PCIDevice *pci_dev, Error **errp)
{
    NetcEnetcState *s = NETC_ENETC(pci_dev);
    int ret;

    if (s->instance >= ARRAY_SIZE(enetc_soc(s)->instance)) {
        error_setg(errp, "imx95-enetc: instance must be 0 to 2");
        return;
    }
    s->num_rings = enetc_soc(s)->num_rings;
    s->msix_vectors = enetc_soc(s)->instance[s->instance].msix_vectors;

    memory_region_init(&s->bar, OBJECT(s), "imx95.enetc-bar0",
                       ENETC_BAR_SIZE);
    memory_region_init_io(&s->regs_mr, OBJECT(s), &enetc_ops, s,
                          "imx95.enetc-regs", ENETC_REGS_SIZE);
    memory_region_add_subregion(&s->bar, 0, &s->regs_mr);
    pci_register_bar(pci_dev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_TYPE_32, &s->bar);

    ret = pcie_endpoint_cap_init(pci_dev, 0x40);
    if (ret < 0) {
        error_setg(errp, "imx95-enetc: cannot add the PCIe capability");
        return;
    }
    pci_dev->config[PCI_CLASS_PROG] = 0x01;
    ret = msix_init(pci_dev, s->msix_vectors, &s->bar, 0, ENETC_MSIX_TABLE,
                    &s->bar, 0, ENETC_MSIX_PBA, 0x80, errp);
    if (ret) {
        return;
    }
    for (unsigned i = 0; i < s->msix_vectors; i++) {
        msix_vector_use(pci_dev, i);
    }

    qemu_macaddr_default_if_unset(&s->conf.macaddr);
    memcpy(s->mac, s->conf.macaddr.a, ETH_ALEN);
    s->nic = qemu_new_nic(&enetc_net_info, &s->conf,
                          object_get_typename(OBJECT(s)), DEVICE(s)->id,
                          &DEVICE(s)->mem_reentrancy_guard, s);
    qemu_format_nic_info_str(qemu_get_queue(s->nic), s->mac);
}

static void enetc_exit(PCIDevice *pci_dev)
{
    NetcEnetcState *s = NETC_ENETC(pci_dev);

    qemu_del_nic(s->nic);
    msix_uninit(pci_dev, &s->bar, &s->bar);
}

static const Property enetc_properties[] = {
    DEFINE_NIC_PROPERTIES(NetcEnetcState, conf),
    DEFINE_PROP_UINT32("msi-devid", NetcEnetcState, msi_devid, 0xffffffff),
    DEFINE_PROP_UINT32("instance", NetcEnetcState, instance, 0),
};

static const VMStateDescription vmstate_enetc_ring = {
    .name = "imx95-enetc-ring",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(mr, ENETCRing),
        VMSTATE_UINT64(bar, ENETCRing),
        VMSTATE_UINT32(pir, ENETCRing),
        VMSTATE_UINT32(cir, ENETCRing),
        VMSTATE_UINT32(lenr, ENETCRing),
        VMSTATE_UINT32(bbsr, ENETCRing),
        VMSTATE_UINT32(ier, ENETCRing),
        VMSTATE_UINT32(icr0, ENETCRing),
        VMSTATE_UINT32(icr1, ENETCRing),
        VMSTATE_BOOL(evt, ENETCRing),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_enetc_maft = {
    .name = "imx95-enetc-maft",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(mac, ENETCMaftEntry, ETH_ALEN),
        VMSTATE_UINT16(si_bitmap, ENETCMaftEntry),
        VMSTATE_BOOL(valid, ENETCMaftEntry),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_enetc = {
    .name = TYPE_NETC_ENETC,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, NetcEnetcState),
        VMSTATE_MSIX(parent_obj, NetcEnetcState),
        VMSTATE_UINT32(simr, NetcEnetcState),
        VMSTATE_UINT8_ARRAY(mac, NetcEnetcState, ETH_ALEN),
        VMSTATE_BOOL(loopback, NetcEnetcState),
        VMSTATE_UINT32_ARRAY(si_regs, NetcEnetcState, ENETC_SI_REGS_WORDS),
        VMSTATE_UINT32_ARRAY(port_regs, NetcEnetcState,
                             ENETC_PORT_REGS_WORDS),
        VMSTATE_STRUCT_ARRAY(ring[ENETC_TX], NetcEnetcState, ENETC_MAX_RINGS,
                             1, vmstate_enetc_ring, ENETCRing),
        VMSTATE_STRUCT_ARRAY(ring[ENETC_RX], NetcEnetcState, ENETC_MAX_RINGS,
                             1, vmstate_enetc_ring, ENETCRing),
        VMSTATE_STRUCT(cbdr, NetcEnetcState, 1, vmstate_enetc_ring,
                       ENETCRing),
        VMSTATE_STRUCT_ARRAY(maft, NetcEnetcState, ENETC_MAFT_ENTRIES, 1,
                             vmstate_enetc_maft, ENETCMaftEntry),
        VMSTATE_UINT32_ARRAY(msi_tx_vector, NetcEnetcState, ENETC_MAX_RINGS),
        VMSTATE_UINT32_ARRAY(msi_rx_vector, NetcEnetcState, ENETC_MAX_RINGS),
        VMSTATE_UINT32(msi_si_vector, NetcEnetcState),
        VMSTATE_END_OF_LIST()
    },
};

static void enetc_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(oc);

    k->realize = enetc_realize;
    k->exit = enetc_exit;
    k->vendor_id = IMX95_ENETC_VENDOR_ID;
    k->device_id = IMX95_ENETC_PF_DEVICE_ID;
    k->subsystem_vendor_id = IMX95_ENETC_VENDOR_ID;
    k->subsystem_id = IMX95_ENETC_PF_DEVICE_ID;
    k->revision = 0x04;
    k->class_id = PCI_CLASS_NETWORK_ETHERNET;
    dc->desc = "NXP NETC ENETC PF";
    dc->vmsd = &vmstate_enetc;
    device_class_set_props(dc, enetc_properties);
    device_class_set_legacy_reset(dc, enetc_reset);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
}

static void enetc_soc_class_init(ObjectClass *oc, const void *data)
{
    NETC_ENETC_CLASS(oc)->soc = data;
}

static const TypeInfo enetc_base_info = {
    .name = TYPE_NETC_ENETC,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(NetcEnetcState),
    .class_size = sizeof(NetcEnetcClass),
    .class_init = enetc_class_init,
    .abstract = true,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_PCIE_DEVICE },
        { }
    },
};

static void enetc_register_types(void)
{
    type_register_static(&enetc_base_info);
    for (unsigned i = 0; i < ARRAY_SIZE(enetc_socs); i++) {
        const TypeInfo ti = {
            .name = enetc_socs[i].name,
            .parent = TYPE_NETC_ENETC,
            .class_init = enetc_soc_class_init,
            .class_data = &enetc_socs[i],
        };

        type_register_static(&ti);
    }
}

type_init(enetc_register_types)
