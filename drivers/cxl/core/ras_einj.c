// SPDX-License-Identifier: GPL-2.0-only
/* Copyright(c) 2025 AMD Corporation. All rights reserved. */

#include <linux/pci.h>
#include <linux/aer.h>
#include <linux/debugfs.h>
#include <linux/wait.h>
#include <cxl/event.h>
#include <cxlmem.h>
#include "core.h"

#define AER_REGISTER_SIZE (PCIE_AER_CAP_HW_SIZE / sizeof(u32))
#define RAS_REGISTER_SIZE (CXL_RAS_CAPABILITY_LENGTH / sizeof(__le32))

/* Max wait for a prior injection to be consumed before arming a new one. */
#define CXL_AER_EINJ_CONSUME_TIMEOUT (5 * HZ)

struct cxl_aer_einj {
	struct device *dev;	/* Armed target, holds a reference */
	bool is_rch;

	/*
	 * Fake MMIO blocks for readl()/writel(). The consumer disarms before
	 * reading and returning the pointer, but a fast back-to-back write that
	 * wins the cxl_aer_einj_state_lock before the consumer finishes can
	 * memset these arrays while the consumer reads them. That race is
	 * accepted for a CAP_SYS_ADMIN debug-only interface.
	 */
	__le32 aer_registers[AER_REGISTER_SIZE];
	__le32 ras_registers[RAS_REGISTER_SIZE];
};

/*
 * Serializes writers across wait, validate and arm.
 */
static DEFINE_MUTEX(cxl_aer_einj_mutex);

/*
 * Serializes access to the shared cxl_aer_einj state between
 * cxl_aer_inject_error() (producer) and to_einj_ras_base() /
 * to_einj_aer_base() (consumers). The register arrays are only
 * guaranteed stable while this lock is held; callers that return
 * a pointer into them accept the fast-back-to-back race described
 * in struct cxl_aer_einj above.
 */
static DEFINE_MUTEX(cxl_aer_einj_state_lock);

static struct cxl_aer_einj cxl_aer_einj;

/*
 * Woken when a consumer (or teardown) disarms the pending injection by
 * clearing cxl_aer_einj.dev.
 */
static DECLARE_WAIT_QUEUE_HEAD(cxl_aer_einj_consumed);

/* Disarm and wake a waiting writer. Caller holds cxl_aer_einj_state_lock. */
static void cxl_aer_einj_disarm(void)
{
	put_device(cxl_aer_einj.dev);
	WRITE_ONCE(cxl_aer_einj.dev, NULL);
	wake_up(&cxl_aer_einj_consumed);
}

static const char cxl_aer_einj_usage[] =
	"ssss:bb:dd.f [UCE|CE] AER_STATUS RAS_STATUS [RCH]\n";

