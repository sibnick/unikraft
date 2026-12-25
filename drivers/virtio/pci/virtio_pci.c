/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Authors: Sharan Santhanam <sharan.santhanam@neclab.eu>
 *
 * Copyright (c) 2018, NEC Europe Ltd., NEC Corporation. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the copyright holder nor the names of its
 *    contributors may be used to endorse or promote products derived from
 *    this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#include <uk/config.h>
#include <uk/arch/types.h>
#include <errno.h>
#include <uk/alloc.h>
#include <uk/print.h>
#include <uk/lcpu.h>
#include <uk/intctlr.h>
#include <uk/bus/pci.h>
#if CONFIG_LIBUKVMEM
#include <uk/vmem.h>
#elif CONFIG_LIBUKPAGING
#include <uk/paging.h>
#endif
#include <virtio/virtio_config.h>
#include <virtio/virtio_bus.h>
#include <virtio/virtqueue.h>
#include <virtio/virtio_pci.h>

#define VENDOR_QUMRANET_VIRTIO           (0x1AF4)
#define VIRTIO_PCI_MODERN_DEVICEID_START (0x1040)
#define VPCI_MAX_QUEUES                  (64)

static struct uk_alloc *a;

/**
 * The structure declares a pci device.
 */
struct virtio_pci_dev {
	/* Virtio Device */
	struct virtio_dev vdev;
	/* Pci base address (legacy I/O BAR0) */
	__u64 pci_base_addr;
	/* ISR Address Range (legacy) */
	__u64 pci_isr_addr;
	/* Pci device information */
	struct pci_device *pdev;
	/* Modern VirtIO 1.0 MMIO regions */
	__u8 is_modern;
	volatile __u8 *modern_common;
	volatile __u8 *modern_notify;
	volatile __u8 *modern_isr;
	volatile __u8 *modern_dev_cfg;
	__u32 notify_off_multiplier;
	volatile __u16 *notify_addr[VPCI_MAX_QUEUES];
};

/**
 * Fetch the virtio pci information from the virtio device.
 * @param vdev
 *	Reference to the virtio device.
 */
#define to_virtiopcidev(vdev) \
		__containerof(vdev, struct virtio_pci_dev, vdev)

/**
 * Static function declaration.
 */
static void vpci_legacy_pci_dev_reset(struct virtio_dev *vdev);
static int vpci_legacy_pci_config_set(struct virtio_dev *vdev, __u16 offset,
				      const void *buf, __u32 len);
static int vpci_legacy_pci_config_get(struct virtio_dev *vdev, __u16 offset,
				      void *buf, __u32 len, __u8 type_len);
static __u64 vpci_legacy_pci_features_get(struct virtio_dev *vdev);
static void vpci_legacy_pci_features_set(struct virtio_dev *vdev);
static int vpci_legacy_pci_vq_find(struct virtio_dev *vdev, __u16 num_vq,
				   __u16 *qdesc_size);
static void vpci_legacy_pci_status_set(struct virtio_dev *vdev, __u8 status);
static __u8 vpci_legacy_pci_status_get(struct virtio_dev *vdev);
static struct virtqueue *vpci_legacy_vq_setup(struct virtio_dev *vdev,
					      __u16 queue_id,
					      __u16 num_desc,
					      virtqueue_callback_t callback,
					      struct uk_alloc *a);
static void vpci_legacy_vq_release(struct virtio_dev *vdev,
		struct virtqueue *vq, struct uk_alloc *a);
static int virtio_pci_handle(void *arg);
static int vpci_legacy_notify(struct virtio_dev *vdev, __u16 queue_id);
static int virtio_pci_legacy_add_dev(struct pci_device *pci_dev,
				     struct virtio_pci_dev *vpci_dev);

/**
 * Configuration operations legacy PCI device.
 */
static struct virtio_config_ops vpci_legacy_ops = {
	.device_reset = vpci_legacy_pci_dev_reset,
	.config_get   = vpci_legacy_pci_config_get,
	.config_set   = vpci_legacy_pci_config_set,
	.features_get = vpci_legacy_pci_features_get,
	.features_set = vpci_legacy_pci_features_set,
	.status_get   = vpci_legacy_pci_status_get,
	.status_set   = vpci_legacy_pci_status_set,
	.vqs_find     = vpci_legacy_pci_vq_find,
	.vq_setup     = vpci_legacy_vq_setup,
	.vq_release   = vpci_legacy_vq_release,
};

