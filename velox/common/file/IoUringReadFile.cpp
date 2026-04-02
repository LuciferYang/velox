/*
 * Copyright (c) Facebook, Inc. and its affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifdef VELOX_HAS_IO_URING

#include "velox/common/file/IoUringReadFile.h"

#include <fcntl.h>
#include <unistd.h>
#include <algorithm>
#include <vector>

#include <folly/String.h>
#include <folly/portability/SysUio.h>

#include "velox/common/base/Exceptions.h"

namespace facebook::velox {

namespace {
/// Initialize io_uring ring. On failure, closes 'fd' if 'ownsFd' is true
/// and sets fd to -1 and ownsFd to false before throwing, to avoid resource
/// leaks and double-close in partially constructed objects.
void initRing(
    struct io_uring& ring,
    uint32_t queueDepth,
    int32_t& fd,
    bool& ownsFd) {
  const int rc = io_uring_queue_init(queueDepth, &ring, 0);
  if (rc != 0) {
    if (ownsFd) {
      close(fd);
      fd = -1;
      ownsFd = false;
    }
    VELOX_FAIL(
        "io_uring_queue_init failure: {}.",
        folly::errnoStr(-rc));
  }
}
} // namespace

IoUringReadFile::IoUringReadFile(
    std::string_view path,
    uint32_t queueDepth,
    bool bufferIo)
    : path_(path), ownsFd_(true), queueDepth_(queueDepth) {
  int32_t flags = O_RDONLY;
#ifdef __linux__
  if (!bufferIo) {
    flags |= O_DIRECT;
  }
#endif // __linux__
  fd_ = open(path_.c_str(), flags);
  if (fd_ < 0) {
    ownsFd_ = false;
    if (errno == ENOENT) {
      VELOX_FILE_NOT_FOUND_ERROR("No such file or directory: {}", path);
    } else {
      VELOX_FAIL(
          "open failure in IoUringReadFile constructor, {} {} {}.",
          fd_,
          path,
          folly::errnoStr(errno));
    }
  }
  const off_t ret = lseek(fd_, 0, SEEK_END);
  if (ret < 0) {
    close(fd_);
    fd_ = -1;
    ownsFd_ = false;
    VELOX_FAIL(
        "lseek failure in IoUringReadFile constructor: {} {}",
        path,
        folly::errnoStr(errno));
  }
  size_ = ret;

  initRing(ring_, queueDepth_, fd_, ownsFd_);
  ringInitialized_ = true;
}

IoUringReadFile::IoUringReadFile(int32_t fd, uint32_t queueDepth)
    : fd_(fd), ownsFd_(false), queueDepth_(queueDepth) {
  const off_t ret = lseek(fd_, 0, SEEK_END);
  VELOX_CHECK_GE(
      ret,
      0,
      "lseek failure in IoUringReadFile constructor: {}",
      folly::errnoStr(errno));
  size_ = ret;

  initRing(ring_, queueDepth_, fd_, ownsFd_);
  ringInitialized_ = true;
}

IoUringReadFile::~IoUringReadFile() {
  if (ringInitialized_) {
    io_uring_queue_exit(&ring_);
  }
  if (ownsFd_) {
    const int ret = close(fd_);
    if (ret < 0) {
      LOG(WARNING) << "close failure in IoUringReadFile destructor: " << ret
                   << ", " << folly::errnoStr(errno);
    }
  }
}

std::string_view IoUringReadFile::pread(
    uint64_t offset,
    uint64_t length,
    void* buf,
    const FileIoContext& /*context*/) const {
  bytesRead_ += length;
  struct iovec iov;
  iov.iov_base = buf;
  iov.iov_len = length;
  const uint64_t bytesRead = syncPreadv(offset, &iov, 1);
  VELOX_CHECK_EQ(
      bytesRead,
      length,
      "Short read in IoUringReadFile::pread: requested {} bytes at offset {}"
      " but got {}.",
      length,
      offset,
      bytesRead);
  return {static_cast<char*>(buf), length};
}