static int cxl_aer_inject_error(struct pci_dev *pdev, struct pci_dev *rcec,
				struct device *arm_dev,
				bool is_rch, bool correctable,
				u32 aer_status, u32 ras_status)
{
	struct aer_error_inj einj;
	struct pci_dev *target = rcec ? rcec : pdev;
	int ret;
	int aer_offset;
	int ras_offset;

	einj = (struct aer_error_inj) {
		.bus = target->bus->number,
		.dev = PCI_SLOT(target->devfn),
		.fn = PCI_FUNC(target->devfn),
		.domain = pci_domain_nr(target->bus),
	};

	if (correctable) {
		einj.cor_status = aer_status | PCI_ERR_COR_INTERNAL;
		aer_offset = PCI_ERR_COR_STATUS / sizeof(*cxl_aer_einj.aer_registers);
		ras_offset = CXL_RAS_CORRECTABLE_STATUS_OFFSET /
			     sizeof(*cxl_aer_einj.ras_registers);
	} else {
		einj.uncor_status = aer_status | PCI_ERR_UNC_INTN;
		aer_offset = PCI_ERR_UNCOR_STATUS / sizeof(*cxl_aer_einj.aer_registers);
		ras_offset = CXL_RAS_UNCORRECTABLE_STATUS_OFFSET /
			     sizeof(*cxl_aer_einj.ras_registers);
	}

	/*
	 * Clear stale state, then populate and arm under one lock so consumers
	 * never see an armed target with zeroed or stale registers.
	 */
	scoped_guard(mutex, &cxl_aer_einj_state_lock) {
		memset(cxl_aer_einj.aer_registers, 0, sizeof(cxl_aer_einj.aer_registers));
		memset(cxl_aer_einj.ras_registers, 0, sizeof(cxl_aer_einj.ras_registers));
		cxl_aer_einj.aer_registers[aer_offset] =
			cpu_to_le32(correctable ? (aer_status | PCI_ERR_COR_INTERNAL)
						: (aer_status | PCI_ERR_UNC_INTN));

		/*
		 * Mark the injected uncorrectable error as fatal so the RCEC
		 * severity decode in cxl_rch_rciep_dport() sees AER_FATAL.
		 */
		if (!correctable) {
			cxl_aer_einj.aer_registers[PCI_ERR_UNCOR_SEVER /
						   sizeof(*cxl_aer_einj.aer_registers)] =
				cpu_to_le32(aer_status | PCI_ERR_UNC_INTN);

			/*
			 * Populate CXL_RAS_CAP_CONTROL so cxl_handle_ras() can
			 * identify the first error when multiple bits are set.
			 * Use the lowest set bit of ras_status as the first error.
			 */
			if (hweight32(ras_status) > 1) {
				u32 fe = ffs(ras_status) - 1;

				cxl_aer_einj.ras_registers[
					CXL_RAS_CAP_CONTROL_OFFSET /
					sizeof(*cxl_aer_einj.ras_registers)] =
					cpu_to_le32(FIELD_PREP(CXL_RAS_CAP_CONTROL_FE_MASK, fe));
			}
		}
		cxl_aer_einj.ras_registers[ras_offset] = cpu_to_le32(ras_status);

		cxl_aer_einj.is_rch = is_rch;
		WRITE_ONCE(cxl_aer_einj.dev, get_device(arm_dev));
	}

	ret = aer_inject(&einj);
	if (ret) {
		/* Injection failed: unwind the arm done above. */
		scoped_guard(mutex, &cxl_aer_einj_state_lock)
			cxl_aer_einj_disarm();
		pr_err("cxl-einj: aer_inject failed: %d\n", ret);
		return ret;
	}

	return 0;
}

