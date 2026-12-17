# XDS perf bench test list

## Test environment

- Host: A2 host 45, `hulk-1`, aarch64.
- Kernel: `6.6.0-xds #3`.
- Bench: `perf/bench` from this tree, built on the host.
- Driver: `p2p_dev.ko` from this tree with `hbm_bar=4 pagemap_align=0`.
- Data: 16 files, each 256 MiB, in `/mnt/data/xds-perf/data`.
- Operation: read.
- Ascend ACL library and `LD_LIBRARY_PATH` are set from the Ascend environment.
- `perf/bench` needs `sudo` because `/dev/p2p_device` is root-only.

Build and load on the host:

```sh
cd ~/code/p2pdma/xds
source /usr/local/Ascend/ascend-toolkit/set_env.sh
make -C perf bench
sudo insmod ./p2p_dev.ko hbm_bar=4 pagemap_align=0
```

Unload after the tests:

```sh
sudo rmmod p2p_dev
```

Every case must pass these checks:

- Exit code is 0.
- `RESULT` shows `bytes=4294967296`.
- Each `WORKER` line shows `error=0`.
- The number of `WORKER` lines equals the process count.
- The depth and scatter fields match the test conditions.

Process and NPU mapping:

| Processes | NPU count | Mapping |
|---:|---:|---|
| 1 to 8 | 1 to 8 | One process per NPU |
| 16 | 8 | Two processes per NPU |

The worker assignment is `worker_id % npu_count`.

## Test 1: no scatter-file, iodepth 64

This test uses sequential file offsets in each worker range. Each request has
one iocb with 64 vectors. Each vector is one I/O block. Thus the request size
is `64 * io_size`.

| Item | Value |
|---|---|
| Processes | 1, 2, 3, 4, 5, 6, 7, 8, 16 |
| NPU count | `min(processes, 8)` |
| I/O size | 4, 8, 16, 32, 64 KiB |
| I/O depth | 64 per process |
| IOV batch | 64 |
| Scatter file | Off |
| Scatter HBM | Off |
| Registered memory | On |
| Total cases | 45 |

Command template:

```sh
sudo -E env \
  LD_LIBRARY_PATH=/usr/local/Ascend/cann-8.5.2/aarch64-linux/lib64:/usr/local/Ascend/ascend-toolkit/latest/lib64 \
  ASCEND_ACL_LIB=/usr/local/Ascend/ascend-toolkit/latest/lib64/libascendcl.so \
  ./perf/bench --dir /mnt/data/xds-perf/data --op read \
  --file-mib 256 --io-kib IO_KIB \
  --process PROCESSES --npu-count NPU_COUNT \
  --depth 64 --iov-batch 64
```

Example with 8 processes and 4 KiB I/O:

```sh
sudo -E env \
  LD_LIBRARY_PATH=/usr/local/Ascend/cann-8.5.2/aarch64-linux/lib64:/usr/local/Ascend/ascend-toolkit/latest/lib64 \
  ASCEND_ACL_LIB=/usr/local/Ascend/ascend-toolkit/latest/lib64/libascendcl.so \
  ./perf/bench --dir /mnt/data/xds-perf/data --op read \
  --file-mib 256 --io-kib 4 \
  --process 8 --npu-count 8 \
  --depth 64 --iov-batch 64
```

Expected `RESULT` values:

- `depth=64`
- `total_depth=64 * processes`
- `scatter_file=0`
- `iov_batch=64`

Reference result, MiB/s:

| Processes | NPU | 4K | 8K | 16K | 32K | 64K |
|---:|---:|---:|---:|---:|---:|---:|
| 1 | 1 | 12117.69 | 13376.26 | 13386.68 | 13219.37 | 13280.07 |
| 2 | 2 | 13348.81 | 13419.17 | 13276.78 | 13343.12 | 13273.42 |
| 3 | 3 | 13441.50 | 13431.83 | 13261.21 | 13298.96 | 13370.39 |
| 4 | 4 | 13500.40 | 13363.09 | 13372.27 | 13316.20 | 13339.02 |
| 5 | 5 | 13445.60 | 13333.89 | 13418.92 | 13316.77 | 13317.02 |
| 6 | 6 | 13386.56 | 13333.57 | 13263.03 | 13363.75 | 13338.82 |
| 7 | 7 | 13398.99 | 13309.23 | 13297.98 | 13361.35 | 13318.42 |
| 8 | 8 | 13384.17 | 13299.79 | 13326.95 | 13273.09 | 13314.81 |
| 16 | 8 | 13217.52 | 13299.05 | 13274.73 | 13335.08 | 13259.04 (1) |

