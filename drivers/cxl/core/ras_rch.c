// SPDX-License-Identifier: GPL-2.0-only
/* Copyright(c) 2025 AMD Corporation. All rights reserved. */

#include <linux/aer.h>
#include <linux/pm_runtime.h>
#include "cxl.h"
#include "cxlpci.h"
#include "core.h"
#include "cxlmem.h"

static bool is_cxl_mem_dev(struct pci_dev *dev)
{
	/*
	 * The capability, status, and control fields in Device 0,
	 * Function 0 DVSEC control the CXL functionality of the
	 * entire device (CXL 3.0, 8.1.3).
	 */
	if (dev->devfn != PCI_DEVFN(0, 0))
		return false;

	/*
	 * CXL Memory Devices must have the 502h class code set (CXL
	 * 3.0, 8.1.12.1).
	 */
	if ((dev->class >> 8) != PCI_CLASS_MEMORY_CXL)
		return false;

	return true;
}

void cxl_dport_map_rch_aer(struct cxl_dport *dport)
{
	resource_size_t aer_phys;
	struct device *host;
	void __iomem *aer;
	u16 aer_cap;

	if (dport->regs.dport_aer)
		return;

	aer_cap = cxl_rcrb_to_aer(dport->dport_dev, dport->rcrb.base);
	if (!aer_cap)
		return;

	host = dport->reg_map.host;
	aer_phys = aer_cap + dport->rcrb.base;
	aer = devm_cxl_iomap_block(host, aer_phys, PCIE_AER_CAP_HW_SIZE);
	if (!aer)
		return;

	/*
	 * devm_add_action_or_reset() runs cxl_drop_ras_ptr() on failure, so
	 * dport_aer is already NULL here. Release the mapping explicitly:
	 * leaving it behind would make the next bind's cxl_rcrb_to_aer()
	 * collide with the leaked reservation.
	 */
	if (devm_add_action_or_reset(host, cxl_drop_ras_ptr,
				     &dport->regs.dport_aer)) {
		devm_release_action(host, cxl_drop_ras_ptr,
				    &dport->regs.dport_aer);
		devm_iounmap(host, aer);
		devm_release_mem_region(host, aer_phys, PCIE_AER_CAP_HW_SIZE);
		dev_warn(dport->dport_dev,
			 "failed to register AER teardown\n");
		return;
	}

	dport->regs.dport_aer = aer;
}

void cxl_disable_rch_root_ints(struct cxl_dport *dport)
{
	void __iomem *aer_base = dport->regs.dport_aer;
	u32 aer_cmd_mask, aer_cmd;

	if (!aer_base)
		return;

	/*
	 * Disable RCH root port command interrupts.
	 * CXL 3.0 12.2.1.1 - RCH Downstream Port-detected Errors
	 *
	 * This sequence may not be necessary. CXL spec states disabling
	 * the root cmd register's interrupts is required. But, PCI spec
	 * shows these are disabled by default on reset.
	 */
	aer_cmd_mask = (PCI_ERR_ROOT_CMD_COR_EN |
			PCI_ERR_ROOT_CMD_NONFATAL_EN |
			PCI_ERR_ROOT_CMD_FATAL_EN);
	aer_cmd = readl(aer_base + PCI_ERR_ROOT_COMMAND);
	aer_cmd &= ~aer_cmd_mask;
	writel(aer_cmd, aer_base + PCI_ERR_ROOT_COMMAND);
}

/**
 * cxl_rch_enroll_rcec - Enroll the RCEC of @rciep
 * @rciep: the RCD, whose associated RCEC is enrolled
 *
 * Called from the cxl_pci probe, which holds the RCD's device lock, not the
 * Downstream Port host lock the AER consumer takes after pci_bus_sem.
 *
 * Enrollment is separate from the unmask in cxl_rch_unmask_rcec() so that
 * is_cxl_error() recognizes the RCEC before its INTN is live. The unmask
 * waits until the RCRB is mapped, otherwise an error signalled in between
 * would be dropped by cxl_rch_get_aer_info() with no record.
 */
void cxl_rch_enroll_rcec(struct pci_dev *rciep)
{
	/*
	 * rciep->rcec is set by the RCEC's portdrv probe, which is not ordered
	 * against this probe. Resolve from the enumeration-cached association.
	 */
	struct pci_dev *rcec __free(pci_dev_put) = pci_rciep_to_rcec(rciep);
	if (!rcec) {
		pci_warn(rciep,
			 "CXL: No associated RCEC found, internal errors not unmasked\n");
		return;
	}

	if (!pcie_aer_is_native(rcec))
		return;

	if (cxl_enroll_rcec(rcec))
		pci_warn(rcec, "CXL: Failed to enroll RCEC, internal errors not unmasked\n");
}
EXPORT_SYMBOL_NS_GPL(cxl_rch_enroll_rcec, "CXL");

/**
 * cxl_rch_unmask_rcec - Unmask the INTN of the RCEC associated with @rciep
 * @rciep: the RCD, whose associated RCEC has its INTN unmasked
 *
 * Called from the Endpoint Port probe after the RCRB is mapped, so an error
 * signalled from here on has a RAS base to read.
 *
 * Not re-masked on RCD unbind: the RCEC outlives the RCD and may still serve
 * others.
 */
