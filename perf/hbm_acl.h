/*
 * Optional Ascend ACL helpers for physical-machine HBM buffers.
 * Resolved at runtime via dlopen("libascendcl.so") so the benches still
 * build on VMs without the Ascend toolkit.
 *
 * Call xds_hbm_init() before any other xds_hbm_* function. Call
 * xds_hbm_fini() after all HBM buffers are freed. Calls may be nested: the
 * ACL library initializes on the first init and finalizes on the last fini.
 */
#ifndef XDS_HBM_ACL_H
#define XDS_HBM_ACL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Match aclrtMemMallocPolicy in CANN acl_rt.h */
enum xds_acl_malloc_policy {
	XDS_ACL_MEM_MALLOC_HUGE_FIRST = 0,
	XDS_ACL_MEM_MALLOC_HUGE_ONLY = 1,
	XDS_ACL_MEM_MALLOC_NORMAL_ONLY = 2,
	XDS_ACL_MEM_MALLOC_HUGE_FIRST_P2P = 3,
	XDS_ACL_MEM_MALLOC_HUGE_ONLY_P2P = 4,
};

struct xds_hbm_buf {
	void *addr;
	size_t size;
	int device_id;
	bool active;
};

/*
 * A group of independently allocated device buffers on one device. Each
 * buffer is a separate aclrtMalloc() call, so the VAs are separate ranges
 * unless the allocator happens to place them next to each other.
 */
struct xds_hbm_set {
	void **addrs;			/* nr entries, owned by the set */
	size_t size;			/* bytes per buffer */
	unsigned int nr;		/* buffer count */
	int device_id;
	bool active;
};

int xds_hbm_init(void);
void xds_hbm_fini(void);

/* Returns 0 on success, negative errno-style or positive ACL error. */
int xds_hbm_alloc(struct xds_hbm_buf *buf, int device_id, size_t size,
		  int malloc_policy);
void xds_hbm_free(struct xds_hbm_buf *buf);

/*
 * Allocate @nr separate buffers of @size bytes each on one device. The set
 * shares one device selection, so do not mix it with another device-selected
 * allocation in the same process. On failure the partially allocated set is
 * released and all addresses are NULL. Free with xds_hbm_free_set().
 */
int xds_hbm_alloc_set(struct xds_hbm_set *set, int device_id, size_t size,
		      unsigned int nr, int malloc_policy);
void xds_hbm_free_set(struct xds_hbm_set *set);

/* Query the ACL device count. Requires xds_hbm_init(). */
int xds_hbm_get_device_count(uint32_t *count);

/* Fill an active device buffer allocated with xds_hbm_alloc(). */
int xds_hbm_memset(void *device, int32_t value, size_t n);

/*
 * Copy @n bytes between host memory and device HBM.
 * Requires an active xds_hbm_alloc on the same device
 * (set_device still in effect).
 */
int xds_hbm_memcpy_d2h(void *host, const void *device, size_t n);
int xds_hbm_memcpy_h2d(void *device, const void *host, size_t n);

#endif /* XDS_HBM_ACL_H */