(1) The first 16-process 64 KiB run was 11489.77 MiB/s. Three immediate
reruns gave 13259.04, 13278.46, and 13214.27 MiB/s. The table uses 13259.04.

## Test 2: scatter-file

This test uses a reproducible random block for the start of each request.
`--iov-batch 1` is mandatory for scatter mode. Each request moves one block.

Depth is a combined mode:

- `--depth 512` is the per-worker depth cap.
- `--total-depth 1023` is the aggregate depth target.
- With 1 process, the cap limits the total depth to 512.
- With 2 or more processes, the total depth is 1023.

| Item | Value |
|---|---|
| Processes | 1, 2, 3, 4, 5, 6, 7, 8, 16 |
| NPU count | `min(processes, 8)` |
| I/O size | 4, 8, 16, 32, 64 KiB |
| I/O depth | `--depth 512 --total-depth 1023` |
| IOV batch | 1 |
| Scatter file | On |
| Scatter HBM | Off |
| Registered memory | On |
| Total cases | 45 |

Command template:

```sh
sudo -E env \
  LD_LIBRARY_PATH=/usr/local/Ascend/cann-8.5.2/aarch64-linux/lib64:/usr/local/Ascend/ascend-toolkit/latest/lib64 \
  ASCEND_ACL_LIB=/usr/local/Ascend/ascend-toolkit/latest/lib64/libascendcl.so \
  ./perf/bench --dir /mnt/data/xds-perf/data --op read \
  --file-mib 256 --io-kib IO_KIB \
  --process PROCESSES --npu-count NPU_COUNT \
  --iov-batch 1 --scatter-file \
  --depth 512 --total-depth 1023
```

Example with 8 processes and 4 KiB I/O:

```sh
sudo -E env \
  LD_LIBRARY_PATH=/usr/local/Ascend/cann-8.5.2/aarch64-linux/lib64:/usr/local/Ascend/ascend-toolkit/latest/lib64 \
  ASCEND_ACL_LIB=/usr/local/Ascend/ascend-toolkit/latest/lib64/libascendcl.so \
  ./perf/bench --dir /mnt/data/xds-perf/data --op read \
  --file-mib 256 --io-kib 4 \
  --process 8 --npu-count 8 \
  --iov-batch 1 --scatter-file \
  --depth 512 --total-depth 1023
```

Expected `RESULT` values:

- `depth=min(512, ceil(1023 / processes))`
- `total_depth=512` for 1 process, else `1023`
- `scatter_file=1`
- `iov_batch=1`

Reference result, MiB/s:

| Processes | NPU | 4K | 8K | 16K | 32K | 64K |
|---:|---:|---:|---:|---:|---:|---:|
| 1 | 1 | 1495.80 | 2920.46 | 4611.48 | 11885.92 | 13407.98 |
| 2 | 2 | 2527.79 | 4470.82 | 11679.14 | 13250.60 | 13270.56 |
| 3 | 3 | 2769.59 | 4308.78 | 10462.63 | 13332.95 | 13308.49 |
| 4 | 4 | 4143.30 | 6504.16 | 11310.05 | 13311.94 | 13245.52 |
| 5 | 5 | 3995.10 | 7496.45 | 13143.20 | 13238.73 | 13270.53 |
| 6 | 6 | 5341.23 | 10415.34 | 12478.25 | 13355.99 | 13232.02 |
| 7 | 7 | 5184.47 | 10089.43 | 12891.04 | 13329.44 | 13285.89 |
| 8 | 8 | 6294.58 | 11151.29 | 13203.00 | 13329.42 | 13311.49 |
| 16 | 8 | 10311.45 | 13287.19 | 13187.42 | 13342.08 | 13248.43 |

Intermediate scatter-file points can vary between runs. Use the raw worker
lines and a repeat run when one point looks different from the trend.

## Test 3: nds_multi_range_perf

This test runs the multi-range direct-I/O benchmark on NPU 0. Each IOCB has
128 vectors, one for each 64 MiB HBM range. The target is one file on the
RAID0 device `/dev/md0`. The benchmark prefaults the single target before each
case because the computed file size changes with the IOCB count and gap.

CPU selection:

- NPU 0 is PCI `0000:c1:00.0`, NUMA node 6, local CPUs `144-167`.
- CPU 146 was selected. It is local to NPU 0 and had zero NVMe IRQ counts in
  `/proc/interrupts` at selection time.
