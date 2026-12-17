#define _GNU_SOURCE
#include "hbm_acl.h"

#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int (*acl_init_fn)(const char *);
typedef int (*acl_finalize_fn)(void);
typedef int (*aclrt_set_device_fn)(int);
typedef int (*aclrt_reset_device_fn)(int);
typedef int (*aclrt_get_device_count_fn)(uint32_t *);
typedef int (*aclrt_malloc_fn)(void **, size_t, int);
typedef int (*aclrt_free_fn)(void *);
typedef int (*aclrt_memset_fn)(void *, size_t, int32_t, size_t);
/* aclrtMemcpy(dst, destMax, src, count, kind) — kind 2 = DEVICE_TO_HOST */
typedef int (*aclrt_memcpy_fn)(void *, size_t, const void *, size_t, int);

enum {
	XDS_ACL_MEMCPY_HOST_TO_DEVICE = 1,
	XDS_ACL_MEMCPY_DEVICE_TO_HOST = 2,
};

struct acl_api {
	void *handle;
	acl_init_fn init;
	acl_finalize_fn finalize;
	aclrt_set_device_fn set_device;
	aclrt_reset_device_fn reset_device;
	aclrt_get_device_count_fn get_device_count;
	aclrt_malloc_fn malloc;
	aclrt_free_fn free;
	aclrt_memset_fn memset;
	aclrt_memcpy_fn memcpy;
};

static struct acl_api g_acl;
static unsigned int g_acl_refs;

static int acl_open(void)
{
	const char *path;
	char errbuf[256];

	if (g_acl.handle)
		return 0;

	path = getenv("ASCEND_ACL_LIB");
	if (!path || !*path)
		path = "libascendcl.so";
	g_acl.handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
	if (!g_acl.handle) {
		snprintf(errbuf, sizeof(errbuf), "%s", dlerror());
		fprintf(stderr,
			"hbm_acl: dlopen(%s) failed: %s\n"
			"  Set ASCEND_ACL_LIB or source Ascend set_env.sh\n",
			path, errbuf);
		return -ENOENT;
	}

	g_acl.init = (acl_init_fn)dlsym(g_acl.handle, "aclInit");
	g_acl.finalize = (acl_finalize_fn)dlsym(g_acl.handle, "aclFinalize");
	g_acl.set_device = (aclrt_set_device_fn)dlsym(g_acl.handle, "aclrtSetDevice");
	g_acl.reset_device =
		(aclrt_reset_device_fn)dlsym(g_acl.handle, "aclrtResetDevice");
	g_acl.get_device_count =
		(aclrt_get_device_count_fn)dlsym(g_acl.handle, "aclrtGetDeviceCount");
	g_acl.malloc = (aclrt_malloc_fn)dlsym(g_acl.handle, "aclrtMalloc");
	g_acl.free = (aclrt_free_fn)dlsym(g_acl.handle, "aclrtFree");
	g_acl.memset = (aclrt_memset_fn)dlsym(g_acl.handle, "aclrtMemset");
	g_acl.memcpy = (aclrt_memcpy_fn)dlsym(g_acl.handle, "aclrtMemcpy");
	if (!g_acl.init || !g_acl.finalize || !g_acl.set_device ||
	    !g_acl.reset_device || !g_acl.get_device_count || !g_acl.malloc ||
	    !g_acl.free || !g_acl.memset || !g_acl.memcpy) {
		fprintf(stderr, "hbm_acl: missing Ascend symbols in %s\n", path);
		dlclose(g_acl.handle);
		memset(&g_acl, 0, sizeof(g_acl));
		return -ENOSYS;
	}
	return 0;
}

static void acl_close(void)
{
	if (!g_acl.handle)
		return;
	dlclose(g_acl.handle);
	memset(&g_acl, 0, sizeof(g_acl));
}

int xds_hbm_init(void)
{
	int ret;

	if (g_acl_refs) {
		g_acl_refs++;
		return 0;
	}

	ret = acl_open();
	if (ret)
		return ret;

	ret = g_acl.init(NULL);
	if (ret != 0 && ret != 100002) {
		/* ACL_ERROR_REPEAT_INITIALIZE is 100002; ignore it. */
		fprintf(stderr, "hbm_acl: aclInit failed: %d\n", ret);
		acl_close();
		return ret > 0 ? -EIO : ret;
	}

	g_acl_refs = 1;
	return 0;
}

void xds_hbm_fini(void)
{
	int ret;

	if (!g_acl_refs)
		return;
	if (--g_acl_refs)
		return;

	ret = g_acl.finalize();
	if (ret)
		fprintf(stderr, "hbm_acl: aclFinalize failed: %d\n", ret);
	acl_close();
}

int xds_hbm_get_device_count(uint32_t *count)
{
	int ret;

	if (!count)
		return -EINVAL;
	*count = 0;
	if (!g_acl_refs)
		return -ENODEV;

	ret = g_acl.get_device_count(count);
	if (ret != 0) {
		fprintf(stderr, "hbm_acl: aclrtGetDeviceCount failed: %d\n", ret);
		return ret > 0 ? -EIO : ret;
	}
	return 0;
}

