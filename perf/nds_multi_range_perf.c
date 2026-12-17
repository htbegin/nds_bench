/*
 * nds_multi_range_perf — NDS read/write bandwidth with one HBM range per vector.
 *
 * Each pass submits a fixed number of requests against one file. Each request
 * transfers contiguous file bytes through one vector per HBM range. A configurable gap
 * separates adjacent requests in the file.
 *
 * Build: make -C perf nds_multi_range_perf
 * Example (physical NPU HBM via aclrt):
 *   source /usr/local/Ascend/ascend-toolkit/set_env.sh
 *   sudo -E ./perf/nds_multi_range_perf --target /mnt/data/nds-compound.bin \
 *        --npu-device 0 --warmup 1 --repeat 3
 *
 * The target file is used as its own topology descriptor, so no separate
 * --topology argument is needed. When the target is missing or has the wrong
 * size, it is prefaulted by default (truncated and allocated). --prefault
 * forces this; --no-prefault makes a size mismatch an error.
 */

#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "nds_api.h"
#include "hbm_acl.h"

#define SECTOR 512u
#define DEFAULT_RANGES 128u
#define DEFAULT_RANGE_SIZE (64u << 20)
#define DEFAULT_IO_SIZE (16u << 10)
#define DEFAULT_IOCB_GAP (128u << 10)
#define DEFAULT_IOCB_COUNT 1024u
#define DEFAULT_IOCB_DEPTH 64u
#define MAX_IO_SIZES 3u
/* Maximum payload of one NDS I/O request (P2P_MAX_IO_BYTES). */
#define MAX_IOCB_BYTES 0x7ffff000ULL

struct bench {
	struct nds_io_cb *cbs;
	bool *completed;
	struct nds_io_event *events;
	struct nds_io_ctx *ctx;
	unsigned int iocb_count;
	unsigned int iocb_depth;
	uint64_t iocb_size;
};

static void die(const char *what, int err)
{
	fprintf(stderr, "%s: %s (%d)\n", what, err < 0 ? strerror(-err) : strerror(errno),
		err < 0 ? -err : -errno);
	exit(EXIT_FAILURE);
}

static void die_target(const char *what, const char *target, int err)
{
	fprintf(stderr, "%s %s: %s (%d)\n", what, target,
		err < 0 ? strerror(-err) : strerror(errno), err < 0 ? -err : -errno);
	exit(EXIT_FAILURE);
}

static uint64_t parse_size(const char *s)
{
	char *end = NULL;
	unsigned long long v;
	unsigned long long mul = 1;

	if (*s < '0' || *s > '9')
		die("parse size", -EINVAL);
	errno = 0;
	v = strtoull(s, &end, 0);
	if (errno == ERANGE)
		die("parse size overflow", -EOVERFLOW);
	if (end == s)
		die("parse size", -EINVAL);
	switch (*end) {
	case 'G':
	case 'g':
		mul = 1ull << 30;
		end++;
		break;
	case 'M':
	case 'm':
		mul = 1ull << 20;
		end++;
		break;
	case 'K':
	case 'k':
		mul = 1ull << 10;
		end++;
		break;
	case '\0':
		break;
	default:
		die("parse size suffix", -EINVAL);
	}
	if (*end)
		die("parse size trailing junk", -EINVAL);
	if (v > UINT64_MAX / mul)
		die("parse size overflow", -EOVERFLOW);
	return (uint64_t)(v * mul);
}

static unsigned int parse_io_sizes(const char *arg, uint32_t sizes[MAX_IO_SIZES])
{
	char *list = strdup(arg);
	char *rest = list;
	unsigned int nr = 0;
	char *item;

	if (!list)
		die("strdup io-size", -ENOMEM);
	while ((item = strsep(&rest, "/")) != NULL) {
		uint64_t size;

		if (nr == MAX_IO_SIZES)
			die("io-size accepts up to three sizes", -EINVAL);
		size = parse_size(item);
		if (!size || size > UINT32_MAX || size % SECTOR)
			die("io-size values must be non-zero 512B multiples up to UINT32_MAX",
			    -EINVAL);
		sizes[nr++] = (uint32_t)size;
	}
	free(list);
	return nr;
}