void cxl_rch_unmask_rcec(struct pci_dev *rciep)
{
	struct pci_dev *rcec __free(pci_dev_put) = pci_rciep_to_rcec(rciep);

	if (!rcec)
		return;

	if (!pcie_aer_is_native(rcec))
		return;

	if (!is_cxl_enrolled_rcec(rcec))
		return;

	ACQUIRE(pm_runtime_active_try_enabled, pm)(&rcec->dev);
	if (PM_RUNTIME_ACQUIRE_ERR(&pm)) {
		pci_warn(rcec, "CXL: RCEC not active, internal errors not unmasked\n");
		return;
	}

	pci_dev_lock(rcec);
	pci_aer_unmask_internal_errors(rcec);
	pci_save_state(rcec);
	pci_dev_unlock(rcec);
	pci_info(rcec, "CXL: Internal errors unmasked\n");
}
EXPORT_SYMBOL_NS_GPL(cxl_rch_unmask_rcec, "CXL");

/*
 * RCH RAS setup lives here alongside the AER mapping helpers it drives. The
 * RCRB is not mapped until the cxl_pci driver attaches to the RCIeP, so this
 * runs from the Endpoint Port probe rather than at dport add time.
 */
void devm_cxl_dport_rch_ras_setup(struct cxl_dport *dport)
{
	struct pci_host_bridge *host_bridge;

	devm_cxl_dport_ras_setup(dport);

	host_bridge = to_pci_host_bridge(dport->dport_dev);
	if (!host_bridge->native_aer)
		return;

	cxl_dport_map_rch_aer(dport);
	cxl_disable_rch_root_ints(dport);
}
EXPORT_SYMBOL_NS_GPL(devm_cxl_dport_rch_ras_setup, "CXL");

/*
 * Copy the AER capability registers using 32 bit read accesses.
 * This is necessary because RCRB AER capability is MMIO mapped. Clear the
 * status after copying.
 *
 * @aer_base: base address of AER capability block in RCRB
 * @aer_regs: destination for copying AER capability
 */
static bool cxl_rch_get_aer_info(void __iomem *aer_base,
				 struct aer_capability_regs *aer_regs)
{
	/* A flat copy cannot fill the struct; aer_cap_regs_unpack() places it. */
	__le32 raw[PCIE_AER_CAP_HW_SIZE / sizeof(__le32)];

	if (!aer_base)
		return false;

	/*
	 * Use readl() to guarantee 32-bit accesses; it returns host order, so
	 * put the registers back little-endian for aer_cap_regs_unpack().
	 */
	for (int n = 0; n < ARRAY_SIZE(raw); n++)
		raw[n] = cpu_to_le32(readl(aer_base + n * sizeof(u32)));

	aer_cap_regs_unpack(aer_regs, raw, sizeof(raw));

	if (!aer_regs->uncor_status && !aer_regs->cor_status)
		return false;

	writel(aer_regs->uncor_status, aer_base + PCI_ERR_UNCOR_STATUS);
	writel(aer_regs->cor_status, aer_base + PCI_ERR_COR_STATUS);

	return true;
}

void cxl_handle_rdport_errors(struct pci_dev *pdev)
{
	struct aer_capability_regs aer_regs, uncor_regs;
	u32 cor_status, cor_mask, raw_uncor, print_uncor;
	u32 cor_proto, uncor_proto;
	struct cxl_dport *dport;

	struct cxl_port *port __free(put_cxl_port) =
		cxl_pci_find_port(pdev);
	if (!port)
		return;

	/*
	 * The dport may have been freed since the lookup above, so take the
	 * lock that pins it and find it again.
	 */
	guard(device)(cxl_port_dport_host(port));

	dport = cxl_pci_find_dport(pdev, port);
	if (!dport)
		return;

	if (!cxl_rch_get_aer_info(dport->regs.dport_aer, &aer_regs))
		return;

	/* pci_print_aer() modifies aer_regs status. Make copy for UCE */
	uncor_regs = aer_regs;
	cor_status = uncor_regs.cor_status;
	cor_mask = uncor_regs.cor_mask;
	raw_uncor = uncor_regs.uncor_status & ~uncor_regs.uncor_mask;
	print_uncor = raw_uncor;

	/*
	 * Only internal errors carry a CXL protocol error (CXL r4.0 12.2.1.1);
	 * all bits are still logged and cleared, only dispatch is narrowed.
	 */
	cor_proto = cor_status & ~cor_mask & PCI_ERR_COR_INTERNAL;
	uncor_proto = raw_uncor & PCI_ERR_UNC_INTN;

	/* Handle CE and UCE errors independently, in the same pass */
	if (cor_status & ~cor_mask) {
		pci_print_aer(pdev, AER_CORRECTABLE, &aer_regs);

		if (cor_proto)
			cxl_handle_proto_error(pdev, port, dport,
					       AER_CORRECTABLE);
	}

	if (print_uncor) {
		int severity = (print_uncor & uncor_regs.uncor_severity) ?
			       AER_FATAL : AER_NONFATAL;

		uncor_regs.uncor_status = print_uncor;
		pci_print_aer(pdev, severity, &uncor_regs);
	}

	if (uncor_proto)
		cxl_do_recovery(pdev, port, dport);
}

int cxl_rch_handle_error_iter(struct pci_dev *pdev, void *data)
{
	if (!is_cxl_mem_dev(pdev))
		return 0;

	/* RCH Downstream Port, located through the RCD */
	cxl_handle_rdport_errors(pdev);

	return 0;
}