uint64_t IoUringReadFile::preadv(
    uint64_t offset,
    const std::vector<folly::Range<char*>>& buffers,
    const FileIoContext& /*context*/) const {
  // Scratch buffer for null (gap) ranges, matching LocalReadFile behavior.
  static thread_local std::vector<char> droppedBytes(16 * 1024);

  std::vector<struct iovec> iovecs;
  iovecs.reserve(buffers.size());
  uint64_t totalBytesRead{0};

  auto flushBatch = [&]() {
    const uint64_t bytesRead = syncPreadv(
        offset, iovecs.data(), static_cast<unsigned>(iovecs.size()));
    totalBytesRead += bytesRead;
    offset += bytesRead;
    iovecs.clear();
  };

  for (const auto& range : buffers) {
    if (!range.data()) {
      // Null buffer means skip these bytes. Fill with scratch iovec entries
      // sized up to droppedBytes capacity.
      auto skipSize = range.size();
      while (skipSize > 0) {
        if (iovecs.size() >= static_cast<size_t>(IOV_MAX)) {
          flushBatch();
        }
        const auto bytes = std::min<size_t>(droppedBytes.size(), skipSize);
        iovecs.push_back({droppedBytes.data(), bytes});
        skipSize -= bytes;
      }
    } else {
      if (iovecs.size() >= static_cast<size_t>(IOV_MAX)) {
        flushBatch();
      }
      iovecs.push_back({range.data(), range.size()});
    }
  }

  if (!iovecs.empty()) {
    flushBatch();
  }

  bytesRead_ += totalBytesRead;
  return totalBytesRead;
}

uint64_t IoUringReadFile::syncPreadv(
    uint64_t offset,
    struct iovec* iovecs,
    unsigned numIovecs) const {
  // Compute total bytes requested across all iovecs.
  uint64_t totalRequested{0};
  for (unsigned i = 0; i < numIovecs; ++i) {
    totalRequested += iovecs[i].iov_len;
  }

  uint64_t totalRead{0};
  unsigned currentIov{0};

  while (totalRead < totalRequested && currentIov < numIovecs) {
    const int64_t bytesRead = submitAndWaitReadv(
        offset + totalRead,
        &iovecs[currentIov],
        numIovecs - currentIov);

    // EOF reached.
    if (bytesRead == 0) {
      break;
    }

    totalRead += bytesRead;

    // Advance past fully consumed iovecs and adjust partially consumed ones.
    uint64_t remaining = bytesRead;
    while (remaining > 0 && currentIov < numIovecs) {
      const auto iovLen = iovecs[currentIov].iov_len;
      if (remaining >= iovLen) {
        // Fully consumed this iovec.
        remaining -= iovLen;
        ++currentIov;
      } else {
        // Partially consumed: adjust the iovec in place.
        iovecs[currentIov].iov_base =
            static_cast<char*>(iovecs[currentIov].iov_base) + remaining;
        iovecs[currentIov].iov_len -= remaining;
        remaining = 0;
      }
    }
  }

  return totalRead;
}

int64_t IoUringReadFile::submitAndWaitReadv(
    uint64_t offset,
    const struct iovec* iovecs,
    unsigned numIovecs) const {
  std::lock_guard<std::mutex> lock(ringMutex_);

  struct io_uring_sqe* sqe = io_uring_get_sqe(&ring_);
  VELOX_CHECK_NOT_NULL(
      sqe, "io_uring_get_sqe failed: submission queue is full.");

  io_uring_prep_readv(sqe, fd_, iovecs, numIovecs, offset);

  const int submitted = io_uring_submit_and_wait(&ring_, 1);
  VELOX_CHECK_GT(
      submitted,
      0,
      "io_uring_submit_and_wait failure: {}.",
      folly::errnoStr(-submitted));

  struct io_uring_cqe* cqe{nullptr};
  const int waitRet = io_uring_wait_cqe(&ring_, &cqe);
  VELOX_CHECK_EQ(
      waitRet,
      0,
      "io_uring_wait_cqe failure: {}.",
      folly::errnoStr(-waitRet));

  const int32_t result = cqe->res;
  io_uring_cqe_seen(&ring_, cqe);

  VELOX_CHECK_GE(
      result,
      0,
      "io_uring readv failed at offset {}: {}.",
      offset,
      folly::errnoStr(-result));

  return result;
}

uint64_t IoUringReadFile::size() const {
  return size_;
}

uint64_t IoUringReadFile::memoryUsage() const {
  return sizeof(struct io_uring) + sizeof(IoUringReadFile);
}

std::string IoUringReadFile::getName() const {
  if (path_.empty()) {
    return "<IoUringReadFile>";
  }
  return path_;
}

} // namespace facebook::velox

#endif // VELOX_HAS_IO_URING
