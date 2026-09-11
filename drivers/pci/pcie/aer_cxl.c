// SPDX-License-Identifier: GPL-2.0-only
/* Copyright(c) 2026 AMD Corporation. All rights reserved. */

#include <linux/aer.h>
#include <linux/atomic.h>
#include <linux/cleanup.h>
#include <linux/init.h>
#include <linux/kfifo.h>
#include <linux/lockdep.h>
#include <linux/rwsem.h>
#include <linux/spinlock.h>
#include <linux/wait_bit.h>
#include <linux/workqueue.h>
#include <linux/xarray.h>
#include "../pci.h"
#include "aer_cxl.h"

#define CXL_ERROR_SOURCES_MAX          128

/*
 * RCECs Internal Error reporting is enabled by unmasking INTN. Keyed by SBDF.
 * Written from cxl_core at unmask time, read locklessly from the AER IRQ
 * thread.
 */
static DEFINE_XARRAY(cxl_enrolled_rcecs);

static unsigned long rcec_key(struct pci_dev *rcec)
{
	return ((unsigned long)pci_domain_nr(rcec->bus) << 16) |
	       PCI_DEVID(rcec->bus->number, rcec->devfn);
}

/**
 * cxl_enroll_rcec - Record an RCEC that CXL intends to own
 * @rcec: RCEC to record before its Internal Error reporting is enabled
 *
 * Called by cxl_core before the unmask, so the index holds exactly the
 * RCECs CXL intends to own and the unmask follows enrollment.
 *
 * Return: 0 on success, negative errno on failure.
 */
int cxl_enroll_rcec(struct pci_dev *rcec)
{
	int ret;

	/*
	 * Hold a reference for as long as the index entry lives. The index
	 * is read locklessly from the AER IRQ thread, so the pointer must
	 * stay valid until cxl_unenroll_rcec_all() drops it.
	 */
	pci_dev_get(rcec);
	/*
	 * xa_insert() rejects a key that is already present with -EBUSY, so a
	 * repeated enrollment drops the reference taken above instead of
	 * stranding it. The same RCEC is re-enrolled whenever another RCD
	 * under it probes, or when one RCD is unbound and rebound.
	 */
	ret = xa_insert(&cxl_enrolled_rcecs, rcec_key(rcec), rcec,
			GFP_KERNEL);
	if (ret)
		pci_dev_put(rcec);

	return ret;
}
EXPORT_SYMBOL_FOR_MODULES(cxl_enroll_rcec, "cxl_core");

/**
 * cxl_unenroll_rcec_all - Drop every enrolled RCEC
 *
 * Called from cxl_core module exit. The whole set is going away, so this
 * drains the index rather than unenrolling a single device.
 */
void cxl_unenroll_rcec_all(void)
{
	struct pci_dev *rcec;
	unsigned long index;

	xa_for_each(&cxl_enrolled_rcecs, index, rcec) {
		xa_erase(&cxl_enrolled_rcecs, index);
		pci_dev_put(rcec);
	}
}
EXPORT_SYMBOL_FOR_MODULES(cxl_unenroll_rcec_all, "cxl_core");

/**
 * is_cxl_enrolled_rcec - Did CXL enroll this RCEC by unmasking its INTN?
 * @pdev: device to test
 *
 * Answers enrollment provenance, not a static CXL capability: an RCEC has no
 * Flex Bus DVSEC to advertise one.
 *
 * Return: true if @pdev is an RCEC in the enrolled set, false otherwise.
 */
bool is_cxl_enrolled_rcec(struct pci_dev *pdev)
{
	return xa_load(&cxl_enrolled_rcecs, rcec_key(pdev)) != NULL;
}

static struct cxl_proto_err_kfifo {
	struct work_struct *work;
	void (*flush)(void);
	struct rw_semaphore rwsem;
	spinlock_t fifo_lock;           /* Serializes kfifo writers */
	atomic_t flush_inflight;
	DECLARE_KFIFO(fifo, struct cxl_proto_err_work_data,
		      CXL_ERROR_SOURCES_MAX);
} cxl_proto_err_kfifo = {
	.rwsem = __RWSEM_INITIALIZER(cxl_proto_err_kfifo.rwsem),
	.fifo_lock = __SPIN_LOCK_UNLOCKED(cxl_proto_err_kfifo.fifo_lock),
	.flush_inflight = ATOMIC_INIT(0),
};

