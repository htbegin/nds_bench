#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "hbm_acl.h"
#include "nds_api.h"

#define FILES 16
#define MAX_WORKERS 32

enum {
	OPT_SCATTER_HBM = 256,
	OPT_SCATTER_FILE,
	OPT_TOTAL_DEPTH,
	OPT_COMPLT_BATCH,
};

struct config {
	const char *dir;
	int fd[FILES];
	uint64_t file_size;
	unsigned processes, io_size, depth, total_depth, file_mib;
	unsigned mem_align, npu_count, iov_batch, complt_batch;
	bool write, registered, scatter_hbm, scatter_file;
} cfg;
struct slot {
	bool busy;
	size_t length;
	unsigned iov_cnt;
};
struct worker {
	unsigned id, device;
	int error;
	uint64_t bytes, ios, iocbs;
	double cpu_sec;
	long minor_faults, major_faults;
	struct timespec start, end;
};
struct child_msg {
	struct worker w;
	unsigned npu_count;
};

static int write_all(int fd, const void *buf, size_t len)
{
	const char *p = buf;

	while (len) {
		ssize_t n = write(fd, p, len);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (!n)
			return -1;
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

static int read_all(int fd, void *buf, size_t len)
{
	char *p = buf;

	while (len) {
		ssize_t n = read(fd, p, len);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (!n)
			return -1;
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

static double seconds(const struct timespec *a, const struct timespec *b)
{
	return (double)(b->tv_sec - a->tv_sec) +
	       (double)(b->tv_nsec - a->tv_nsec) / 1e9;
}
static int fail(struct worker *w, const char *where, long rc)
{
	fprintf(stderr, "worker=%u %s failed: %ld\n", w->id, where, rc);
	w->error = 1;
	return -1;
}
static void profile_marker(const char *name, const struct timespec *ts)
{
	struct timespec now;

	if (!ts) {
		clock_gettime(CLOCK_MONOTONIC, &now);
		ts = &now;
	}
	printf("%s mono=%lld.%09ld\n", name, (long long)ts->tv_sec,
	       ts->tv_nsec);
	fflush(stdout);
}

/* Mix the logical request index so a partial submit does not change the stream. */
static uint64_t scatter_block(uint64_t request)
{
	uint64_t z = request + UINT64_C(0x9e3779b97f4a7c15);

	z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
	z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
	return z ^ (z >> 31);
}

static unsigned worker_depth(unsigned id)
{
	unsigned depth, rem;

	if (!cfg.total_depth)
		return cfg.depth;
	depth = cfg.total_depth / cfg.processes;
	rem = cfg.total_depth % cfg.processes;
	if (depth > cfg.depth)
		return cfg.depth;
	if (depth == cfg.depth)
		return depth;
	return depth + (id < rem);
}

static unsigned worker_total_depth(void)
{
	unsigned i, sum = 0;

	for (i = 0; i < cfg.processes; i++)
		sum += worker_depth(i);
	return sum;
}

static uint64_t buffer_size(unsigned depth)
{
	unsigned stride_vectors = cfg.scatter_hbm ? 2 : cfg.iov_batch;

	return (uint64_t)depth * stride_vectors * cfg.io_size;
}

/*
 * Registered HBM ranges must be 2 MiB aligned and sized: the NDS v3/v0
 * registration ABI maps them in PMD units (vmemmap_shift or the 1 GiB page
 * table), so an unaligned tail makes nds_register_mem() fail with -EINVAL or
 * -EOPNOTSUPP.  Allocate whole PMDs; the I/O slots still use buffer_size().
 */
#define NDS_REG_ALIGN (2U << 20)

static size_t buffer_alloc_size(size_t span)
{
	return (span + NDS_REG_ALIGN - 1) & ~(size_t)(NDS_REG_ALIGN - 1);
}

/* Set worker boundaries on whole I/O blocks. */
static uint64_t worker_offset(unsigned id)
{
	uint64_t blocks = FILES * (cfg.file_size / cfg.io_size);

	return blocks * id / cfg.processes * cfg.io_size;
}

static void close_files(void)
{
	unsigned i;

	for (i = 0; i < FILES; i++) {
		if (cfg.fd[i] >= 0)
			close(cfg.fd[i]);
		cfg.fd[i] = -1;
	}
}

static int open_files(void)
{
	unsigned i;

	for (i = 0; i < FILES; i++)
		cfg.fd[i] = -1;
	for (i = 0; i < FILES; i++) {
		char path[4096];
		struct stat st;

		if (snprintf(path, sizeof(path), "%s/file%02u.bin", cfg.dir,
			     i) >= (int)sizeof(path)) {
			fprintf(stderr, "path too long\n");
			close_files();
			return -1;
		}
		cfg.fd[i] = open(path, (cfg.write ? O_WRONLY : O_RDONLY) |
				 O_DIRECT | O_CLOEXEC);
		if (cfg.fd[i] < 0 || fstat(cfg.fd[i], &st) ||
		    !S_ISREG(st.st_mode) ||
		    (uint64_t)st.st_size != (uint64_t)cfg.file_mib * 1048576 ||
		    (uint64_t)st.st_size % cfg.io_size) {
			fprintf(stderr,
				"invalid test file %s (expected %u MiB): %s\n",
				path, cfg.file_mib, strerror(errno));
			close_files();
			return -1;
		}
#ifdef STATX_DIOALIGN
		struct statx sx = { 0 };
		if (!statx(cfg.fd[i], "", AT_EMPTY_PATH | AT_STATX_DONT_SYNC,
			   STATX_DIOALIGN, &sx) &&
		    (sx.stx_mask & STATX_DIOALIGN)) {
			unsigned chunk = cfg.io_size;
			if (!sx.stx_dio_mem_align || !sx.stx_dio_offset_align ||
			    chunk % sx.stx_dio_offset_align ||
			    chunk % sx.stx_dio_mem_align) {
				fprintf(stderr,
					"unsupported direct-I/O alignment for %s: memory=%u offset=%u\n",
					path, sx.stx_dio_mem_align,
					sx.stx_dio_offset_align);
				close_files();
				return -1;
			}
			if (sx.stx_dio_mem_align > cfg.mem_align)
				cfg.mem_align = sx.stx_dio_mem_align;
		}
#endif
		cfg.file_size = (uint64_t)st.st_size;
	}
	return 0;
}

static void worker_child(unsigned id, int ctrl_fd, int msg_fd)
{
	struct worker w = { .id = id };
	struct child_msg msg = { 0 };
	struct nds_init_param init = { 0 };
	struct nds_fs_desc fs = { 0 };
	struct slot *slots = NULL;
	struct nds_io_cb *ncb = NULL;
	struct nds_io_event *nev = NULL;
	struct nds_io_vec *vectors = NULL;
	struct nds_io_ctx *nctx = NULL;
	struct nds_mem_range mem_range = { 0 };
	struct nds_mem_desc mem_desc = { .ranges = &mem_range, .nr = 1 };
	struct xds_hbm_buf hbm = { 0 };
	unsigned chunk = cfg.io_size;
	unsigned depth = worker_depth(w.id);
	size_t span = buffer_size(depth);
	size_t alloc_span = buffer_alloc_size(span);
	size_t slot_stride = span / depth;
	uint64_t wbase = worker_offset(w.id);
	uint64_t total = worker_offset(w.id + 1) - wbase;
	uint64_t issued = 0;
	unsigned inflight = 0;
	bool nds_ready = false, hbm_initialized = false;
	bool registered = false, have_usage, keep_hbm = false;
	struct rusage usage_start = { 0 }, usage_end = { 0 };
	unsigned char cmd;
	int rc = 0;
	uint32_t available = 0;

	if (open_files()) {
		w.error = 1;
		goto ready;
	}
	rc = xds_hbm_init();
	if (rc) {
		fail(&w, "ACL init", rc);
		goto ready;
	}
	hbm_initialized = true;
	rc = xds_hbm_get_device_count(&available);
	if (rc || !available || cfg.npu_count > available) {
		fprintf(stderr,
			"worker=%u invalid NPU count: requested=%u available=%u rc=%d\n",
			id, cfg.npu_count, available, rc);
		w.error = 1;
		goto ready;
	}
	if (!cfg.npu_count)
		cfg.npu_count = available;
	msg.npu_count = cfg.npu_count;
	w.device = id % cfg.npu_count;
	rc = xds_hbm_alloc(&hbm, (int)w.device, alloc_span,
			   XDS_ACL_MEM_MALLOC_HUGE_FIRST);
	if (rc) {
		fail(&w, "ACL device/allocation", rc);
		goto ready;
	}
	if (cfg.mem_align && (uintptr_t)hbm.addr % cfg.mem_align) {
		fail(&w, "HBM direct-I/O alignment", cfg.mem_align);
		goto ready;
	}
	if (cfg.write && (rc = xds_hbm_memset(hbm.addr, 0, span))) {
		fail(&w, "HBM initialization", rc);
		goto ready;
	}
	slots = calloc(depth, sizeof(*slots));
	ncb = calloc(depth, sizeof(*ncb));
	nev = calloc(depth, sizeof(*nev));
	vectors = calloc((size_t)depth * cfg.iov_batch, sizeof(*vectors));
	if (!slots || !ncb || !nev || !vectors) {
		fail(&w, "slot allocation", ENOMEM);
		goto ready;
	}
	rc = nds_init(&init);
	if (rc) {
		fprintf(stderr, "worker=%u nds_init: %d\n", id, rc);
		w.error = 1;
		goto ready;
	}
	nds_ready = true;
	fs.fs_fd = &cfg.fd[0];
	fs.fs_fd_cnt = 1;
	rc = nds_register_fs(&fs);
	if (rc) {
		fprintf(stderr, "worker=%u nds_register_fs: %d\n", id, rc);
		w.error = 1;
		goto ready;
	}
	if (cfg.registered) {
		mem_range.addr = (uintptr_t)hbm.addr;
		mem_range.size = alloc_span;
		rc = nds_register_mem(&mem_desc);
		if (rc) {
			fail(&w, "nds_register_mem", rc);
			goto ready;
		}
		registered = true;
	}
	rc = nds_io_new_ctx(
		&(struct nds_io_ctx_param){ .max_io_cnt = depth }, &nctx);
	if (rc) {
		fail(&w, "create context", rc);
		goto ready;
	}
ready:
	msg.w = w;
	if (write_all(msg_fd, &msg, sizeof(msg)))
		goto cleanup;
	if (read_all(ctrl_fd, &cmd, 1) || cmd != 'G')
		goto cleanup;
	clock_gettime(CLOCK_MONOTONIC, &w.start);
	have_usage = !getrusage(RUSAGE_SELF, &usage_start);
	while (issued < total || inflight) {
		unsigned nr = 0, i;
		uint64_t candidate = issued;
		for (i = 0; i < depth && inflight + nr < depth && candidate < total; i++) {
			struct slot *s = &slots[i];
			size_t base = (size_t)i * cfg.iov_batch;
			uint64_t offset = wbase + candidate;
			uint64_t remaining = total - candidate;
			uint64_t file_remaining;
			unsigned file;

			if (s->busy)
				continue;
			if (cfg.scatter_file) {
				uint64_t blocks = cfg.file_size / chunk;
				uint64_t block = scatter_block(offset / chunk) %
						 (FILES * blocks);

				offset = (block / blocks) * cfg.file_size +
					 (block % blocks) * chunk;
			}
			file = (unsigned)(offset / cfg.file_size);
			offset %= cfg.file_size;
			file_remaining = cfg.file_size - offset;
			if (remaining > file_remaining)
				remaining = file_remaining;

			s->length = 0;
			s->iov_cnt = 0;
			while (s->iov_cnt < cfg.iov_batch && remaining) {
				unsigned j = s->iov_cnt;
				size_t length = remaining < chunk ? remaining : chunk;
				size_t off = (size_t)i * slot_stride +
					     (size_t)j * chunk;

				vectors[base + j] = (struct nds_io_vec){
					.buf_addr = (uintptr_t)hbm.addr + off,
					.buf_len = (uint32_t)length,
				};
				remaining -= length;
				s->length += length;
				s->iov_cnt++;
			}
			candidate += s->length;
			ncb[nr] = (struct nds_io_cb){
				.opcode = cfg.write ? NDS_IO_OP_PWRITE : NDS_IO_OP_PREAD,
				.rw_flags = cfg.registered ?
					    NDS_IO_F_REGISTERED_MEM : 0,
				.obj.fd = cfg.fd[file],
				.offset = offset,
				.user_data = i,
				.iov = &vectors[base],
				.iov_cnt = s->iov_cnt,
			};
			nr++;
		}
		if (nr) {
			rc = nds_io_submit(nctx, (int)nr, ncb);
			if (rc < 0 && !(rc == -EAGAIN && inflight)) {
				fail(&w, "submit", rc);
				break;
			}
			if (rc == 0 && !inflight) {
				fail(&w, "submit made no progress", rc);
				break;
			}
			if (rc > (int)nr) {
				fail(&w, "invalid submit count", rc);
				break;
			}
			for (i = 0; i < (unsigned)(rc > 0 ? rc : 0); i++) {
				struct slot *s = &slots[ncb[i].user_data];
				s->busy = true;
				issued += s->length;
			}
			if (rc > 0)
				inflight += (unsigned)rc;
		}
		if (!inflight)
			continue;
		unsigned min_nr = inflight < cfg.complt_batch ?
				  inflight : cfg.complt_batch;
		rc = nds_io_getevents(nctx, (int)min_nr, (int)inflight, nev, NULL);
		if (rc < (int)min_nr || (unsigned)rc > inflight) {
			fail(&w, "getevents", rc);
			break;
		}
		unsigned got = (unsigned)rc;

		for (i = 0; i < got; i++) {
			uint64_t slot_id = nev[i].user_data;
			int64_t result = nev[i].res;
			struct slot *s;
			if (slot_id >= depth || !slots[slot_id].busy) {
				fail(&w, "invalid completion", (long)slot_id);
				break;
			}
			s = &slots[slot_id];
			unsigned count = s->iov_cnt;
			if (!count || count > cfg.iov_batch) {
				fail(&w, "invalid vector completion", (long)slot_id);
				break;
			}
			s->busy = false;
			inflight--;
			if (result < 0 || (uint64_t)result != s->length) {
				fail(&w, "completion", (long)result);
				break;
			}
			w.bytes += s->length;
			w.ios += count;
			w.iocbs++;
		}
		if (w.error)
			break;
	}
	clock_gettime(CLOCK_MONOTONIC, &w.end);
	if (have_usage && !getrusage(RUSAGE_SELF, &usage_end)) {
		w.minor_faults = usage_end.ru_minflt - usage_start.ru_minflt;
		w.major_faults = usage_end.ru_majflt - usage_start.ru_majflt;
		w.cpu_sec = (double)(usage_end.ru_utime.tv_sec -
				     usage_start.ru_utime.tv_sec) +
			    (double)(usage_end.ru_utime.tv_usec -
				     usage_start.ru_utime.tv_usec) /
				    1e6 +
			    (double)(usage_end.ru_stime.tv_sec -
				     usage_start.ru_stime.tv_sec) +
			    (double)(usage_end.ru_stime.tv_usec -
				     usage_start.ru_stime.tv_usec) /
				    1e6;
	}
	msg.w = w;
	(void)write_all(msg_fd, &msg, sizeof(msg));
	/* Wait until every process is done measuring before cleanup. */
	(void)read_all(ctrl_fd, &cmd, 1);
cleanup:
	/* Destroy drains accepted requests before unregistering or freeing buffers. */
	if (nctx && (rc = nds_io_destroy_ctx(nctx)))
		fail(&w, "nds destroy", rc);
	if (registered && (rc = nds_unregister_mem(&mem_desc))) {
		fail(&w, "unregister", rc);
		/* The buffer may stay registered until nds_exit() closes the fd. */
		keep_hbm = true;
	}
	if (!keep_hbm)
		xds_hbm_free(&hbm);
	free(slots);
	free(ncb);
	free(nev);
	free(vectors);
	if (nds_ready && (rc = nds_exit()))
		fail(&w, "nds_exit", rc);
	if (hbm_initialized)
		xds_hbm_fini();
	close_files();
	_exit(w.error ? 1 : 0);
}
static unsigned parse_uint(const char *s)
{
	char *end;
	unsigned long value;

	if (*s < '0' || *s > '9')
		return 0;
	errno = 0;
	value = strtoul(s, &end, 10);
	if (errno || *end || end == s || value > UINT32_MAX)
		return 0;
	return (unsigned)value;
}
int main(int argc, char **argv)
{
	static const struct option options[] = {
		{ "dir", required_argument, NULL, 'd' },
		{ "op", required_argument, NULL, 'o' },
		{ "process", required_argument, NULL, 'p' },
		{ "npu-count", required_argument, NULL, 'N' },
		{ "io-kib", required_argument, NULL, 'i' },
		{ "iov-batch", required_argument, NULL, 'b' },
		{ "complt-batch", required_argument, NULL, OPT_COMPLT_BATCH },
		{ "depth", required_argument, NULL, 'q' },
		{ "total-depth", required_argument, NULL, OPT_TOTAL_DEPTH },
		{ "unregistered", no_argument, NULL, 'u' },
		{ "file-mib", required_argument, NULL, 's' },
		{ "scatter-hbm", no_argument, NULL, OPT_SCATTER_HBM },
		{ "scatter-file", no_argument, NULL, OPT_SCATTER_FILE },
		{ NULL, 0, NULL, 0 }
	};
	int ctrl_pipe[MAX_WORKERS][2];
	int msg_pipe[MAX_WORKERS][2];
	pid_t pids[MAX_WORKERS];
	struct child_msg msgs[MAX_WORKERS] = { 0 };
	struct worker workers[MAX_WORKERS] = { 0 };
	bool started[MAX_WORKERS] = { 0 };
	bool result_ok[MAX_WORKERS] = { 0 };
	const char *gate = getenv("BENCH_PROFILE_GATE");
	struct timespec start = { 0 }, end = { 0 };
	uint64_t bytes = 0, ios = 0, iocbs = 0;
	unsigned i, created = 0;
	bool bad = false, abort_run = false, have_start = false;
	int opt, status;
	double elapsed;

	for (i = 0; i < MAX_WORKERS; i++) {
		ctrl_pipe[i][0] = ctrl_pipe[i][1] = -1;
		msg_pipe[i][0] = msg_pipe[i][1] = -1;
		pids[i] = -1;
	}
	for (i = 0; i < FILES; i++)
		cfg.fd[i] = -1;
	cfg.processes = 1;
	cfg.io_size = 65536;
	cfg.depth = 64;
	cfg.file_mib = 256;
	cfg.registered = true;
	cfg.iov_batch = 64;
	cfg.complt_batch = 4;
	while ((opt = getopt_long(argc, argv, "d:o:p:i:b:q:us:N:",
				  options, NULL)) != -1) {
		switch (opt) {
		case 'd':
			cfg.dir = optarg;
			break;
		case 'o':
			if (!strcmp(optarg, "write"))
				cfg.write = true;
			else if (!strcmp(optarg, "read"))
				cfg.write = false;
			else
				goto usage;
			break;
		case 'N':
			cfg.npu_count = parse_uint(optarg);
			if (!cfg.npu_count)
				goto usage;
			break;
		case 'p':
			cfg.processes = parse_uint(optarg);
			break;
		case 'i':
			cfg.io_size = parse_uint(optarg);
			if (!cfg.io_size || cfg.io_size > 1024 ||
			    (cfg.io_size & (cfg.io_size - 1)))
				goto usage;
			cfg.io_size *= 1024u;
			break;
		case 'b':
			cfg.iov_batch = parse_uint(optarg);
			if (!cfg.iov_batch || cfg.iov_batch > 512)
				goto usage;
			break;
		case 'q':
			cfg.depth = parse_uint(optarg);
			break;
		case OPT_TOTAL_DEPTH:
			cfg.total_depth = parse_uint(optarg);
			if (!cfg.total_depth)
				goto usage;
			break;
		case OPT_COMPLT_BATCH:
			cfg.complt_batch = parse_uint(optarg);
			break;
		case 'u':
			cfg.registered = false;
			break;
		case 's':
			cfg.file_mib = parse_uint(optarg);
			break;
		case OPT_SCATTER_HBM:
			cfg.scatter_hbm = true;
			break;
		case OPT_SCATTER_FILE:
			cfg.scatter_file = true;
			break;
		default:
			goto usage;
		}
	}
	if (!cfg.dir || optind != argc ||
	    !cfg.processes || cfg.processes > MAX_WORKERS ||
	    !cfg.depth || cfg.depth > NDS_IO_MAX_IO_CNT || !cfg.file_mib ||
	    !cfg.complt_batch || cfg.complt_batch > NDS_IO_MAX_IO_CNT ||
	    (cfg.total_depth && cfg.total_depth < cfg.processes) ||
	    worker_depth(0) > NDS_IO_MAX_IO_CNT)
		goto usage;
	if ((cfg.scatter_hbm || cfg.scatter_file) && cfg.iov_batch != 1)
		goto usage;
	if (buffer_size(worker_depth(0)) > SIZE_MAX)
		goto usage;
	if (open_files()) {
		bad = true;
		goto done;
	}
	/* Each worker opens its own files and has its own NDS book fd. */
	close_files();
	signal(SIGPIPE, SIG_IGN);
	for (i = 0; i < cfg.processes; i++) {
		if (pipe(ctrl_pipe[i]) || pipe(msg_pipe[i])) {
			fprintf(stderr, "pipe: %s\n", strerror(errno));
			bad = true;
			goto done;
		}
	}
	for (i = 0; i < cfg.processes; i++) {
		pid_t pid = fork();

		if (pid < 0) {
			fprintf(stderr, "fork: %s\n", strerror(errno));
			bad = true;
			break;
		}
		if (pid == 0) {
			unsigned j;

			for (j = 0; j < cfg.processes; j++) {
				if (j == i)
					continue;
				close(ctrl_pipe[j][0]);
				close(ctrl_pipe[j][1]);
				close(msg_pipe[j][0]);
				close(msg_pipe[j][1]);
			}
			close(ctrl_pipe[i][1]);
			close(msg_pipe[i][0]);
			worker_child(i, ctrl_pipe[i][0], msg_pipe[i][1]);
			_exit(1);
		}
		pids[i] = pid;
		created++;
	}
	if (bad) {
		unsigned char cmd = 'A';

		for (i = 0; i < created; i++)
			(void)write_all(ctrl_pipe[i][1], &cmd, 1);
		for (i = 0; i < created; i++) {
			while (waitpid(pids[i], NULL, 0) < 0 && errno == EINTR)
				;
		}
		goto done;
	}
	for (i = 0; i < cfg.processes; i++) {
		close(ctrl_pipe[i][0]);
		ctrl_pipe[i][0] = -1;
		close(msg_pipe[i][1]);
		msg_pipe[i][1] = -1;
	}
	for (i = 0; i < cfg.processes; i++) {
		if (read_all(msg_pipe[i][0], &msgs[i], sizeof(msgs[i]))) {
			fprintf(stderr, "worker=%u failed to report ready\n", i);
			workers[i].id = i;
			workers[i].error = 1;
			abort_run = true;
			continue;
		}
		workers[i] = msgs[i].w;
		if (msgs[i].w.error)
			abort_run = true;
		if (msgs[i].npu_count && !cfg.npu_count)
			cfg.npu_count = msgs[i].npu_count;
	}
	if (gate && *gate && !abort_run) {
		profile_marker("PROFILE_ARMED", NULL);
		while (access(gate, F_OK)) {
			if (errno != ENOENT) {
				perror("BENCH_PROFILE_GATE");
				abort_run = true;
				break;
			}
			usleep(1000);
		}
		if (!abort_run)
			profile_marker("PROFILE_GO", NULL);
	}
	for (i = 0; i < cfg.processes; i++) {
		unsigned char cmd = abort_run ? 'A' : 'G';

		if (write_all(ctrl_pipe[i][1], &cmd, 1)) {
			if (!abort_run) {
				fprintf(stderr,
					"worker=%u control write failed\n", i);
				workers[i].error = 1;
				bad = true;
			}
			continue;
		}
		if (!abort_run)
			started[i] = true;
	}
	if (!abort_run) {
		for (i = 0; i < cfg.processes; i++) {
			if (!started[i])
				continue;
			if (read_all(msg_pipe[i][0], &msgs[i],
				     sizeof(msgs[i]))) {
				fprintf(stderr,
					"worker=%u failed to report result\n",
					i);
				workers[i].error = 1;
				bad = true;
				continue;
			}
			workers[i] = msgs[i].w;
			result_ok[i] = true;
		}
		for (i = 0; i < cfg.processes; i++) {
			unsigned char cmd = 'C';

			if (started[i])
				(void)write_all(ctrl_pipe[i][1], &cmd, 1);
		}
	}
	for (i = 0; i < cfg.processes; i++) {
		if (ctrl_pipe[i][1] >= 0) {
			close(ctrl_pipe[i][1]);
			ctrl_pipe[i][1] = -1;
		}
		if (msg_pipe[i][0] >= 0) {
			close(msg_pipe[i][0]);
			msg_pipe[i][0] = -1;
		}
	}
	for (i = 0; i < created; i++) {
		pid_t got;

		do {
			got = waitpid(pids[i], &status, 0);
		} while (got < 0 && errno == EINTR);
		if (got < 0) {
			fprintf(stderr, "worker=%u waitpid: %s\n", i,
				strerror(errno));
			bad = true;
			continue;
		}
		if (!abort_run &&
		    (!WIFEXITED(status) || WEXITSTATUS(status) != 0)) {
			if (!workers[i].error) {
				fprintf(stderr,
					"worker=%u exited with status 0x%x\n",
					i, status);
				workers[i].error = 1;
			}
			bad = true;
		}
	}
	if (abort_run)
		bad = true;
	for (i = 0; i < cfg.processes; i++) {
		struct worker *w = &workers[i];

		if (w->error ||
		    (result_ok[i] &&
		     w->bytes != worker_offset(i + 1) - worker_offset(i)))
			bad = true;
		if (w->start.tv_sec || w->start.tv_nsec) {
			if (!have_start ||
			    w->start.tv_sec < start.tv_sec ||
			    (w->start.tv_sec == start.tv_sec &&
			     w->start.tv_nsec < start.tv_nsec))
				start = w->start;
			have_start = true;
		}
		if (w->end.tv_sec > end.tv_sec ||
		    (w->end.tv_sec == end.tv_sec &&
		     w->end.tv_nsec > end.tv_nsec))
			end = w->end;
		bytes += w->bytes;
		ios += w->ios;
		iocbs += w->iocbs;
	}
	if (gate && *gate && !abort_run)
		profile_marker("PROFILE_IO_END", &end);
	elapsed = seconds(&start, &end);
	for (i = 0; i < cfg.processes; i++) {
		struct worker *w = &workers[i];

		printf("WORKER id=%u device=%u bytes=%" PRIu64 " ios=%" PRIu64
		       " iocbs=%" PRIu64 " sec=%.9f cpu_sec=%.9f"
		       " minor_faults=%ld major_faults=%ld error=%d depth=%u\n",
		       i, w->device, w->bytes, w->ios, w->iocbs,
		       w->start.tv_sec ? seconds(&w->start, &w->end) : 0,
		       w->cpu_sec,
		       w->minor_faults, w->major_faults, w->error, worker_depth(i));
	}
	if (gate && *gate && !abort_run)
		profile_marker("PROFILE_DONE", NULL);
	if (!bad && elapsed > 0)
		printf("RESULT path=nds op=%s processes=%u npu_count=%u io_kib=%u %s_kib=%u"
		       " depth=%u iov_batch=%u complt_batch=%u buffer_bytes=%" PRIu64
		       " scatter_hbm=%d scatter_file=%d registered=%d bytes=%" PRIu64
		       " ios=%" PRIu64 " iocbs=%" PRIu64
		       " sec=%.9f mib_s=%.6f iops=%.3f total_depth=%u\n",
		       cfg.write ? "write" : "read", cfg.processes, cfg.npu_count,
		       cfg.io_size / 1024, cfg.write ? "write" : "read",
		       cfg.io_size / 1024, worker_depth(0), cfg.iov_batch,
		       cfg.complt_batch, buffer_size(worker_depth(0)),
		       cfg.scatter_hbm, cfg.scatter_file, cfg.registered, bytes,
		       ios, iocbs, elapsed, (double)bytes / 1048576 / elapsed,
		       (double)ios / elapsed,
		       worker_total_depth());
	else
		bad = true;
done:
	for (i = 0; i < MAX_WORKERS; i++) {
		if (ctrl_pipe[i][0] >= 0)
			close(ctrl_pipe[i][0]);
		if (ctrl_pipe[i][1] >= 0)
			close(ctrl_pipe[i][1]);
		if (msg_pipe[i][0] >= 0)
			close(msg_pipe[i][0]);
		if (msg_pipe[i][1] >= 0)
			close(msg_pipe[i][1]);
	}
	close_files();
	return bad ? 1 : 0;
usage:
	fprintf(stderr,
		"Usage: %s --dir DIR [--op read|write (default read)] [--process 1..32]"
		" [--npu-count N] [--io-kib 1..1024 (power of two)]"
		" [--depth 1..1024 (per worker, default 64)] [--total-depth N]"
		" [--iov-batch 1..512 (vectors per iocb, default 64)]"
		" [--complt-batch 1..1024 (min completions per wait, default 4)]"
		" [--file-mib N] [--unregistered] [--scatter-hbm] [--scatter-file]\n"
		"--op write overwrites the benchmark files with zeros.\n",
		argv[0]);
	return 2;
}