static uint64_t parse_u64(const char *s, uint64_t max, const char *what)
{
	char *end = NULL;
	unsigned long long v;

	errno = 0;
	v = strtoull(s, &end, 0);
	if (errno || !end || end == s || *end || v > max)
		die(what, -EINVAL);
	return (uint64_t)v;
}

static double seconds(const struct timespec *a, const struct timespec *b)
{
	return (double)(b->tv_sec - a->tv_sec) + (double)(b->tv_nsec - a->tv_nsec) / 1e9;
}

static double cpu_seconds(const struct rusage *a, const struct rusage *b)
{
	return (double)(b->ru_utime.tv_sec - a->ru_utime.tv_sec) +
	       (double)(b->ru_utime.tv_usec - a->ru_utime.tv_usec) / 1e6 +
	       (double)(b->ru_stime.tv_sec - a->ru_stime.tv_sec) +
	       (double)(b->ru_stime.tv_usec - a->ru_stime.tv_usec) / 1e6;
}

static uint64_t random_u64(uint64_t *state)
{
	uint64_t z = (*state += UINT64_C(0x9e3779b97f4a7c15));

	z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
	z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
	return z ^ (z >> 31);
}

static void make_random_range_order(unsigned int *order, unsigned int ranges,
				    uint64_t *random_state)
{
	unsigned int i;

	for (;;) {
		for (i = 0; i < ranges; i++)
			order[i] = i;
		for (i = ranges; i > 1; i--) {
			unsigned int j = random_u64(random_state) % i;
			unsigned int tmp = order[i - 1];

			order[i - 1] = order[j];
			order[j] = tmp;
		}
		for (i = 1; i < ranges; i++) {
			if (order[i] == order[i - 1] + 1)
				break;
		}
		if (i == ranges)
			return;
	}
}

static void sort_ranges_by_addr(unsigned int *order, const uint64_t *range_addr,
				unsigned int ranges)
{
	unsigned int i;

	for (i = 0; i < ranges; i++)
		order[i] = i;
	for (i = 1; i < ranges; i++) {
		unsigned int range = order[i];
		unsigned int j = i;

		while (j && range_addr[order[j - 1]] > range_addr[range]) {
			order[j] = order[j - 1];
			j--;
		}
		order[j] = range;
	}
}

static int cmp_double(const void *a, const void *b)
{
	double x = *(const double *)a;
	double y = *(const double *)b;

	return (x > y) - (x < y);
}

static double median(double *v, unsigned int n)
{
	qsort(v, n, sizeof(*v), cmp_double);
	if (n % 2)
		return v[n / 2];
	return (v[n / 2 - 1] + v[n / 2]) / 2;
}

/*
 * Write data to the whole target so a new read test uses written extents.
 * File preparation is outside the timed passes.
 */
static void prefault_target(const char *path, uint64_t size)
{
	unsigned char data[64 * 1024];
	struct stat st;
	uint64_t written = 0;
	int fd;

	fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
	if (fd < 0)
		die_target("open target for prefault", path, -errno);
	if (fstat(fd, &st) < 0)
		die_target("fstat target for prefault", path, -errno);
	if (!S_ISREG(st.st_mode))
		die_target("target must be a regular file", path, -EINVAL);
	if (ftruncate(fd, (off_t)size) < 0)
		die_target("ftruncate target", path, -errno);

	memset(data, 0x5a, sizeof(data));
	while (written < size) {
		size_t len = size - written < sizeof(data) ? size - written : sizeof(data);
		ssize_t ret = write(fd, data, len);

		if (ret < 0 && errno == EINTR)
			continue;
		if (ret <= 0)
			die_target("write target for prefault", path, ret ? -errno : -EIO);
		written += ret;
	}
	if (fsync(fd) < 0)
		die_target("fsync target", path, -errno);
	if (close(fd) < 0)
		die_target("close target for prefault", path, -errno);
	printf("prefault: %s ready (%" PRIu64 " bytes)\n", path, size);
	fflush(stdout);
}