static int vpci_legacy_notify(struct virtio_dev *vdev, __u16 queue_id)
{
	struct virtio_pci_dev *vpdev;

	UK_ASSERT(vdev);
	vpdev = to_virtiopcidev(vdev);
	virtio_cwrite16((void *)(unsigned long) vpdev->pci_base_addr,
			VIRTIO_PCI_QUEUE_NOTIFY, queue_id);

	return 0;
}

static int virtio_pci_handle(void *arg)
{
	struct virtio_pci_dev *d = (struct virtio_pci_dev *) arg;
	__u8 isr_status;
	struct virtqueue *vq;
	int rc = 0;

	UK_ASSERT(arg);

	/* Reading the isr status is used to acknowledge the interrupt */
	if (d->is_modern)
		isr_status = *d->modern_isr;
	else
		isr_status = virtio_cread8((void *)d->pci_isr_addr, 0);

	if (isr_status & VIRTIO_PCI_ISR_CONFIG) {
		/* We don't support configuration interrupt on the device */
		uk_pr_warn_isr("Unsupported config change interrupt received on virtio-pci device %p\n",
			       d);
	}

	if (isr_status & VIRTIO_PCI_ISR_HAS_INTR)
		UK_TAILQ_FOREACH(vq, &d->vdev.vqs, next)
			rc |= virtqueue_ring_interrupt(vq);

	return rc;
}

static struct virtqueue *vpci_legacy_vq_setup(struct virtio_dev *vdev,
					      __u16 queue_id,
					      __u16 num_desc,
					      virtqueue_callback_t callback,
					      struct uk_alloc *a)
{
	struct virtio_pci_dev *vpdev = NULL;
	struct virtqueue *vq;
	__paddr_t addr;
	long flags;

	UK_ASSERT(vdev != NULL);

	vpdev = to_virtiopcidev(vdev);
	vq = virtqueue_create(queue_id, num_desc, VIRTIO_PCI_VRING_ALIGN,
			      callback, vpci_legacy_notify, vdev, a);
	if (PTRISERR(vq)) {
		uk_pr_err("Failed to create the virtqueue: %d\n",
			  PTR2ERR(vq));
		goto err_exit;
	}

	/* Physical address of the queue */
	addr = virtqueue_physaddr(vq);
	/* Select the queue of interest */
	virtio_cwrite16((void *)(unsigned long)vpdev->pci_base_addr,
			VIRTIO_PCI_QUEUE_SEL, queue_id);
	virtio_cwrite32((void *)(unsigned long)vpdev->pci_base_addr,
			VIRTIO_PCI_QUEUE_PFN,
			addr >> VIRTIO_PCI_QUEUE_ADDR_SHIFT);

	flags = uk_lcpu_save_irqf();
	UK_TAILQ_INSERT_TAIL(&vpdev->vdev.vqs, vq, next);
	uk_lcpu_restore_irqf(flags);

err_exit:
	return vq;
}

static void vpci_legacy_vq_release(struct virtio_dev *vdev,
		struct virtqueue *vq, struct uk_alloc *a)
{
	struct virtio_pci_dev *vpdev = NULL;
	long flags;

	UK_ASSERT(vq != NULL);
	UK_ASSERT(a != NULL);
	vpdev = to_virtiopcidev(vdev);

	/* Select and deactivate the queue */
	virtio_cwrite16((void *)(unsigned long)vpdev->pci_base_addr,
			VIRTIO_PCI_QUEUE_SEL, vq->queue_id);
	virtio_cwrite32((void *)(unsigned long)vpdev->pci_base_addr,
			VIRTIO_PCI_QUEUE_PFN, 0);

	flags = uk_lcpu_save_irqf();
	UK_TAILQ_REMOVE(&vpdev->vdev.vqs, vq, next);
	uk_lcpu_restore_irqf(flags);

	virtqueue_destroy(VIRTIO_PCI_VRING_ALIGN, vq, a);
}

static int vpci_legacy_pci_vq_find(struct virtio_dev *vdev, __u16 num_vqs,
				   __u16 *qdesc_size)
{
	struct virtio_pci_dev *vpdev = NULL;
	int vq_cnt = 0, i = 0, rc = 0;

	UK_ASSERT(vdev);
	vpdev = to_virtiopcidev(vdev);

	/* Registering the interrupt for the queue */
	rc = uk_intctlr_irq_register(vpdev->pdev->irq, virtio_pci_handle,
				     vpdev);
	if (rc != 0) {
		uk_pr_err("Failed to register the interrupt\n");
		return rc;
	}

	for (i = 0; i < num_vqs; i++) {
		virtio_cwrite16((void *) (unsigned long)vpdev->pci_base_addr,
				VIRTIO_PCI_QUEUE_SEL, i);
		qdesc_size[i] = virtio_cread16(
				(void *) (unsigned long)vpdev->pci_base_addr,
				VIRTIO_PCI_QUEUE_SIZE);
		if (unlikely(!qdesc_size[i])) {
			uk_pr_err("Virtqueue %d not available\n", i);
			continue;
		}
		vq_cnt++;
	}
	return vq_cnt;
}