static int __init cxl_proto_err_kfifo_init(void)
{
	INIT_KFIFO(cxl_proto_err_kfifo.fifo);
	return 0;
}
subsys_initcall(cxl_proto_err_kfifo_init);

/* Status bits masked in the AER Mask register are ignored */
static bool is_aer_internal_error(struct aer_err_info *info)
{
	u32 status = info->status & ~info->mask;

	if (info->severity == AER_CORRECTABLE)
		return status & PCI_ERR_COR_INTERNAL;

	return status & PCI_ERR_UNC_INTN;
}

/**
 * is_aer_cxl_only_error - Check if Internal Error is the only unmasked error
 * @info: AER error info
 *
 * Only the status register matching @info->severity is checked (Correctable
 * or Uncorrectable), and masked bits are ignored.
 *
 * Return: true if no unmasked status bit other than Internal Error is set,
 * false otherwise.
 */
bool is_aer_cxl_only_error(struct aer_err_info *info)
{
	u32 status = info->status & ~info->mask;

	if (!status)
		return false;

	if (info->severity == AER_CORRECTABLE)
		return !(status & ~(PCI_ERR_COR_INTERNAL | PCI_ERR_COR_LOG_OVER));

	return !(status & ~PCI_ERR_UNC_INTN);
}

bool is_cxl_error(struct pci_dev *pdev, struct aer_err_info *info)
{
	if (!info || !is_aer_internal_error(info))
		return false;

	switch (pci_pcie_type(pdev)) {
	case PCI_EXP_TYPE_RC_EC:
		return is_cxl_enrolled_rcec(pdev);
	case PCI_EXP_TYPE_ENDPOINT:
	case PCI_EXP_TYPE_ROOT_PORT:
	case PCI_EXP_TYPE_UPSTREAM:
	case PCI_EXP_TYPE_DOWNSTREAM:
		return info->is_cxl;
	default:
		return false;
	}
}

/**
 * cxl_forward_error - Forward a CXL protocol error to the CXL subsystem via kfifo
 * @pdev: PCI device that reported the AER error
 * @info: AER error info containing severity and status
 *
 * Producer side of the AER-CXL kfifo. Enqueues a CXL protocol error work
 * item and schedules the consumer workqueue. An uncorrectable error also
 * waits for the kfifo to drain so that CXL RAS handling completes before
 * AER recovery tears the device down; a correctable error is handled
 * asynchronously. Takes a reference on @pdev that the consumer releases
 * after handling.
 *
 * If no consumer is registered the error is logged and dropped. If the
 * kfifo is full, a correctable error is logged and dropped, while an
 * uncorrectable error panics because it cannot be safely discarded.
 */
void cxl_forward_error(struct pci_dev *pdev, struct aer_err_info *info)
{
	bool uncorrectable = info->severity != AER_CORRECTABLE;
	struct work_struct *work;
	void (*flush)(void) = NULL;

	struct cxl_proto_err_work_data wd = {
		.severity = info->severity,
		.pdev = pdev,
	};

	scoped_guard(rwsem_read, &cxl_proto_err_kfifo.rwsem) {
		work = cxl_proto_err_kfifo.work;
		if (!work) {
			dev_err_ratelimited(&pdev->dev, "AER-CXL kfifo reader not registered\n");
			return;
		}

		/*
		 * Take a ref so @pdev stays live while queued in the kfifo.
		 * The consumer (for_each_cxl_proto_err()) drops it after
		 * handling; on enqueue failure below we drop it here.
		 */
		pci_dev_get(pdev);

		/* Serialize concurrent kfifo writers: multiple AER threaded IRQs */
		if (!kfifo_in_spinlocked(&cxl_proto_err_kfifo.fifo, &wd, 1,
					 &cxl_proto_err_kfifo.fifo_lock)) {
			pci_dev_put(pdev);

			/*
			 * A dropped CXL.mem UCE may signal lost cache coherency
			 * over HDM memory in active use, so treat it like a
			 * confirmed UCE rather than a device-local error.
			 */
			if (uncorrectable)
				panic("CXL: dropped %s protocol error on %s\n",
				      info->severity == AER_FATAL ? "fatal" :
				      "non-fatal", dev_name(&pdev->dev));

			/*
			 * A CE is device-local and recoverable, so log and
			 * discard it. A CE storm can still fill the fifo and
			 * cause a later UCE to panic, which is the same
			 * conservative outcome as a confirmed UCE.
			 */
			dev_err_ratelimited(&pdev->dev,
					    "AER-CXL kfifo full, CE dropped\n");
			return;
		}

		/*
		 * Only a UCE must finish before AER recovery runs. The
		 * flush waits for one drain pass of the shared fifo, so a
		 * UCE can wait behind CEs already queued. The wait is
		 * bounded by the fifo depth, and a CE never waits at all.
		 */
		if (uncorrectable) {
			flush = cxl_proto_err_kfifo.flush;
			if (flush)
				atomic_inc(&cxl_proto_err_kfifo.flush_inflight);
		}

		schedule_work(work);
	}

	if (flush) {
		flush();
		if (atomic_dec_and_test(&cxl_proto_err_kfifo.flush_inflight))
			wake_up_var(&cxl_proto_err_kfifo.flush_inflight);
	}
}