int xds_hbm_alloc(struct xds_hbm_buf *buf, int device_id, size_t size,
		  int malloc_policy)
{
	void *addr = NULL;
	int ret;

	if (!buf || !size || device_id < 0)
		return -EINVAL;
	memset(buf, 0, sizeof(*buf));
	if (!g_acl_refs)
		return -ENODEV;

	ret = g_acl.set_device(device_id);
	if (ret != 0) {
		fprintf(stderr, "hbm_acl: aclrtSetDevice(%d) failed: %d\n",
			device_id, ret);
		return ret > 0 ? -ENODEV : ret;
	}

	ret = g_acl.malloc(&addr, size, malloc_policy);
	if (ret != 0 || !addr) {
		fprintf(stderr,
			"hbm_acl: aclrtMalloc(size=%zu policy=%d) failed: %d\n",
			size, malloc_policy, ret);
		g_acl.reset_device(device_id);
		return ret > 0 ? -ENOMEM : ret;
	}

	buf->addr = addr;
	buf->size = size;
	buf->device_id = device_id;
	buf->active = true;
	fprintf(stderr,
		"hbm_acl: device=%d HBM %zu bytes at %p (policy=%d)\n",
		device_id, size, addr, malloc_policy);
	return 0;
}

void xds_hbm_free(struct xds_hbm_buf *buf)
{
	if (!buf || !buf->active)
		return;
	if (g_acl.free && buf->addr)
		g_acl.free(buf->addr);
	if (g_acl.reset_device)
		g_acl.reset_device(buf->device_id);
	memset(buf, 0, sizeof(*buf));
}

int xds_hbm_memset(void *device, int32_t value, size_t n)
{
	int ret;

	if (!device || !n)
		return -EINVAL;
	if (!g_acl_refs || !g_acl.memset)
		return -ENODEV;

	ret = g_acl.memset(device, n, value, n);
	if (ret != 0) {
		fprintf(stderr,
			"hbm_acl: aclrtMemset(n=%zu, value=%d) failed: %d\n",
			n, value, ret);
		return ret > 0 ? -EIO : ret;
	}
	return 0;
}

static int xds_hbm_memcpy(void *dst, const void *src, size_t n, int kind, const char *name)
{
	int ret;

	if (!dst || !src || !n)
		return -EINVAL;
	if (!g_acl_refs || !g_acl.memcpy)
		return -ENODEV;

	ret = g_acl.memcpy(dst, n, src, n, kind);
	if (ret != 0) {
		fprintf(stderr, "hbm_acl: aclrtMemcpy %s (n=%zu) failed: %d\n", name, n, ret);
		return ret > 0 ? -EIO : ret;
	}
	return 0;
}

int xds_hbm_memcpy_d2h(void *host, const void *device, size_t n)
{
	return xds_hbm_memcpy(host, device, n, XDS_ACL_MEMCPY_DEVICE_TO_HOST, "D2H");
}

int xds_hbm_memcpy_h2d(void *device, const void *host, size_t n)
{
	return xds_hbm_memcpy(device, host, n, XDS_ACL_MEMCPY_HOST_TO_DEVICE, "H2D");
}

int xds_hbm_alloc_set(struct xds_hbm_set *set, int device_id, size_t size,
		      unsigned int nr, int malloc_policy)
{
	unsigned int i, j;
	int ret;

	if (!set || !size || !nr || device_id < 0)
		return -EINVAL;
	memset(set, 0, sizeof(*set));
	if (!g_acl_refs)
		return -ENODEV;

	ret = g_acl.set_device(device_id);
	if (ret != 0) {
		fprintf(stderr, "hbm_acl: aclrtSetDevice(%d) failed: %d\n",
			device_id, ret);
		return ret > 0 ? -ENODEV : ret;
	}

	set->addrs = calloc(nr, sizeof(*set->addrs));
	if (!set->addrs) {
		g_acl.reset_device(device_id);
		return -ENOMEM;
	}

	for (i = 0; i < nr; i++) {
		ret = g_acl.malloc(&set->addrs[i], size, malloc_policy);
		if (!ret && set->addrs[i])
			continue;
		fprintf(stderr,
			"hbm_acl: aclrtMalloc(%u/%u, size=%zu, policy=%d) failed: %d\n",
			i + 1, nr, size, malloc_policy, ret);
		for (j = 0; j <= i; j++)
			if (set->addrs[j])
				g_acl.free(set->addrs[j]);
		free(set->addrs);
		set->addrs = NULL;
		g_acl.reset_device(device_id);
		return ret > 0 ? -ENOMEM : ret;
	}

	set->size = size;
	set->nr = nr;
	set->device_id = device_id;
	set->active = true;
	return 0;
}

void xds_hbm_free_set(struct xds_hbm_set *set)
{
	unsigned int i;

	if (!set || !set->active)
		return;

	for (i = 0; i < set->nr; i++)
		if (set->addrs[i])
			g_acl.free(set->addrs[i]);
	free(set->addrs);
	if (g_acl.reset_device)
		g_acl.reset_device(set->device_id);
	memset(set, 0, sizeof(*set));
}
