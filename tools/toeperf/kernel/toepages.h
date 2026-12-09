/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * toepages -- a tmpfs file's own pages, for a DMA master to fill.
 *
 * Open /dev/toepages (CAP_SYS_RAWIO).  TOEPAGES_GET takes a range of a tmpfs
 * file open for writing, makes sure every page of it exists, WITHOUT clearing
 * the new ones, holds them, and returns their page frame numbers.  The device
 * then writes the pages behind the kernel's back.  TOEPAGES_DONE says how many
 * bytes, counted from the start of the range, now hold data: those become the
 * file's contents (the file grows to cover them, the rest of the last page is
 * cleared), every page of the range past them is taken out of the file again,
 * and the hold ends.  Closing the device without TOEPAGES_DONE is
 * TOEPAGES_DONE with 0 bytes.
 *
 * One range is held at a time per open of the device.
 */
#ifndef _UAPI_LINUX_TOEPAGES_H
#define _UAPI_LINUX_TOEPAGES_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define TOEPAGES_MAX 4096               /* pages in one range */

struct toepages_get {
	__s32 fd;                       /* the file */
	__u32 count;                    /* pages */
	__u64 offset;                   /* of the first page in the file, bytes */
	__u64 pfns;                     /* out: __u32[count] */
};

#define TOEPAGES_GET   _IOW('T', 0xE0, struct toepages_get)
#define TOEPAGES_DONE  _IOW('T', 0xE1, __u64)
/* Make memory and the CPU's caches agree (see toepages.c); GET does it too. */
#define TOEPAGES_SCRUB _IO('T', 0xE2)

#ifdef __KERNEL__
struct inode;
struct folio;
/* mm/shmem.c (toepages_shmem.c) */
int shmem_add_new_folios(struct inode *inode, pgoff_t index, unsigned int nr, struct folio **folios);
#endif

#endif
