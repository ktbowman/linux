/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Interface between the PCIe AER core (aer.c) and the CXL protocol error
 * handlers.
 *
 * Copyright (C) 2026 Advanced Micro Devices, Inc.
 */

#ifndef _AER_CXL_H_
#define _AER_CXL_H_

#include <linux/pci.h>

struct aer_err_info;

#ifdef CONFIG_CXL_RAS
bool is_aer_internal_error(struct aer_err_info *info);
void cxl_rch_handle_error(struct pci_dev *dev, struct aer_err_info *info);
bool is_cxl_error(struct pci_dev *pdev, struct aer_err_info *info);
void cxl_forward_error(struct pci_dev *pdev, struct aer_err_info *info);
int cxl_enroll_rcec(struct pci_dev *rcec);
void cxl_unenroll_rcec_all(void);
bool is_cxl_enrolled_rcec(struct pci_dev *pdev);
#else
static inline bool is_aer_internal_error(struct aer_err_info *info) { return false; }
static inline void cxl_rch_handle_error(struct pci_dev *dev, struct aer_err_info *info) { }
static inline bool is_cxl_error(struct pci_dev *pdev, struct aer_err_info *info) { return false; }
static inline void cxl_forward_error(struct pci_dev *pdev, struct aer_err_info *info) { }
static inline int cxl_enroll_rcec(struct pci_dev *rcec) { return 0; }
static inline void cxl_unenroll_rcec_all(void) { }
static inline bool is_cxl_enrolled_rcec(struct pci_dev *pdev) { return false; }
#endif /* CONFIG_CXL_RAS */
#endif /* _AER_CXL_H_ */