static int vpci_legacy_pci_config_set(struct virtio_dev *vdev, __u16 offset,
				      const void *buf, __u32 len)
{
	struct virtio_pci_dev *vpdev = NULL;

	UK_ASSERT(vdev);
	vpdev = to_virtiopcidev(vdev);

	virtio_cwrite_bytes((void *)(unsigned long)vpdev->pci_base_addr,
			    VIRTIO_PCI_CONFIG_OFF + offset, buf, len, 1);

	return 0;
}

static int vpci_legacy_pci_config_get(struct virtio_dev *vdev, __u16 offset,
				      void *buf, __u32 len, __u8 type_len)
{
	struct virtio_pci_dev *vpdev = NULL;
	int rc = 0;

	UK_ASSERT(vdev);
	vpdev = to_virtiopcidev(vdev);

	/* Reading an entity less than 4 bytes are atomic */
	if (type_len == len && type_len <= 4) {
		virtio_cread_bytes(
				(void *) (unsigned long)vpdev->pci_base_addr,
				VIRTIO_PCI_CONFIG_OFF + offset, buf, len,
				type_len);
	} else {
		__u32 len_bytes;

		if (__builtin_umul_overflow(len, type_len, &len_bytes))
			return -EFAULT;

		rc = virtio_cread_bytes_many(
				(void *) (unsigned long)vpdev->pci_base_addr,
				VIRTIO_PCI_CONFIG_OFF + offset,	buf, len_bytes);
		if (unlikely(rc != (int) len_bytes))
			return -EFAULT;
	}

	return 0;
}

static __u8 vpci_legacy_pci_status_get(struct virtio_dev *vdev)
{
	struct virtio_pci_dev *vpdev = NULL;

	UK_ASSERT(vdev);
	vpdev = to_virtiopcidev(vdev);
	return virtio_cread8((void *) (unsigned long) vpdev->pci_base_addr,
			     VIRTIO_PCI_STATUS);
}

static void vpci_legacy_pci_status_set(struct virtio_dev *vdev, __u8 status)
{
	struct virtio_pci_dev *vpdev = NULL;
	__u8 curr_status = 0;

	/* Reset should be performed using the reset interface */
	UK_ASSERT(vdev || status != VIRTIO_CONFIG_STATUS_RESET);

	vpdev = to_virtiopcidev(vdev);
	curr_status = vpci_legacy_pci_status_get(vdev);
	status |= curr_status;
	virtio_cwrite8((void *)(unsigned long) vpdev->pci_base_addr,
		       VIRTIO_PCI_STATUS, status);
}

static void vpci_legacy_pci_dev_reset(struct virtio_dev *vdev)
{
	struct virtio_pci_dev *vpdev = NULL;
	__u8 status;

	UK_ASSERT(vdev);

	vpdev = to_virtiopcidev(vdev);
	/**
	 * Resetting the device.
	 */
	virtio_cwrite8((void *) (unsigned long)vpdev->pci_base_addr,
		       VIRTIO_PCI_STATUS, VIRTIO_CONFIG_STATUS_RESET);
	/**
	 * Waiting for the resetting the device. Find a better way
	 * of doing this instead of repeating register read.
	 *
	 * NOTE! Spec (4.1.4.3.2)
	 * Need to check if we have to wait for the reset to happen.
	 */
	do {
		status = virtio_cread8(
				(void *)(unsigned long)vpdev->pci_base_addr,
				VIRTIO_PCI_STATUS);
	} while (status != VIRTIO_CONFIG_STATUS_RESET);
}

static __u64 vpci_legacy_pci_features_get(struct virtio_dev *vdev)
{
	struct virtio_pci_dev *vpdev = NULL;
	__u64  features;

	UK_ASSERT(vdev);

	vpdev = to_virtiopcidev(vdev);
	features = virtio_cread32((void *) (unsigned long)vpdev->pci_base_addr,
				  VIRTIO_PCI_HOST_FEATURES);
	return features;
}

static void vpci_legacy_pci_features_set(struct virtio_dev *vdev)
{
	struct virtio_pci_dev *vpdev = NULL;

	UK_ASSERT(vdev);

	vpdev = to_virtiopcidev(vdev);

	/* Mask out features not supported by the virtqueue driver */
	vdev->features = virtqueue_feature_negotiate(vdev->features);

	virtio_cwrite32((void *) (unsigned long)vpdev->pci_base_addr,
			VIRTIO_PCI_GUEST_FEATURES, (__u32)vdev->features);
}