void cxl_register_proto_err_work(struct work_struct *work,
				 void (*flush)(void))
{
	guard(rwsem_write)(&cxl_proto_err_kfifo.rwsem);

	/*
	 * Warn on double-registration to surface driver bugs (e.g. missing
	 * cxl_unregister_proto_err_work() on module exit)
	 */
	if (WARN(cxl_proto_err_kfifo.work,
		 "AER-CXL kfifo consumer already registered\n"))
		return;
	cxl_proto_err_kfifo.work = work;
	cxl_proto_err_kfifo.flush = flush;
}
EXPORT_SYMBOL_FOR_MODULES(cxl_register_proto_err_work, "cxl_core");

static struct work_struct *cancel_cxl_proto_err(void)
{
	struct work_struct *work;
	struct cxl_proto_err_work_data wd;

	guard(rwsem_write)(&cxl_proto_err_kfifo.rwsem);
	work = cxl_proto_err_kfifo.work;
	cxl_proto_err_kfifo.work = NULL;
	cxl_proto_err_kfifo.flush = NULL;

	/* rwsem_write excludes all producers; fifo_lock not needed */
	while (kfifo_get(&cxl_proto_err_kfifo.fifo, &wd)) {
		dev_err_ratelimited(&wd.pdev->dev,
				    "AER-CXL error report canceled\n");
		pci_dev_put(wd.pdev);
	}
	return work;
}

void cxl_unregister_proto_err_work(void)
{
	struct work_struct *work;

	lockdep_assert_not_held(&cxl_proto_err_kfifo.rwsem);

	work = cancel_cxl_proto_err();

	/*
	 * Producers snapshot flush under the read lock and drain outside it,
	 * so wait for any such drain to finish before cancelling the work.
	 */
	wait_var_event(&cxl_proto_err_kfifo.flush_inflight,
		       atomic_read(&cxl_proto_err_kfifo.flush_inflight) == 0);

	if (work)
		cancel_work_sync(work);
}
EXPORT_SYMBOL_FOR_MODULES(cxl_unregister_proto_err_work, "cxl_core");

/**
 * for_each_cxl_proto_err - Call a function for each kfifo work item
 * @wd: caller-provided work-data scratch buffer, populated per kfifo entry
 * @fn: callback invoked for each dequeued &struct cxl_proto_err_work_data
 *
 * Single-consumer invariant: this function is only called from the one
 * consumer work function registered with cxl_register_proto_err_work().
 *
 * Holds rwsem_read internally; fn() must not call
 * cxl_register_proto_err_work() or cxl_unregister_proto_err_work() (both take
 * the same rwsem for write), nor the producer flush/drain path
 * (cxl_forward_error()'s flush callback), which would re-enter this drain and
 * can block a pending rwsem writer.
 */
void for_each_cxl_proto_err(struct cxl_proto_err_work_data *wd,
			    cxl_proto_err_fn_t fn)
{
	guard(rwsem_read)(&cxl_proto_err_kfifo.rwsem);
	while (kfifo_get(&cxl_proto_err_kfifo.fifo, wd)) {
		fn(wd);

		/* Corresponding ref incr taken in cxl_forward_error() */
		pci_dev_put(wd->pdev);
	}
}
EXPORT_SYMBOL_FOR_MODULES(for_each_cxl_proto_err, "cxl_core");