static ssize_t cxl_aer_einj_write(struct file *file, const char __user *ubuf,
				  size_t count, loff_t *ppos)
{
	char sbdf[16], severity[8], topology[8] = "";
	unsigned int domain, bus, dev, fn;
	u32 aer_status, ras_status;
	struct cxl_dport *dport = NULL;
	char buf[128];
	int nargs;
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	if (count >= sizeof(buf)) {
		pr_err("cxl-einj: input too long (%zu bytes, max %zu)\n", count, sizeof(buf) - 1);
		return -EINVAL;
	}

	if (copy_from_user(buf, ubuf, count)) {
		pr_err("cxl-einj: copy_from_user failed\n");
		return -EFAULT;
	}
	buf[count] = '\0';

	nargs = sscanf(buf, "%15s %7s %x %x %7s", sbdf, severity,
		       &aer_status, &ras_status, topology);
	if (nargs < 4) {
		pr_err("cxl-einj: expected format: <SBDF> <UCE|CE> <aer_status> <ras_status>\n");
		return -EINVAL;
	}

	if (nargs == 5 && strcmp(topology, "RCH") != 0) {
		pr_err("cxl-einj: expected topology 'RCH', got '%s'\n",
		       topology);
		return -EINVAL;
	}

	if (strcmp(severity, "UCE") != 0 && strcmp(severity, "CE") != 0) {
		pr_err("cxl-einj: expected 'UCE' or 'CE', got '%s'\n", severity);
		return -EINVAL;
	}

	if (sscanf(sbdf, "%x:%x:%x.%x", &domain, &bus, &dev, &fn) != 4) {
		pr_err("cxl-einj: invalid SBDF format '%s', expected DDDD:BB:DD.F\n", sbdf);
		return -EINVAL;
	}

	if (dev > 0x1f || fn > 0x07) {
		pr_err("cxl-einj: device or function out of range in '%s'\n", sbdf);
		return -EINVAL;
	}

	struct pci_dev *pdev __free(pci_dev_put) =
		pci_get_domain_bus_and_slot(domain, bus, PCI_DEVFN(dev, fn));
	if (!pdev) {
		pr_err("cxl-einj: device %s not found\n", sbdf);
		return -ENODEV;
	}

	guard(mutex)(&cxl_aer_einj_mutex);

	/*
	 * Wait for the AER worker to consume the prior injection before reusing
	 * the slot. On timeout reclaim it so a lost injection can't wedge us.
	 */
	ret = wait_event_interruptible_timeout(cxl_aer_einj_consumed,
				!READ_ONCE(cxl_aer_einj.dev),
				CXL_AER_EINJ_CONSUME_TIMEOUT);
	if (ret < 0)
		return ret;
	if (ret == 0) {
		scoped_guard(mutex, &cxl_aer_einj_state_lock)
			cxl_aer_einj_disarm();
	}

	bool is_rch = (nargs == 5 && strcmp(topology, "RCH") == 0);

	/*
	 * The RCH token only means anything for an RCD. For any other device
	 * it would select a host the dport lookup does not lock, so reject it
	 * instead of injecting into the wrong Port.
	 */
	if (is_rch && pci_pcie_type(pdev) != PCI_EXP_TYPE_RC_END) {
		dev_err(&pdev->dev, "cxl-einj: RCH requires an RCD SBDF.\n");
		return -EINVAL;
	}

	/*
	 * An RCD (RC_END) without the RCH flag would be injected as a VH
	 * device via aer_inject(RCD), but aer_inject() resolves the reporting
	 * device via dev->rcec, routing the error through the RCEC and into
	 * the RCH consumer path (cxl_rch_walk_rcieps). The RCH consumer
	 * matches arm_dev against dport->dport_dev (the host bridge), which
	 * does not equal &pdev->dev (the RCD itself), so disarm never fires
	 * and cxl_aer_einj.dev stays armed until timeout. Require RCH for
	 * RC_END targets.
	 */
	if (!is_rch && pci_pcie_type(pdev) == PCI_EXP_TYPE_RC_END) {
		dev_err(&pdev->dev,
			"cxl-einj: RC_END requires the RCH topology flag.\n");
		return -EINVAL;
	}

	/*
	 * The AER core does not read PCI_ERR_UNCOR_STATUS for a fatal error on
	 * an Upstream Switch Port (aer_get_device_error_info() only does so
	 * for Root Ports, RCECs, Downstream Ports, and non-fatal errors). A
	 * fatal UCE injected onto an Upstream Switch Port therefore bypasses
	 * is_cxl_error() and the CXL disarm path, leaving cxl_aer_einj.dev
	 * armed until timeout. Reject the combination here.
	 */
	if (pci_pcie_type(pdev) == PCI_EXP_TYPE_UPSTREAM &&
	    strcmp(severity, "UCE") == 0) {
		dev_err(&pdev->dev,
			"cxl-einj: fatal UCE on an Upstream Switch Port bypasses CXL handler; use CE or target a Downstream Port.\n");
		return -EINVAL;
	}

	struct cxl_port *port __free(put_cxl_port) = find_cxl_port_by_dev(&pdev->dev);
	if (!port) {
		dev_err(&pdev->dev, "cxl-einj: Failed to find CXL Port.\n");
		return -ENODEV;
	}

	/*
	 * Hold the host lock across validation and arm so unbind can't unmap
	 * the devm RAS registers in between, mirroring the AER consumers.
	 * cxl_port_dport_host() is the lock the dport lookup asserts, so it
	 * is taken for both cases rather than the Port's uport device.
	 *
	 * Resolve the RCEC before taking the host lock. pci_rciep_to_rcec()
	 * takes pci_bus_sem for read, and pcie_do_recovery() can hold
	 * pci_bus_sem while acquiring the same host lock (via cxl_slot_reset()
	 * -> device_attach() -> find_or_add_dport_attach_ep()), creating an
	 * AB-BA deadlock. Resolving the RCEC here, while lock-free, is safe
	 * because pdev is already refcounted.
	 */
	struct pci_dev *rcec __free(pci_dev_put) = is_rch ? pci_rciep_to_rcec(pdev) : NULL;
	if (is_rch && !rcec) {
		dev_err(&pdev->dev, "cxl-einj: no RCEC found for RCD.\n");
		return -ENODEV;
	}

	struct cxl_dport *rch_dport = NULL;
	struct cxl_port *rch_port __free(put_cxl_port) = is_rch ? cxl_pci_find_port(pdev) : NULL;
	struct device *host = is_rch && !rch_port ? NULL :
		cxl_port_dport_host(is_rch ? rch_port : port);

	if (!host) {
		dev_err(&pdev->dev, "cxl-einj: Failed to find CXL Port host.\n");
		return -ENODEV;
	}

	guard(device)(host);
	if (!host->driver) {
		dev_err(&pdev->dev, "cxl-einj: CXL port host unbound, abort.\n");
		return -ENODEV;
	}

	/*
	 * Look the dport up under the host lock, as cxl_rch_rciep_dport()
	 * does. The dport is a devm allocation of cxl_port_dport_host(), so
	 * an unlocked lookup could hand back a dport that is freed before the
	 * validation below reads it.
	 */
	if (is_rch)
		rch_dport = cxl_pci_find_dport(pdev, rch_port);
	else if (!is_cxl_endpoint(port))
		dport = cxl_pci_find_dport(pdev, port);

	/*
	 * Validate RAS is mapped before arming. Read the real mapping rather
	 * than to_ras_base(), which consults the injection overlay first and
	 * disarms a pending injection as a side effect of the lookup.
	 *
	 * For Root Ports and Downstream Switch Ports a NULL dport means the
	 * dport was torn down concurrently. The CXL consumer (
	 * cxl_handle_pdev_proto_error) would return without calling
	 * to_einj_ras_base() in that case, leaving cxl_aer_einj.dev armed.
	 * Abort here to match that behaviour.
	 */
	if (is_rch) {
		if (!rch_dport || !rch_dport->regs.dport_aer) {
			dev_err(&pdev->dev, "cxl-einj: RCH Downstream Port AER not initialized.\n");
			return -ENODEV;
		}
	} else if (!is_cxl_endpoint(port) && !dport &&
		   (pci_pcie_type(pdev) == PCI_EXP_TYPE_ROOT_PORT ||
		    pci_pcie_type(pdev) == PCI_EXP_TYPE_DOWNSTREAM)) {
		dev_err(&pdev->dev, "cxl-einj: dport not found, abort.\n");
		return -ENODEV;
	} else if (!(dport ? dport->regs.ras : port->regs.ras)) {
		dev_err(&pdev->dev, "cxl-einj: RAS not initialized.\n");
		return -ENODEV;
	}

	/*
	 * cxl_aer_inject_error() arms cxl_aer_einj.dev under the state lock
	 * and disarms on failure. For RCH the host bridge (dport->dport_dev)
	 * is armed so it matches the to_einj_aer_base() lookup in
	 * cxl_rch_rciep_dport(); aer_inject() targets the RCEC.
	 */
	ret = cxl_aer_inject_error(pdev, rcec,
				   is_rch ? pdev->dev.parent : &pdev->dev,
				   is_rch, strcmp(severity, "CE") == 0,
				   aer_status, ras_status);
	if (ret) {
		pr_err("cxl-einj: injection failed for %s: %d\n", sbdf, ret);
		return ret;
	}

	return count;
}