static int virtio_pci_legacy_add_dev(struct pci_device *pci_dev,
				     struct virtio_pci_dev *vpci_dev)
{
	/* Check the valid range of the virtio legacy device */
	if (pci_dev->id.device_id < 0x1000 || pci_dev->id.device_id > 0x103f) {
		uk_pr_err("Invalid Virtio Devices %04x\n",
			  pci_dev->id.device_id);
		return -EINVAL;
	}

	vpci_dev->pci_isr_addr = vpci_dev->pci_base_addr + VIRTIO_PCI_ISR;

	/* Setting the configuration operation */
	vpci_dev->vdev.cops = &vpci_legacy_ops;

	uk_pr_info("Added virtio-pci device %04x\n",
		   pci_dev->id.device_id);
	uk_pr_info("Added virtio-pci subsystem_device_id %04x\n",
		   pci_dev->id.subsystem_device_id);

	/* Mapping the virtio device identifier */
	vpci_dev->vdev.id.virtio_device_id = pci_dev->id.subsystem_device_id;
	return 0;
}

/* --- Modern VirtIO 1.0 PCI transport (spec 4.1.4) --- */

static inline __u8 vpci_mread8(volatile __u8 *base, __u32 off)
{
	return *(volatile __u8 *)(base + off);
}

static inline __u16 vpci_mread16(volatile __u8 *base, __u32 off)
{
	return *(volatile __u16 *)(base + off);
}

static inline __u32 vpci_mread32(volatile __u8 *base, __u32 off)
{
	return *(volatile __u32 *)(base + off);
}

static inline void vpci_mwrite8(volatile __u8 *base, __u32 off, __u8 v)
{
	*(volatile __u8 *)(base + off) = v;
}

static inline void vpci_mwrite16(volatile __u8 *base, __u32 off, __u16 v)
{
	*(volatile __u16 *)(base + off) = v;
}

static inline void vpci_mwrite32(volatile __u8 *base, __u32 off, __u32 v)
{
	*(volatile __u32 *)(base + off) = v;
}

#if !CONFIG_LIBUKVMEM && CONFIG_LIBUKPAGING
static int vpci_mmio_mapx_apply(struct uk_pagetable *pt __unused,
				__vaddr_t vaddr __unused,
				__vaddr_t pt_vaddr __unused,
				unsigned int level __unused,
				__pte_t *pte __unused,
				void *ctx __unused)
{
	return 0;
}

static const struct uk_paging_page_mapx vpci_mmio_mapx = {
	vpci_mmio_mapx_apply, NULL
};
#endif

static volatile __u8 *vpci_map_mmio(__paddr_t phys, __sz size, const char *name)
{
	if (!size)
		size = 0x1000;
#if CONFIG_LIBUKVMEM
	__vaddr_t vaddr = UK_PAGING_VADDR_ANY;
	__paddr_t paddr_aligned = UK_PAGING_PAGE_ALIGN_DOWN(phys);
	__sz offset = phys - paddr_aligned;
	__sz len = UK_PAGING_PAGE_ALIGN_UP(size + offset);
	int rc;

	rc = uk_vma_map_dma(uk_vas_get_active(), &vaddr, len,
			    UK_PAGING_PAGE_ATTR_PROT_RW, UK_VMA_MAP_POPULATE,
			    name, paddr_aligned);
	if (rc != 0) {
		uk_pr_err("virtio-pci: map %s failed: paddr=0x%lx len=0x%lx (%d)\n",
			  name, (unsigned long)paddr_aligned,
			  (unsigned long)len, rc);
		return NULL;
	}
	return (volatile __u8 *)(vaddr + offset);
#elif CONFIG_LIBUKPAGING
	__paddr_t paddr_aligned = UK_PAGING_PAGE_ALIGN_DOWN(phys);
	__sz offset = phys - paddr_aligned;
	__sz len = UK_PAGING_PAGE_ALIGN_UP(size + offset);
	struct uk_pagetable *pt = uk_paging_pt_get_active();
	int rc;

	(void)name;
	rc = uk_paging_page_mapx(pt, (__vaddr_t)paddr_aligned, paddr_aligned,
				 len >> UK_PAGING_PAGE_SHIFT,
				 UK_PAGING_PAGE_ATTR_PROT_RW, 0,
				 &vpci_mmio_mapx);
	if (rc != 0) {
		uk_pr_err("virtio-pci: page_mapx failed: paddr=0x%lx (%d)\n",
			  (unsigned long)paddr_aligned, rc);
		return NULL;
	}
	return (volatile __u8 *)(paddr_aligned + offset);
#else
	(void)name;
	return (volatile __u8 *)(unsigned long)phys;
#endif
}