static void init_write_buffers(const struct xds_hbm_set *hbm, unsigned int iocb_count,
			       const uint32_t *sizes, unsigned int nr_sizes)
{
	size_t max_bytes = 0;
	unsigned int r;
	void *data;

	for (r = 0; r < hbm->nr; r++) {
		size_t len = (size_t)iocb_count * sizes[r % nr_sizes];

		if (len > max_bytes)
			max_bytes = len;
	}
	data = malloc(max_bytes);
	if (!data)
		die("allocate write data", -ENOMEM);
	memset(data, 0xa5, max_bytes);
	for (r = 0; r < hbm->nr; r++) {
		size_t len = (size_t)iocb_count * sizes[r % nr_sizes];
		int err = xds_hbm_memcpy_h2d(hbm->addrs[r], data, len);

		if (err)
			die("initialize HBM write data", err);
	}
	free(data);
}

static void run_pass(struct bench *b, double *sec_out, double *cpu_out)
{
	unsigned int next = 0, inflight = 0;
	struct rusage ru0, ru1;
	struct timespec t0, t1;

	memset(b->completed, 0, b->iocb_count * sizeof(*b->completed));
	if (getrusage(RUSAGE_SELF, &ru0))
		die("getrusage start", -errno);
	if (clock_gettime(CLOCK_MONOTONIC, &t0))
		die("clock_gettime start", -errno);

	while (next < b->iocb_count || inflight) {
		unsigned int nr = b->iocb_count - next;
		unsigned int available = b->iocb_depth - inflight;
		int got, k;

		if (nr > available)
			nr = available;
		if (nr) {
			int ret = nds_io_submit(b->ctx, (int)nr, &b->cbs[next]);

			if (ret <= 0 || ret > (int)nr)
				die("nds_io_submit", ret < 0 ? ret : -EIO);
			next += ret;
			inflight += ret;
		}

		got = nds_io_getevents(b->ctx, 1, (int)inflight, b->events, NULL);
		if (got <= 0 || got > (int)inflight)
			die("nds_io_getevents", got < 0 ? got : -EIO);

		for (k = 0; k < got; k++) {
			uint64_t id = b->events[k].user_data;

			if (id >= next)
				die("bad completion cookie", -EINVAL);
			if (b->completed[id])
				die("duplicate completion", -EINVAL);
			if (b->events[k].res < 0) {
				fprintf(stderr, "I/O failed request=%" PRIu64 " res=%" PRId64 "\n",
					id, b->events[k].res);
				die("completion", (int)b->events[k].res);
			}
			if ((uint64_t)b->events[k].res != b->iocb_size)
				die("short completion", -EIO);
			b->completed[id] = true;
		}
		inflight -= got;
	}

	if (clock_gettime(CLOCK_MONOTONIC, &t1))
		die("clock_gettime end", -errno);
	if (getrusage(RUSAGE_SELF, &ru1))
		die("getrusage end", -errno);

	*sec_out = seconds(&t0, &t1);
	*cpu_out = cpu_seconds(&ru0, &ru1);
}

static void usage(const char *argv0)
{
	fprintf(stderr,
		"Usage: %s --target PATH [options]\n"
		"  --target PATH        file to test (also used as topology)\n"
		"  --op read|write      I/O direction (default read)\n"
		"  --ranges N           HBM ranges, one vector per range\n"
		"                       (default 128)\n"
		"  --range-size SIZE    bytes per HBM range (default 64M)\n"
		"  --io-size S[/S[/S]]  vector sizes, cycled by range index (default 16K)\n"
		"  --iocb-gap SIZE      file bytes between iocbs (default 128K, 0 allowed)\n"
		"  --io-cb-count N      iocbs per pass (default 64)\n"
		"  --io-cb-depth N      max in-flight iocbs (default 64)\n"
		"  --repeat N           measured passes (default 1)\n"
		"  --warmup N           unmeasured passes before --repeat (default 0)\n"
		"  --npu-device ID      ACL device for HBM (default 0)\n"
		"  --acl-policy N       aclrtMalloc policy (default 0=HUGE_FIRST)\n"
		"  --no-register-mem    one-shot buffers instead of registered ones\n"
		"  --random-ranges      randomize range order in every iocb\n"
		"  --prefault           always resize and initialize the target\n"
		"  --no-prefault        fail when the target size is not right\n"
		"                       (default: prefault a missing or wrong-size\n"
		"                       target)\n"
		"  --help               show this text\n"
		"\n"
		"File size is computed from the iocb count, payload and gap.\n"
		"Options must be separated from PATH values; SIZE accepts K/M/G.\n",
		argv0);
}

