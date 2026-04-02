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

#pragma once

#ifdef VELOX_HAS_IO_URING

#include <liburing.h>
#include <mutex>
#include <string>

#include "velox/common/file/File.h"

namespace facebook::velox {

/// Read-only file backed by Linux io_uring for asynchronous I/O submission.
/// All public methods are thread-safe. The io_uring submission queue is
/// protected by a mutex so that concurrent reads are serialized at the
/// submission level.
class IoUringReadFile final : public ReadFile {
 public:
  /// Open the file at 'path' and take ownership of the resulting file
  /// descriptor. 'queueDepth' controls the io_uring submission queue size.
  /// 'bufferIo' when false uses O_DIRECT to bypass the page cache.
  IoUringReadFile(
      std::string_view path,
      uint32_t queueDepth = 64,
      bool bufferIo = true);

  /// Wrap an already-open file descriptor. The caller retains ownership of
  /// 'fd' and must ensure it outlives this object. 'queueDepth' controls
  /// the io_uring submission queue size.
  explicit IoUringReadFile(int32_t fd, uint32_t queueDepth = 64);

  ~IoUringReadFile() override;

  IoUringReadFile(const IoUringReadFile&) = delete;
  IoUringReadFile& operator=(const IoUringReadFile&) = delete;
  IoUringReadFile(IoUringReadFile&&) = delete;
  IoUringReadFile& operator=(IoUringReadFile&&) = delete;

  std::string_view pread(
      uint64_t offset,
      uint64_t length,
      void* buf,
      const FileIoContext& context = {}) const final;

  uint64_t preadv(
      uint64_t offset,
      const std::vector<folly::Range<char*>>& buffers,
      const FileIoContext& context = {}) const final;

  /// Returns false because the current implementation submits and waits
  /// synchronously on the io_uring completion queue.
  bool hasPreadvAsync() const override {
    return false;
  }

  bool shouldCoalesce() const final {
    return false;
  }

  uint64_t size() const final;

  uint64_t memoryUsage() const final;

  std::string getName() const override;

  uint64_t getNaturalReadSize() const override {
    return 10UL << 20;
  }

 private:
  /// Submit a readv via io_uring and wait for completion. Handles short
  /// reads by retrying with adjusted iovec entries until all bytes are read
  /// or EOF is reached. Returns the total number of bytes read.
  uint64_t syncPreadv(
      uint64_t offset,
      struct iovec* iovecs,
      unsigned numIovecs) const;

  /// Submit a single readv SQE and wait for the CQE. Returns the number of
  /// bytes read (>= 0) or throws on error.
  int64_t submitAndWaitReadv(
      uint64_t offset,
      const struct iovec* iovecs,
      unsigned numIovecs) const;

  /// File path (empty when constructed from fd).
  std::string path_;

  /// File descriptor. Owned when opened by path, not owned when passed in.
  int32_t fd_;

  /// Whether this object owns 'fd_' and should close it on destruction.
  bool ownsFd_;

  /// Cached file size in bytes.
  uint64_t size_;

  /// Depth of the io_uring submission queue.
  uint32_t queueDepth_;

  /// The io_uring instance. Mutable because read operations are logically
  /// const but require submitting to the ring.
  mutable struct io_uring ring_;

  /// Serializes access to 'ring_' across threads.
  mutable std::mutex ringMutex_;

  /// True after io_uring_queue_init succeeds. Guards io_uring_queue_exit
  /// in the destructor against partially constructed objects.
  bool ringInitialized_{false};
};

} // namespace facebook::velox

#endif // VELOX_HAS_IO_URING