- Check the current NVMe IRQ counts again before a new run.

Build:

```sh
cd ~/code/p2pdma/xds
source /usr/local/Ascend/ascend-toolkit/set_env.sh
make -C perf nds_multi_range_perf
sudo insmod ./p2p_dev.ko hbm_bar=4 pagemap_align=0
```

| Item | Value |
|---|---|
| Target | `/mnt/data/xds-perf/nds/nds-multi-range.bin` |
| Target device | `/dev/md0` RAID0 over `nvme0n1` and `nvme1n1`, 512 KiB chunk |
| Pinned CPU | `taskset -c 146` |
| NPU | `--npu-device 0` |
| Ranges | 128 |
| Range size | 64 MiB |
| HBM total | 8 GiB |
| IOCB depth | 128 |
| IOCB gap | 128 KiB |
| IO block sizes | 4K, 8K, 16K, 32K, 64K, 128K |
| Payload | 1 GiB per case |
| Warmup | 1 pass |
| Repeat | 3 passes |
| Report | Median of the 3 measured passes |

Command template:

```sh
sudo -E env \
  LD_LIBRARY_PATH=/usr/local/Ascend/cann-8.5.2/aarch64-linux/lib64:/usr/local/Ascend/ascend-toolkit/latest/lib64 \
  ASCEND_ACL_LIB=/usr/local/Ascend/ascend-toolkit/latest/lib64/libascendcl.so \
  taskset -c 146 ./perf/nds_multi_range_perf \
  --target /mnt/data/xds-perf/nds/nds-multi-range.bin \
  --op read --ranges 128 --range-size 64M \
  --iocb-gap 128K --io-cb-depth 128 \
  --warmup 1 --repeat 3 \
  --io-size IO_SIZE --io-cb-count IOCB_COUNT \
  --npu-device 0 --prefault
```

Case table:

| IO size | IOCB bytes | `--io-cb-count` | Expected block requests split to 128 KiB |
|---:|---:|---:|---:|
| 4K | 512 KiB | 2048 | 8192 |
| 8K | 1 MiB | 1024 | 8192 |
| 16K | 2 MiB | 512 | 8192 |
| 32K | 4 MiB | 256 | 8192 |
| 64K | 8 MiB | 128 | 8192 |
| 128K | 16 MiB | 64 | 8192 |

Expected `RESULT` checks:

- Exit code is 0.
- `bytes=1073741824` (1 GiB).
- `iocb_bytes=128 * IO_SIZE`.
- `iocbs` equals `--io-cb-count`.
- `vectors = iocbs * 128`.
- `ranges=128`, `io_cb_depth=128`.
- The target line shows `device=0`.
- There is 1 `WARMUP` line and 3 `RUN` lines.

Queue limit note:

- `/sys/block/md0/queue/max_sectors_kb=128`
- `/sys/block/md0/queue/max_hw_sectors_kb=128`
- `/sys/block/md0/queue/max_segments=33`
- `nvme0n1` and `nvme1n1` also have `max_sectors_kb=128` and
  `max_hw_sectors_kb=128`.

Each 0.5–16 MiB IOCB is split at the 128 KiB queue limit. Each 1 GiB case
sends about 8192 block requests of at most 128 KiB. Larger IO block sizes
reduce CPU overhead but do not increase the maximum block request size.

Reference result:

| IO block | IOCB bytes | `io-cb-count` | MiB/s | IOCBs/s | Vectors/s | proc CPU % |
|---:|---:|---:|---:|---:|---:|---:|
| 4K | 512 KiB | 2048 | 12425.42 | 24850.8 | 3180908.5 | 50.17 |
| 8K | 1024 KiB | 1024 | 11905.84 | 11905.8 | 1523947.0 | 33.89 |
| 16K | 2048 KiB | 512 | 12182.26 | 6091.1 | 779664.5 | 25.18 |
| 32K | 4096 KiB | 256 | 12284.71 | 3071.2 | 393110.6 | 21.31 |
| 64K | 8192 KiB | 128 | 11622.75 | 1452.8 | 185964.0 | 18.20 |
| 128K | 16384 KiB | 64 | 11347.05 | 709.2 | 90776.4 | 14.96 |

`proc CPU %` is the median process CPU time divided by pass wall time, times
100. It counts user and kernel time of the benchmark process only. It does not
include hard IRQ or softirq time.