static int vpci_modern_notify(struct virtio_dev *vdev, __u16 queue_id)
{
	struct virtio_pci_dev *vpdev = to_virtiopcidev(vdev);

	if (likely(queue_id < VPCI_MAX_QUEUES && vpdev->notify_addr[queue_id]))
		*vpdev->notify_addr[queue_id] = queue_id;
	else
		vpci_mwrite16(vpdev->modern_notify,
			      (__u32)queue_id * vpdev->notify_off_multiplier,
			      queue_id);
	return 0;
}

static __u8 vpci_modern_status_get(struct virtio_dev *vdev)
{
	struct virtio_pci_dev *vpdev = to_virtiopcidev(vdev);

	return vpci_mread8(vpdev->modern_common, VIRTIO_PCI_COMMON_STATUS);
}

static void vpci_modern_status_set(struct virtio_dev *vdev, __u8 status)
{
	struct virtio_pci_dev *vpdev = to_virtiopcidev(vdev);
	__u8 curr = vpci_modern_status_get(vdev);

	vpci_mwrite8(vpdev->modern_common, VIRTIO_PCI_COMMON_STATUS,
		     curr | status);
}

static void vpci_modern_dev_reset(struct virtio_dev *vdev)
{
	struct virtio_pci_dev *vpdev = to_virtiopcidev(vdev);

	vpci_mwrite8(vpdev->modern_common, VIRTIO_PCI_COMMON_STATUS,
		     VIRTIO_CONFIG_STATUS_RESET);
	while (vpci_mread8(vpdev->modern_common, VIRTIO_PCI_COMMON_STATUS) !=
	       VIRTIO_CONFIG_STATUS_RESET)
		;
}

static __u64 vpci_modern_features_get(struct virtio_dev *vdev)
{
	struct virtio_pci_dev *vpdev = to_virtiopcidev(vdev);
	__u32 lo, hi;

	vpci_mwrite32(vpdev->modern_common, VIRTIO_PCI_COMMON_DFSELECT, 0);
	lo = vpci_mread32(vpdev->modern_common, VIRTIO_PCI_COMMON_DF);
	vpci_mwrite32(vpdev->modern_common, VIRTIO_PCI_COMMON_DFSELECT, 1);
	hi = vpci_mread32(vpdev->modern_common, VIRTIO_PCI_COMMON_DF);
	return ((__u64)hi << 32) | (__u64)lo;
}

static void vpci_modern_features_set(struct virtio_dev *vdev)
{
	struct virtio_pci_dev *vpdev = to_virtiopcidev(vdev);

	vdev->features = virtqueue_feature_negotiate(vdev->features);
	vpci_mwrite32(vpdev->modern_common, VIRTIO_PCI_COMMON_GFSELECT, 0);
	vpci_mwrite32(vpdev->modern_common, VIRTIO_PCI_COMMON_GF,
		      (__u32)vdev->features);
	vpci_mwrite32(vpdev->modern_common, VIRTIO_PCI_COMMON_GFSELECT, 1);
	vpci_mwrite32(vpdev->modern_common, VIRTIO_PCI_COMMON_GF,
		      (__u32)(vdev->features >> 32));
	vpci_modern_status_set(vdev, VIRTIO_PCI_STATUS_FEATURES_OK);
	if (!(vpci_modern_status_get(vdev) & VIRTIO_PCI_STATUS_FEATURES_OK))
		uk_pr_err("virtio-pci: modern device rejected FEATURES_OK\n");
}

static int vpci_modern_config_get(struct virtio_dev *vdev, __u16 offset,
				  void *buf, __u32 len, __u8 type_len)
{
	struct virtio_pci_dev *vpdev = to_virtiopcidev(vdev);
	__u32 total, i;
	__u8 *dst = (__u8 *)buf;

	if (!vpdev->modern_dev_cfg)
		return -ENOTSUP;

	if (type_len == len && type_len == 1) {
		*dst = vpci_mread8(vpdev->modern_dev_cfg, offset);
		return 0;
	} else if (type_len == len && type_len == 2) {
		*(__u16 *)buf = vpci_mread16(vpdev->modern_dev_cfg, offset);
		return 0;
	} else if (type_len == len && type_len == 4) {
		*(__u32 *)buf = vpci_mread32(vpdev->modern_dev_cfg, offset);
		return 0;
	}

	if (__builtin_umul_overflow(len, type_len, &total))
		return -EFAULT;
	for (i = 0; i < total; i++)
		dst[i] = vpci_mread8(vpdev->modern_dev_cfg, offset + i);
	return 0;
}