static ssize_t cxl_aer_einj_read(struct file *file, char __user *ubuf,
				 size_t count, loff_t *ppos)
{
	return simple_read_from_buffer(ubuf, count, ppos,
				       cxl_aer_einj_usage,
				       sizeof(cxl_aer_einj_usage) - 1);
}

static const struct file_operations cxl_ras_error_fops = {
	.owner		= THIS_MODULE,
	.read		= cxl_aer_einj_read,
	.write		= cxl_aer_einj_write,
	.llseek		= default_llseek,
};

void __iomem *to_einj_aer_base(struct device *dev)
{
	guard(mutex)(&cxl_aer_einj_state_lock);

	if (!dev || !cxl_aer_einj.dev)
		return NULL;

	if (cxl_aer_einj.dev != dev)
		return NULL;

	return (__force void __iomem *)cxl_aer_einj.aer_registers;
}

void __iomem *to_einj_ras_base(struct cxl_port *port, struct cxl_dport *dport)
{
	guard(mutex)(&cxl_aer_einj_state_lock);

	if (!cxl_aer_einj.dev)
		return NULL;

	if (dport) {
		if (cxl_aer_einj.dev == dport->dport_dev) {
			cxl_aer_einj_disarm();
			return (__force void __iomem *)cxl_aer_einj.ras_registers;
		}
	} else if (!cxl_aer_einj.is_rch) {
		struct device *dev = is_cxl_endpoint(port) ?
			port->uport_dev->parent : port->uport_dev;

		if (dev_is_pci(dev) && cxl_aer_einj.dev == dev) {
			cxl_aer_einj_disarm();
			return (__force void __iomem *)cxl_aer_einj.ras_registers;
		}
	}

	return NULL;
}

void cxl_ras_einj_init(void)
{
	debugfs_create_file("aer_einj_inject", 0600, cxl_debugfs, NULL,
			    &cxl_ras_error_fops);
}

void cxl_ras_einj_exit(void)
{
	guard(mutex)(&cxl_aer_einj_state_lock);

	if (cxl_aer_einj.dev)
		cxl_aer_einj_disarm();
}
