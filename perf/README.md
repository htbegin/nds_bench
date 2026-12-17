# NDS performance tests

Standalone performance tests for the NDS file path. They use the shared
`libnds` library from `tools/lib/nds` in the kernel tree and do not need the
kernel module to build.

## Build

By default, `KERNEL_DIR` is `../../../oe_knl` from the `perf` directory. The
Makefile uses the library source at `$(KERNEL_DIR)/tools/lib/nds`. Override it
when the kernel tree is in another location:

```sh
make -C perf
make -C perf KERNEL_DIR=/path/to/kernel
```

If `libnds` is not built, the Makefile runs `make -C
$(KERNEL_DIR)/tools/lib/nds lib`. The binaries have an rpath to
`$(KERNEL_DIR)/tools/lib/nds/file_p2p`.

The binaries resolve `libascendcl.so` at runtime. Source the Ascend
environment or set `ASCEND_ACL_LIB` before a hardware run:

```sh
source /usr/local/Ascend/ascend-toolkit/set_env.sh
```

## File and HBM I/O benchmark

`bench` measures direct I/O between files and HBM through XDS. It opens sixteen
fixed files in one directory and assigns each worker to NPU
`worker_id % npu_count`. Each worker runs in its own child process. This gives
each worker a separate NDS book fd and memory registration table, so workers on
different NPUs do not share one process-wide registration fd.

Requirements: a running XDS driver that matches this checkout, access to
`/dev/p2p_device`, a supported filesystem with stable written extents,
and the Ascend ACL runtime.

Prepare and verify sixteen fully written 256 MiB files:

```sh
python3 perf/data.py prepare /mnt/data/nds_perf
python3 perf/data.py verify /mnt/data/nds_perf
```

Run one worker with 64 KiB reads:

```sh
sudo -E ./perf/bench --dir /mnt/data/nds_perf \
     --process 1 --io-kib 64 --depth 8 --iov-batch 64
```

Use `--process` from 1 to 32, a per-worker queue depth of 1 to 1024
(default 64), and a power-of-two I/O size from 1 KiB to 1 MiB. Use
`--total-depth 512` to split 512 outstanding IOCBs across the workers; `--depth`
is the per-worker cap. Each worker gets the same depth or differs by one.
The I/O size must meet the target's direct I/O alignment.
In a sequential run, the benchmark divides whole I/O blocks among the workers.
NDS uses registered memory by default. Use `--unregistered` for one-shot buffers.

The default operation is `--op read`. Use `--op write` on disposable benchmark
files. Write mode overwrites the selected blocks with zeros. The benchmark
initializes HBM before it starts the timer.

Use `--scatter-file --iov-batch 1` to access aligned offsets across all sixteen
files in a reproducible random order. The workload can revisit a block. Add
`--scatter-hbm` to leave one I/O-sized gap between HBM slots.
The two scatter options can be used independently and both require
`--iov-batch 1`.

If `BENCH_PROFILE_GATE` names a file, the benchmark prints `PROFILE_ARMED`
after the workers are ready and waits for that file before starting the timer.
It prints `PROFILE_GO` when the gate opens and reports the end of the timed
interval with `PROFILE_IO_END`.

Each run prints a `RESULT` line with `mib_s`, `iops`, and `total_depth`.
In this line `depth` and `buffer_bytes` are the largest per-worker values.
Each `WORKER` line shows its own `depth`.
The benchmark checks completion status and counts. It does not verify payloads.

## NDS multi-range benchmark

`nds_multi_range_perf` measures NDS direct reads and writes on one regular
file. The default is 128 registered HBM ranges of 64 MiB each, with one
16 KiB vector per range in each request. `--io-cb-count` sets the number of
requests per pass (default 64). `--io-cb-depth` sets the maximum number of
requests in flight (default 64). As completions arrive, the benchmark
submits more requests to fill the available slots.
The target file also supplies the topology descriptor.

```sh
make -C perf nds_multi_range_perf
sudo -E ./perf/nds_multi_range_perf --target /mnt/data/nds-compound.bin \
     --io-size 4K --io-cb-count 512 --io-cb-depth 64 --warmup 1 --repeat 3
sudo -E ./perf/nds_multi_range_perf --target /mnt/data/nds-compound-write.bin \
     --op write --io-size 128K/16K/4K --iocb-gap 8K --warmup 1 --repeat 3
```

Set `--io-size` to one, two, or three slash-separated sizes. The sizes cycle
by HBM range index. For `128K/16K/4K`, ranges 0, 3, and 6 use 128 KiB,
ranges 1, 4, and 7 use 16 KiB, and ranges 2, 5, and 8 use 4 KiB. Request
index `i`, starting at zero, uses offset `i * vector_size` within each
range. Each range must hold `io-cb-count * vector_size` bytes. Use `--ranges`
and `--range-size` to change the HBM allocation.

Each request transfers contiguous file bytes. `--iocb-gap` sets the file
gap between adjacent requests (default 128 KiB, with zero allowed). Use
vector sizes and gaps that meet the target's direct-I/O alignment. The
benchmark computes the file size as
`io-cb-count * iocb_bytes + (io-cb-count - 1) * gap`, with no gap after the last
request. The `RESULT` line reports this size as `file_bytes` and uses only
the transferred `bytes` to calculate bandwidth.

By default, the benchmark creates and fills a missing file or resizes and
fills a file whose size differs from the computed size. Use a dedicated test
file. `--prefault` also fills an existing file of the correct size.
`--no-prefault` requires an existing file of the correct size. For read
measurements on an existing file, use a file with written extents. Write
mode fills the HBM source buffers before the timed passes. The benchmark
checks completion status and byte counts.

`--no-register-mem` uses one-shot buffers. `--random-ranges` uses a
reproducible permutation of range order in each request. The permutation
avoids consecutive ranges in ascending virtual address order, which avoids
the driver's successor-range fast path. Vector sizes and HBM offsets still
follow the range and request indices.