static int vpci_modern_config_set(struct virtio_dev *vdev, __u16 offset,
				  const void *buf, __u32 len)
{
	struct virtio_pci_dev *vpdev = to_virtiopcidev(vdev);
	const __u8 *src = (const __u8 *)buf;
	__u32 i;

	if (!vpdev->modern_dev_cfg)
		return -ENOTSUP;
	for (i = 0; i < len; i++)
		vpci_mwrite8(vpdev->modern_dev_cfg, offset + i, src[i]);
	return 0;
}

static int vpci_modern_vq_find(struct virtio_dev *vdev, __u16 num_vqs,
			       __u16 *qdesc_size)
{
	struct virtio_pci_dev *vpdev = to_virtiopcidev(vdev);
	int vq_cnt = 0, i, rc;

	rc = uk_intctlr_irq_register(vpdev->pdev->irq, virtio_pci_handle,
				     vpdev);
	if (rc != 0) {
		uk_pr_err("Failed to register modern virtio-pci interrupt\n");
		return rc;
	}

	for (i = 0; i < num_vqs; i++) {
		vpci_mwrite16(vpdev->modern_common, VIRTIO_PCI_COMMON_Q_SELECT,
			      (__u16)i);
		qdesc_size[i] = vpci_mread16(vpdev->modern_common,
					     VIRTIO_PCI_COMMON_Q_SIZE);
		if (unlikely(!qdesc_size[i])) {
			uk_pr_err("Modern virtqueue %d not available\n", i);
			continue;
		}
		vq_cnt++;
	}
	return vq_cnt;
}

static struct virtqueue *vpci_modern_vq_setup(struct virtio_dev *vdev,
					      __u16 queue_id,
					      __u16 num_desc,
					      virtqueue_callback_t callback,
					      struct uk_alloc *alloc)
{
	struct virtio_pci_dev *vpdev = to_virtiopcidev(vdev);
	struct virtqueue *vq;
	__u64 addr;
	__u16 noff;
	long flags;

	vq = virtqueue_create(queue_id, num_desc, VIRTIO_PCI_VRING_ALIGN,
			      callback, vpci_modern_notify, vdev, alloc);
	if (PTRISERR(vq)) {
		uk_pr_err("Failed to create modern virtqueue: %d\n",
			  PTR2ERR(vq));
		return vq;
	}

	vpci_mwrite16(vpdev->modern_common, VIRTIO_PCI_COMMON_Q_SELECT,
		      queue_id);
	vpci_mwrite16(vpdev->modern_common, VIRTIO_PCI_COMMON_Q_SIZE,
		      num_desc);
	vpci_mwrite16(vpdev->modern_common, VIRTIO_PCI_COMMON_Q_MSIX,
		      VIRTIO_MSI_NO_VECTOR);

	addr = virtqueue_physaddr(vq);
	vpci_mwrite32(vpdev->modern_common, VIRTIO_PCI_COMMON_Q_DESCLO,
		      (__u32)addr);
	vpci_mwrite32(vpdev->modern_common, VIRTIO_PCI_COMMON_Q_DESCHI,
		      (__u32)(addr >> 32));

	addr = virtqueue_get_avail_addr(vq);
	vpci_mwrite32(vpdev->modern_common, VIRTIO_PCI_COMMON_Q_AVAILLO,
		      (__u32)addr);
	vpci_mwrite32(vpdev->modern_common, VIRTIO_PCI_COMMON_Q_AVAILHI,
		      (__u32)(addr >> 32));

	addr = virtqueue_get_used_addr(vq);
	vpci_mwrite32(vpdev->modern_common, VIRTIO_PCI_COMMON_Q_USEDLO,
		      (__u32)addr);
	vpci_mwrite32(vpdev->modern_common, VIRTIO_PCI_COMMON_Q_USEDHI,
		      (__u32)(addr >> 32));

	noff = vpci_mread16(vpdev->modern_common, VIRTIO_PCI_COMMON_Q_NOFF);
	if (queue_id < VPCI_MAX_QUEUES)
		vpdev->notify_addr[queue_id] = (volatile __u16 *)(
			vpdev->modern_notify +
			(__sz)noff * vpdev->notify_off_multiplier);

	vpci_mwrite16(vpdev->modern_common, VIRTIO_PCI_COMMON_Q_ENABLE, 1);

