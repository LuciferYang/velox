# io_uring Docker Acceptance Test Guide

## Prerequisites

- Docker Desktop running on macOS (Linux VM kernel 5.10+)
- The io_uring implementation commits on branch `upmaster`

## Step 0: Verify io_uring kernel support

```bash
docker run --rm ubuntu:22.04 bash -c '
apt-get update -qq && apt-get install -y -qq liburing-dev gcc > /dev/null 2>&1 &&
cat > /tmp/test.c << "EOF"
#include <liburing.h>
#include <stdio.h>
int main() {
    struct io_uring ring;
    int ret = io_uring_queue_init(8, &ring, 0);
    if (ret == 0) {
        printf("io_uring: OK (kernel supports it)\n");
        io_uring_queue_exit(&ring);
        return 0;
    } else {
        printf("io_uring: FAILED (ret=%d)\n", ret);
        return 1;
    }
}
EOF
gcc /tmp/test.c -luring -o /tmp/test && /tmp/test
'
```

**Expected:** `io_uring: OK (kernel supports it)`

If it fails, try adding `--privileged` to the `docker run` command. If still failing, see troubleshooting at the end.

---

## Step 1: Start the Velox dev container

```bash
docker compose run --rm ubuntu-cpp bash
```

This mounts the repo at `/velox` and uses the pre-built `ghcr.io/facebookincubator/velox-dev:ubuntu-22.04` image.

---

## Step 2: Install liburing inside the container

```bash
apt-get update && apt-get install -y liburing-dev pkg-config
```

Verify:
```bash
pkg-config --libs liburing
```
**Expected:** `-luring`

---

## Step 3: Build Velox with io_uring enabled (debug)

```bash
cd /velox
make debug EXTRA_CMAKE_FLAGS="-DVELOX_ENABLE_IO_URING=ON"
```

Or manually:
```bash
cmake -B _build/debug \
  -DCMAKE_BUILD_TYPE=Debug \
  -DVELOX_ENABLE_IO_URING=ON \
  -GNinja
ninja -C _build/debug
```

**Expected:** Build succeeds. Look for these in the CMake output:
- `-- Found PkgConfig`
- `-- Checking for module 'liburing'` -> `-- Found liburing`

---

## Step 4: Run unit tests

```bash
cd /velox/_build/debug && ctest -R IoUringReadFile -V
```

**Expected:** All 11 tests pass:

| Test | What it verifies |
|------|-----------------|
| `basicProperties` | size, hasPreadvAsync=false, shouldCoalesce=false, naturalReadSize=10MB |
| `preadSmall` | Read "aaaaa" and "bbbbb" at offsets 0 and 5 |
| `preadLarge` | Read 1MB of 'c' at offset 10 |
| `preadAtEnd` | Read "ddddd" at end of file |
| `preadvContiguous` | Two-buffer vectorized read |
| `preadvWithGaps` | Vectorized read with null gap buffer |
| `preadvAsync` | Read via SemiFuture |
| `bytesReadTracking` | bytesRead counter increments and resets |
| `openNonExistentFile` | Throws VeloxFileNotFoundException |
| `fileDescriptorConstructor` | Construct from raw fd, read, caller closes fd |
| `filesystemRegistration` | Full path: registerLocalFileSystem(kIoUring) -> openFileForRead -> pread |

---

## Step 5: Verify build without io_uring still works

```bash
cd /velox
cmake -B _build/debug_no_uring \
  -DCMAKE_BUILD_TYPE=Debug \
  -DVELOX_ENABLE_IO_URING=OFF \
  -GNinja
ninja -C _build/debug_no_uring velox_file
```

**Expected:** Builds successfully. No io_uring references compiled.

Verify the io_uring test binary is NOT built:
```bash
ls _build/debug_no_uring/velox/common/file/tests/velox_io_uring_read_file_test 2>&1
```
**Expected:** `No such file or directory`

---

## Step 6: Run existing file tests (regression check)

```bash
cd /velox/_build/debug && ctest -R velox_file_test -V
```

**Expected:** All existing file tests pass (no regressions from our changes to FileSystems.h/cpp).

---

## Step 7: Build and run benchmarks (optional, requires a large test file)

### Build release with io_uring:

```bash
cd /velox
cmake -B _build/release \
  -DCMAKE_BUILD_TYPE=Release \
  -DVELOX_ENABLE_IO_URING=ON \
  -DVELOX_ENABLE_BENCHMARKS=ON \
  -GNinja
ninja -C _build/release velox_read_benchmark
```

### Create a test file (1GB):

```bash
dd if=/dev/urandom of=/tmp/benchmark_test_file bs=1M count=1024
```

### Run baseline (without io_uring):

```bash
/velox/_build/release/velox/benchmarks/filesystem/velox_read_benchmark \
  --path /tmp/benchmark_test_file \
  --num_threads 16
```

### Run with io_uring:

```bash
/velox/_build/release/velox/benchmarks/filesystem/velox_read_benchmark \
  --path /tmp/benchmark_test_file \
  --num_threads 16 \
  --io_uring
```

### Compare results

Key metrics:
- MB/s per read size (1.1KB, 16KB, 1MB) for each mode
- `io_uring preadv` vs `1 preadv` — single-thread and multi-thread
- Lower is better for context switches: `perf stat -e context-switches <command>`

---

## Step 8: Run with O_DIRECT (optional)

```bash
/velox/_build/release/velox/benchmarks/filesystem/velox_read_benchmark \
  --path /tmp/benchmark_test_file \
  --num_threads 16 \
  --odirect

/velox/_build/release/velox/benchmarks/filesystem/velox_read_benchmark \
  --path /tmp/benchmark_test_file \
  --num_threads 16 \
  --odirect \
  --io_uring
```

**Note:** O_DIRECT requires the test file to be on a filesystem that supports it (ext4, xfs). The Docker overlay filesystem may not support O_DIRECT. If you get errors, skip this step or bind-mount a host directory.

---

## Acceptance Criteria Summary

| # | Criterion | How to verify |
|---|-----------|---------------|
| 1 | io_uring kernel support available | Step 0 prints "OK" |
| 2 | Build succeeds with `VELOX_ENABLE_IO_URING=ON` | Step 3 completes |
| 3 | All 11 IoUringReadFile tests pass | Step 4 shows 11/11 |
| 4 | Build succeeds with `VELOX_ENABLE_IO_URING=OFF` | Step 5 compiles, no io_uring binary |
| 5 | Existing file tests pass (no regression) | Step 6 shows all pass |
| 6 | Benchmark compiles and runs | Step 7 produces MB/s output |

---

## Troubleshooting

### io_uring returns ENOSYS (ret=-38)

The Docker VM kernel doesn't support io_uring. Solutions:
1. Update Docker Desktop to latest version
2. Try `--privileged` flag
3. Use a full Linux VM instead

### io_uring returns EPERM (ret=-1)

Permission denied. Solutions:
1. Run container with `--privileged`
2. Add `--security-opt seccomp=unconfined`
3. Add to docker-compose.yml:
   ```yaml
   ubuntu-cpp:
     privileged: true
   ```

### O_DIRECT errors in benchmark

The Docker overlay filesystem may not support O_DIRECT. Either:
1. Skip `--odirect` flag
2. Bind-mount a host directory: `docker run -v /host/path:/data ...`

### Build fails finding liburing

Ensure `apt-get install -y liburing-dev pkg-config` was run inside the container. Verify with `pkg-config --libs liburing`.

### Commits not visible in container

The repo is bind-mounted. Ensure you're on the correct branch:
```bash
cd /velox && git log --oneline -5
```
