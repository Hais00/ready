/* SPDX-License-Identifier: GPL-2.0-only
 * The LKL arch default expects a PCI device. The two Linux software
 * devices in this fixture have no PCI function. Bind ops only to them.
 * Admission, charging and release run outside the single Linux CPU. */
#include <linux/dma-map-ops.h>
#include <linux/scatterlist.h>
#include <linux/list.h>
#include <linux/slab.h>
#include "LabDMA.h"

struct lab_record {
    struct list_head entry;
    struct scatterlist *list;
    struct rk_lab_note *note;
};
static LIST_HEAD(active);
static DEFINE_SPINLOCK(records_lock);

static int map_one(struct device *device, struct scatterlist *sg, int n,
                   enum dma_data_direction dir, unsigned long attrs)
{
    struct rk_lab_note *note = rk_lab_pending();
    if (!note || !note->key || n != 1 || !sg || sg->offset ||
        sg->length != PAGE_SIZE || !sg_page(sg)) return -EIO;
    struct lab_record *record = kmalloc(sizeof(*record), GFP_ATOMIC);
    if (!record) return -ENOMEM;
    unsigned int expected = 0;
    if (!__atomic_compare_exchange_n(&note->state, &expected, 1, false,
                                      __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        kfree(record);
        return -EIO;
    }
    record->list = sg;
    record->note = note;
    sg_dma_address(sg) = note->key;
    sg_dma_len(sg) = PAGE_SIZE;
    spin_lock(&records_lock);
    list_add(&record->entry, &active);
    spin_unlock(&records_lock);
    return 1;
}

static void unmap_one(struct device *device, struct scatterlist *sg, int n,
                      enum dma_data_direction dir, unsigned long attrs)
{
    struct lab_record *record;
    spin_lock(&records_lock);
    list_for_each_entry(record, &active, entry) {
        if (n != 1 || record->list != sg || record->note->key != sg_dma_address(sg)) continue;
        list_del(&record->entry);
        spin_unlock(&records_lock);
        __atomic_store_n(&record->note->state, 2, __ATOMIC_RELEASE);
        kfree(record);
        return;
    }
    spin_unlock(&records_lock);
    /* A missing record leaves the actual reservation charged. */
    WARN_ON_ONCE(1);
}

static const struct dma_map_ops software_ops = {
    .map_sg = map_one,
    .unmap_sg = unmap_one,
};

void rk_bind_software_dma(struct device *device)
{
    set_dma_ops(device, &software_ops);
}