	flags = uk_lcpu_save_irqf();
	UK_TAILQ_INSERT_TAIL(&vpdev->vdev.vqs, vq, next);
	uk_lcpu_restore_irqf(flags);
	return vq;
}

static void vpci_modern_vq_release(struct virtio_dev *vdev,
				   struct virtqueue *vq,
				   struct uk_alloc *alloc)
{
	struct virtio_pci_dev *vpdev = to_virtiopcidev(vdev);
	long flags;

	vpci_mwrite16(vpdev->modern_common, VIRTIO_PCI_COMMON_Q_SELECT,
		      vq->queue_id);
	vpci_mwrite16(vpdev->modern_common, VIRTIO_PCI_COMMON_Q_ENABLE, 0);

	flags = uk_lcpu_save_irqf();
	UK_TAILQ_REMOVE(&vpdev->vdev.vqs, vq, next);
	uk_lcpu_restore_irqf(flags);

	virtqueue_destroy(VIRTIO_PCI_VRING_ALIGN, vq, alloc);
}

static struct virtio_config_ops vpci_modern_ops = {
	.device_reset = vpci_modern_dev_reset,
	.config_get   = vpci_modern_config_get,
	.config_set   = vpci_modern_config_set,
	.features_get = vpci_modern_features_get,
	.features_set = vpci_modern_features_set,
	.status_get   = vpci_modern_status_get,
	.status_set   = vpci_modern_status_set,
	.vqs_find     = vpci_modern_vq_find,
	.vq_setup     = vpci_modern_vq_setup,
	.vq_release   = vpci_modern_vq_release,
};

struct vpci_cap_loc {
	__u8 found;
	__u8 bar;
	__u32 offset;
	__u32 length;
};

static int virtio_pci_modern_add_dev(struct pci_device *pci_dev,
				     struct virtio_pci_dev *vpci_dev)
{
	__u32 cmd_stat, cap_dword, bar_dword;
	__u8 cap_ptr;
	int guard = 0;
	struct vpci_cap_loc common = {0}, notify = {0}, isr = {0}, devcfg = {0};
	__u32 notify_mult = 0;
	__u64 bar_phys;

	if (pci_dev->id.device_id < 0x1000 || pci_dev->id.device_id > 0x107f)
		return -EINVAL;

	/* Check PCI status Capabilities List bit (bit 4 of status = bit 20). */
	cmd_stat = uk_pci_read_config32(&pci_dev->addr, 0x04);
	if (!(cmd_stat & (1U << 20)))
		return -ENOTSUP;

	cap_ptr = (__u8)(uk_pci_read_config32(&pci_dev->addr, 0x34) & 0xFCU);
	while (cap_ptr != 0 && guard++ < 48) {
		__u8 vndr, next, cfg_type, bar;
		__u32 off, len;

		cap_dword = uk_pci_read_config32(&pci_dev->addr, cap_ptr);
		vndr = (__u8)(cap_dword & 0xFFU);
		next = (__u8)((cap_dword >> 8) & 0xFCU);
		cfg_type = (__u8)((cap_dword >> 24) & 0xFFU);

		if (vndr == 0x09) {
			bar_dword = uk_pci_read_config32(&pci_dev->addr,
							 cap_ptr + 4);
			bar = (__u8)(bar_dword & 0xFFU);
			off = uk_pci_read_config32(&pci_dev->addr, cap_ptr + 8);
			len = uk_pci_read_config32(&pci_dev->addr, cap_ptr + 12);
			if (bar <= 5) {
				switch (cfg_type) {
				case VIRTIO_PCI_CAP_COMMON_CFG:
					if (!common.found) {
						common = (struct vpci_cap_loc){
							1, bar, off, len };
					}
					break;
				case VIRTIO_PCI_CAP_NOTIFY_CFG:
					if (!notify.found) {
						notify = (struct vpci_cap_loc){
							1, bar, off, len };
						notify_mult = uk_pci_read_config32(
							&pci_dev->addr,
							cap_ptr + 16);
					}
					break;
				case VIRTIO_PCI_CAP_ISR_CFG:
					if (!isr.found) {
						isr = (struct vpci_cap_loc){
							1, bar, off, len };
					}
					break;
				case VIRTIO_PCI_CAP_DEVICE_CFG:
					if (!devcfg.found) {
						devcfg = (struct vpci_cap_loc){
							1, bar, off, len };
					}
					break;
				default:
					break;
				}
			}
		}
		cap_ptr = next;
	}

	if (!common.found || !notify.found || !isr.found)
		return -ENOTSUP;