int main(int argc, char **argv)
{
	static const struct option opts[] = {
		{ "target", required_argument, NULL, 't' },
		{ "op", required_argument, NULL, 'o' },
		{ "ranges", required_argument, NULL, 'r' },
		{ "range-size", required_argument, NULL, 'R' },
		{ "io-size", required_argument, NULL, 'i' },
		{ "iocb-gap", required_argument, NULL, 'g' },
		{ "io-cb-count", required_argument, NULL, 'c' },
		{ "io-cb-depth", required_argument, NULL, 'q' },
		{ "repeat", required_argument, NULL, 'p' },
		{ "warmup", required_argument, NULL, 'w' },
		{ "npu-device", required_argument, NULL, 'd' },
		{ "acl-policy", required_argument, NULL, 'A' },
		{ "no-register-mem", no_argument, NULL, 'N' },
		{ "random-ranges", no_argument, NULL, 'x' },
		{ "prefault", no_argument, NULL, 'P' },
		{ "no-prefault", no_argument, NULL, 'Z' },
		{ "help", no_argument, NULL, 'h' },
		{ NULL, 0, NULL, 0 },
	};
	const char *target = NULL;
	const char *io_size_arg = "16K";
	uint64_t file_size;
	uint64_t range_size = DEFAULT_RANGE_SIZE;
	uint64_t iocb_gap = DEFAULT_IOCB_GAP;
	uint64_t iocb_size = 0;
	uint64_t range_bytes;
	uint64_t bytes;
	uint64_t vectors;
	unsigned int ranges = DEFAULT_RANGES;
	unsigned int iocb_count = DEFAULT_IOCB_COUNT;
	unsigned int iocb_depth = DEFAULT_IOCB_DEPTH;
	unsigned int repeat = 1;
	unsigned int warmup = 0;
	uint32_t io_sizes[MAX_IO_SIZES] = { DEFAULT_IO_SIZE };
	unsigned int nr_sizes = 1;
	int npu_device = 0;
	int acl_policy = XDS_ACL_MEM_MALLOC_HUGE_FIRST;
	bool register_mem = true;
	bool random_ranges = false;
	bool write_op = false;
	int prefault = 0; /* <0: never, 0: on size mismatch, >0: always */
	struct xds_hbm_set hbm = { 0 };
	uint64_t *range_addr = NULL;
	unsigned int *range_order = NULL;
	unsigned int *va_order = NULL;
	uint64_t random_state = UINT64_C(0x4e445352414e444f);
	struct nds_mem_range *mem_ranges = NULL;
	struct nds_mem_desc reg = { 0 };
	int32_t fs_fds[1];
	struct nds_init_param init_param = { 0 };
	struct nds_fs_desc fs_desc = { 0 };
	struct nds_io_ctx *ctx = NULL;
	struct bench bench = { 0 };
	struct nds_io_vec *iovs = NULL;
	struct nds_io_event *events = NULL;
	struct nds_io_cb *cbs = NULL;
	bool *completed = NULL;
	double *secs = NULL, *cpus = NULL;
	struct stat st;
	unsigned int i, s, r;
	int fd = -1, err, c;

	while ((c = getopt_long(argc, argv, "t:o:r:R:i:g:c:q:p:w:d:A:NxPZh", opts, NULL)) != -1) {
		switch (c) {
		case 't':
			target = optarg;
			break;
		case 'o':
			if (strcmp(optarg, "read") && strcmp(optarg, "write"))
				die("op must be read or write", -EINVAL);
			write_op = !strcmp(optarg, "write");
			break;
		case 'r':
			ranges = (unsigned int)parse_u64(optarg, NDS_MEM_MAX_RANGES, "ranges");
			break;
		case 'R':
			range_size = parse_size(optarg);
			break;
		case 'i':
			nr_sizes = parse_io_sizes(optarg, io_sizes);
			io_size_arg = optarg;
			break;
		case 'g':
			iocb_gap = parse_size(optarg);
			break;
		case 'c':
			iocb_count = (unsigned int)parse_u64(optarg, UINT_MAX, "io-cb-count");
			break;
		case 'q':
			iocb_depth = (unsigned int)parse_u64(optarg, NDS_IO_MAX_IO_CNT,
							      "io-cb-depth");
			break;
		case 'p':
			repeat = (unsigned int)parse_u64(optarg, UINT32_MAX, "repeat");
			break;
		case 'w':
			warmup = (unsigned int)parse_u64(optarg, UINT32_MAX, "warmup");
			break;
		case 'd':
			npu_device = (int)parse_u64(optarg, INT_MAX, "npu-device");
			break;
		case 'A':
			acl_policy = (int)parse_u64(optarg, INT_MAX, "acl-policy");
			break;
		case 'N':
			register_mem = false;
			break;
		case 'x':
			random_ranges = true;
			break;
		case 'P':
			prefault = 1;
			break;
		case 'Z':
			prefault = -1;
			break;
		case 'h':
			usage(argv[0]);
			return EXIT_SUCCESS;
		default:
			usage(argv[0]);
			return EXIT_FAILURE;
		}
	}

	if (!target || optind != argc) {
		usage(argv[0]);
		return EXIT_FAILURE;
	}
	if (!ranges || ranges > NDS_MEM_MAX_RANGES)
		die("ranges must be 1..NDS_MEM_MAX_RANGES", -EINVAL);
	if (!range_size || (range_size & (SECTOR - 1)) || range_size > SIZE_MAX)
		die("range-size must be a non-zero 512B multiple", -EINVAL);
	if (iocb_gap % SECTOR || iocb_gap > INT64_MAX)
		die("iocb-gap must be a 512B multiple up to INT64_MAX", -EINVAL);
	if (!iocb_count)
		die("io-cb-count must be non-zero", -EINVAL);
	if (!iocb_depth)
		die("io-cb-depth must be non-zero", -EINVAL);
	if ((uint64_t)iocb_count * ranges > SIZE_MAX / sizeof(*iovs))
		die("I/O vector allocation size overflow", -EOVERFLOW);
	if (!repeat)
		die("repeat", -EINVAL);
	for (r = 0; r < ranges; r++) {
		uint32_t size = io_sizes[r % nr_sizes];

		if ((uint64_t)iocb_count * size > range_size)
			die("io-cb-count * io-size must fit one HBM range", -EINVAL);
		iocb_size += size;
	}
	if (iocb_size > MAX_IOCB_BYTES)
		die("iocb payload exceeds MAX_IOCB_BYTES", -EINVAL);
	bytes = (uint64_t)iocb_count * iocb_size;
	if (iocb_count > 1 && iocb_gap > (INT64_MAX - bytes) / (iocb_count - 1))
		die("computed file size exceeds INT64_MAX", -EOVERFLOW);
	file_size = bytes + (iocb_count - 1) * iocb_gap;
	if (range_size > UINT64_MAX / ranges)
		die("total HBM size overflow", -EOVERFLOW);
	range_bytes = (uint64_t)ranges * range_size;
	vectors = (uint64_t)iocb_count * ranges;

	if (prefault > 0) {
		prefault_target(target, file_size);
	} else if (!prefault) {
		struct stat pst;

		if (stat(target, &pst)) {
			if (errno != ENOENT)
				die_target("stat target", target, -errno);
			prefault_target(target, file_size);
		} else if (!S_ISREG(pst.st_mode)) {
			die_target("target must be a regular file", target, -EINVAL);
		} else if ((uint64_t)pst.st_size != file_size) {
			prefault_target(target, file_size);
		}
	}

	fd = open(target, (write_op ? O_RDWR : O_RDONLY) | O_DIRECT | O_CLOEXEC);
	if (fd < 0)
		die_target("open target", target, -errno);
	if (fstat(fd, &st) < 0)
		die_target("fstat target", target, -errno);
	if (!S_ISREG(st.st_mode))
		die_target("target must be a regular file", target, -EINVAL);
	if ((uint64_t)st.st_size != file_size) {
		fprintf(stderr,
			"target %s size %" PRIu64 " does not match computed size %" PRIu64 "\n",
			target, (uint64_t)st.st_size, file_size);
		return EXIT_FAILURE;
	}

	range_addr = calloc(ranges, sizeof(*range_addr));
	range_order = calloc(ranges, sizeof(*range_order));
	va_order = calloc(ranges, sizeof(*va_order));
	iovs = calloc((size_t)iocb_count * ranges, sizeof(*iovs));
	events = calloc(iocb_depth, sizeof(*events));
	cbs = calloc(iocb_count, sizeof(*cbs));
	completed = calloc(iocb_count, sizeof(*completed));
	mem_ranges = calloc(ranges, sizeof(*mem_ranges));
	secs = calloc(repeat, sizeof(*secs));
	cpus = calloc(repeat, sizeof(*cpus));
	if (!range_addr || !range_order || !va_order || !iovs || !events ||
	    !cbs || !completed || !mem_ranges || !secs || !cpus)
		die("calloc", -ENOMEM);

	err = xds_hbm_init();
	if (err)
		die("xds_hbm_init", err);
	err = xds_hbm_alloc_set(&hbm, npu_device, (size_t)range_size, ranges, acl_policy);
	if (err)
		die("xds_hbm_alloc_set", err);
	for (r = 0; r < ranges; r++)
		range_addr[r] = (uint64_t)(uintptr_t)hbm.addrs[r];
	if (random_ranges)
		sort_ranges_by_addr(va_order, range_addr, ranges);
	if (write_op)
		init_write_buffers(&hbm, iocb_count, io_sizes, nr_sizes);

	for (s = 0; s < iocb_count; s++) {
		struct nds_io_vec *iov = &iovs[(size_t)s * ranges];

		if (random_ranges)
			make_random_range_order(range_order, ranges, &random_state);
		cbs[s] = (struct nds_io_cb) {
			.opcode = write_op ? NDS_IO_OP_PWRITE : NDS_IO_OP_PREAD,
			.rw_flags = register_mem ? NDS_IO_F_REGISTERED_MEM : 0,
			.obj.fd = fd,
			.offset = s * iocb_size + s * iocb_gap,
			.iov = iov,
			.iov_cnt = ranges,
			.user_data = s,
		};
		for (r = 0; r < ranges; r++) {
			unsigned int range = random_ranges ? va_order[range_order[r]] : r;
			uint32_t size = io_sizes[range % nr_sizes];

			iov[r].buf_addr = range_addr[range] + (uint64_t)s * size;
			iov[r].buf_len = size;
		}
	}

	for (r = 0; r < ranges; r++) {
		mem_ranges[r].addr = range_addr[r];
		mem_ranges[r].size = range_size;
	}

	err = nds_init(&init_param);
	if (err)
		die("nds_init", err);
	fs_fds[0] = fd;
	fs_desc.fs_fd = fs_fds;
	fs_desc.fs_fd_cnt = 1;
	err = nds_register_fs(&fs_desc);
	if (err)
		die("nds_register_fs", err);
	if (register_mem) {
		reg.ranges = mem_ranges;
		reg.nr = ranges;
		err = nds_register_mem(&reg);
		if (err)
			die("nds_register_mem", err);
	}
	err = nds_io_new_ctx(&(struct nds_io_ctx_param){ .max_io_cnt = iocb_depth }, &ctx);
	if (err)
		die("nds_io_new_ctx", err);

	printf("target=%s op=%s target_size=%" PRIu64 " file_bytes=%" PRIu64
	       " iocb_bytes=%" PRIu64 " iocb_gap=%" PRIu64
	       " io_size=%s ranges=%u range_bytes=%" PRIu64 " hbm_bytes=%" PRIu64
	       " io_cb_depth=%u repeat=%u warmup=%u registered=%d random_ranges=%d device=%d"
	       " uapi_version=%u\n",
	       target, write_op ? "write" : "read", (uint64_t)st.st_size, file_size,
	       iocb_size, iocb_gap, io_size_arg, ranges, range_size,
	       range_bytes, iocb_depth, repeat, warmup, register_mem ? 1 : 0, random_ranges ? 1 : 0,
	       npu_device, init_param.version);
	printf("iocbs=%u vectors=%" PRIu64 "\n", iocb_count, vectors);
	fflush(stdout);

	bench.cbs = cbs;
	bench.completed = completed;
	bench.events = events;
	bench.ctx = ctx;
	bench.iocb_count = iocb_count;
	bench.iocb_depth = iocb_depth;
	bench.iocb_size = iocb_size;

	for (i = 0; i < warmup; i++) {
		double sec, cpu;

		run_pass(&bench, &sec, &cpu);
		if (sec <= 0)
			die("warm-up time is invalid", -EIO);
		printf("WARMUP index=%u bytes=%" PRIu64 " iocbs=%u sec=%.9f"
		       " mib_s=%.6f\n",
		       i, bytes, iocb_count, sec, (double)bytes / 1048576.0 / sec);
		fflush(stdout);
	}

	for (i = 0; i < repeat; i++) {
		double sec, cpu;

		run_pass(&bench, &sec, &cpu);
		if (sec <= 0)
			die("pass time is invalid", -EIO);
		secs[i] = sec;
		cpus[i] = 100.0 * cpu / sec;
		printf("RUN index=%u bytes=%" PRIu64 " iocbs=%u vectors=%" PRIu64
		       " sec=%.9f mib_s=%.6f iocbs_s=%.3f"
		       " vectors_s=%.3f proc_cpu_pct=%.2f\n",
		       i, bytes, iocb_count, vectors, sec, (double)bytes / 1048576.0 / sec,
		       (double)iocb_count / sec, (double)vectors / sec, cpus[i]);
		fflush(stdout);
	}

	{
		double sec = median(secs, repeat);
		double cpu = median(cpus, repeat);

		printf("RESULT target=%s op=%s file_bytes=%" PRIu64 " iocb_bytes=%" PRIu64
		       " iocb_gap=%" PRIu64 " io_size=%s ranges=%u"
		       " range_bytes=%" PRIu64 " hbm_bytes=%" PRIu64
		       " io_cb_depth=%u repeat=%u registered=%d random_ranges=%d bytes=%" PRIu64
		       " iocbs=%u"
		       " vectors=%" PRIu64 " sec=%.9f mib_s=%.6f iocbs_s=%.3f vectors_s=%.3f"
		       " proc_cpu_pct=%.2f\n",
		       target, write_op ? "write" : "read", file_size, iocb_size, iocb_gap,
		       io_size_arg, ranges, range_size, range_bytes, iocb_depth, repeat,
		       register_mem ? 1 : 0, random_ranges ? 1 : 0, bytes,
		       iocb_count, vectors, sec, (double)bytes / 1048576.0 / sec,
		       (double)iocb_count / sec, (double)vectors / sec, cpu);
	}

	err = nds_io_destroy_ctx(ctx);
	if (err)
		fprintf(stderr, "nds_io_destroy_ctx: %s\n", strerror(-err));
	if (register_mem) {
		err = nds_unregister_mem(&reg);
		if (err)
			fprintf(stderr, "nds_unregister_mem: %s\n", strerror(-err));
	}
	err = nds_unregister_fs(&fs_desc);
	if (err)
		fprintf(stderr, "nds_unregister_fs: %s\n", strerror(-err));
	err = nds_exit();
	if (err)
		fprintf(stderr, "nds_exit: %s\n", strerror(-err));

	if (hbm.active)
		xds_hbm_free_set(&hbm);
	xds_hbm_fini();
	close(fd);
	free(range_addr);
	free(range_order);
	free(va_order);
	free(mem_ranges);
	free(secs);
	free(cpus);
	free(completed);
	free(cbs);
	free(events);
	free(iovs);
	return EXIT_SUCCESS;
}