	/* Enable PCI Memory Space + Bus Master. */
	cmd_stat = (cmd_stat & 0xFFFFU) | 0x06U;
	uk_pci_write_config32(&pci_dev->addr, 0x04, cmd_stat);

	bar_phys = uk_pci_read_bar(&pci_dev->addr,
				   PCI_BASE_ADDRESS_0 + common.bar * 4);
	if (!bar_phys)
		return -EIO;
	vpci_dev->modern_common = vpci_map_mmio(bar_phys + common.offset,
						common.length,
						"vpci_common");
	if (!vpci_dev->modern_common)
		return -ENOMEM;

	bar_phys = uk_pci_read_bar(&pci_dev->addr,
				   PCI_BASE_ADDRESS_0 + notify.bar * 4);
	if (!bar_phys)
		return -EIO;
	vpci_dev->modern_notify = vpci_map_mmio(bar_phys + notify.offset,
						notify.length,
						"vpci_notify");
	if (!vpci_dev->modern_notify)
		return -ENOMEM;
	vpci_dev->notify_off_multiplier = notify_mult;

	bar_phys = uk_pci_read_bar(&pci_dev->addr,
				   PCI_BASE_ADDRESS_0 + isr.bar * 4);
	if (!bar_phys)
		return -EIO;
	vpci_dev->modern_isr = vpci_map_mmio(bar_phys + isr.offset,
					     isr.length,
					     "vpci_isr");
	if (!vpci_dev->modern_isr)
		return -ENOMEM;

	if (devcfg.found) {
		bar_phys = uk_pci_read_bar(&pci_dev->addr,
					   PCI_BASE_ADDRESS_0 + devcfg.bar * 4);
		if (bar_phys)
			vpci_dev->modern_dev_cfg = vpci_map_mmio(
				bar_phys + devcfg.offset, devcfg.length,
				"vpci_devcfg");
	}

	vpci_dev->is_modern = 1;
	vpci_dev->vdev.cops = &vpci_modern_ops;
	if (pci_dev->id.device_id >= VIRTIO_PCI_MODERN_DEVICEID_START)
		vpci_dev->vdev.id.virtio_device_id =
			pci_dev->id.device_id - VIRTIO_PCI_MODERN_DEVICEID_START;
	else
		vpci_dev->vdev.id.virtio_device_id =
			pci_dev->id.subsystem_device_id;

	uk_pr_info("Added modern virtio-pci 1.0 device %04x (virtio_id=%04x, notify_mult=%u)\n",
		   pci_dev->id.device_id, vpci_dev->vdev.id.virtio_device_id,
		   notify_mult);
	return 0;
}


static int virtio_pci_add_dev(struct pci_device *pci_dev)
{
	struct virtio_pci_dev *vpci_dev = NULL;
	int rc = 0;

	UK_ASSERT(pci_dev != NULL);

	vpci_dev = uk_calloc(a, 1, sizeof(*vpci_dev));
	if (!vpci_dev) {
		uk_pr_err("Failed to allocate virtio-pci device\n");
		return -ENOMEM;
	}

	/* Fetch PCI Device information */
	vpci_dev->pdev = pci_dev;
	vpci_dev->pci_base_addr = pci_dev->base;

	/* Prefer Modern VirtIO 1.0 PCI; fall back to legacy if unavailable. */
	rc = virtio_pci_modern_add_dev(pci_dev, vpci_dev);
	if (rc != 0) {
		rc = virtio_pci_legacy_add_dev(pci_dev, vpci_dev);
		if (rc != 0) {
			uk_pr_err("Failed to probe pci device: %d\n", rc);
			goto free_pci_dev;
		}
	}

	rc = virtio_bus_register_device(&vpci_dev->vdev);
	if (rc != 0) {
		uk_pr_err("Failed to register the virtio device: %d\n", rc);
		goto free_pci_dev;
	}

exit:
	return rc;

free_pci_dev:
	uk_free(a, vpci_dev);
	goto exit;
}

static int virtio_pci_drv_init(struct uk_alloc *drv_allocator)
{
	/* driver initialization */
	if (!drv_allocator)
		return -EINVAL;

	a = drv_allocator;
	return 0;
}

static const struct pci_device_id virtio_pci_ids[] = {
	{PCI_DEVICE_ID(VENDOR_QUMRANET_VIRTIO, PCI_ANY_ID)},
	/* End of Driver List */
	{PCI_ANY_DEVICE_ID},
};

static struct pci_driver virtio_pci_drv = {
	.device_ids = virtio_pci_ids,
	.init = virtio_pci_drv_init,
	.add_dev = virtio_pci_add_dev
};
PCI_REGISTER_DRIVER(&virtio_pci_drv);
