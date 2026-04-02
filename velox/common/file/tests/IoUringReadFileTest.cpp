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

#include <fcntl.h>

#include "velox/common/base/tests/GTestUtils.h"
#include "velox/common/file/File.h"
#include "velox/common/file/FileSystems.h"
#include "velox/common/file/IoUringReadFile.h"
#include "velox/common/testutil/TempFilePath.h"

#include "gtest/gtest.h"

using namespace facebook::velox;
using namespace facebook::velox::common::testutil;

constexpr uint64_t kOneMB = 1 << 20;

/// Total test file size: 5 ("aaaaa") + 5 ("bbbbb") + 1MB ('c') + 5 ("ddddd").
constexpr uint64_t kTestFileSize = 15 + kOneMB;

class IoUringReadFileTest : public ::testing::Test {
 protected:
  void SetUp() override {
    tempFile_ = TempFilePath::create();
    const auto& path = tempFile_->getPath();
    {
      LocalWriteFile writeFile(
          path,
          /*shouldCreateParentDirectories=*/false,
          /*shouldThrowOnFileAlreadyExists=*/false);
      writeFile.append("aaaaa");
      writeFile.append("bbbbb");
      writeFile.append(std::string(kOneMB, 'c'));
      writeFile.append("ddddd");
      writeFile.close();
    }
    readFile_ = std::make_unique<IoUringReadFile>(std::string_view(path));
  }

  std::shared_ptr<TempFilePath> tempFile_;
  std::unique_ptr<IoUringReadFile> readFile_;
};

TEST_F(IoUringReadFileTest, basicProperties) {
  EXPECT_EQ(readFile_->size(), kTestFileSize);
  EXPECT_FALSE(readFile_->hasPreadvAsync());
  EXPECT_FALSE(readFile_->shouldCoalesce());
  EXPECT_EQ(readFile_->getNaturalReadSize(), 10UL << 20);
}

TEST_F(IoUringReadFileTest, preadSmall) {
  char buffer[5];
  auto result = readFile_->pread(0, 5, buffer);
  EXPECT_EQ(result, "aaaaa");

  result = readFile_->pread(5, 5, buffer);
  EXPECT_EQ(result, "bbbbb");
}

TEST_F(IoUringReadFileTest, preadLarge) {
  std::string buffer(kOneMB, '\0');
  auto result = readFile_->pread(10, kOneMB, buffer.data());
  EXPECT_EQ(result, std::string(kOneMB, 'c'));
}

TEST_F(IoUringReadFileTest, preadAtEnd) {
  char buffer[5];
  auto result = readFile_->pread(kTestFileSize - 5, 5, buffer);
  EXPECT_EQ(result, "ddddd");
}

TEST_F(IoUringReadFileTest, preadvContiguous) {
  char bufferA[5];
  char bufferB[5];
  std::vector<folly::Range<char*>> buffers = {
      folly::Range<char*>(bufferA, 5),
      folly::Range<char*>(bufferB, 5),
  };
  auto bytesRead = readFile_->preadv(0, buffers);
  EXPECT_EQ(bytesRead, 10);
  EXPECT_EQ(std::string_view(bufferA, 5), "aaaaa");
  EXPECT_EQ(std::string_view(bufferB, 5), "bbbbb");
}

TEST_F(IoUringReadFileTest, preadvWithGaps) {
  char bufferA[5];
  char bufferC[5];
  // First buffer reads "aaaaa", null gap skips "bbbbb", third buffer reads
  // the first 5 bytes of the 'c' region.
  std::vector<folly::Range<char*>> buffers = {
      folly::Range<char*>(bufferA, 5),
      folly::Range<char*>(nullptr, 5),
      folly::Range<char*>(bufferC, 5),
  };
  auto bytesRead = readFile_->preadv(0, buffers);
  EXPECT_EQ(bytesRead, 15);
  EXPECT_EQ(std::string_view(bufferA, 5), "aaaaa");
  EXPECT_EQ(std::string_view(bufferC, 5), "ccccc");
}

TEST_F(IoUringReadFileTest, preadvAsync) {
  char bufferA[5];
  char bufferB[5];
  std::vector<folly::Range<char*>> buffers = {
      folly::Range<char*>(bufferA, 5),
      folly::Range<char*>(bufferB, 5),
  };
  auto future = readFile_->preadvAsync(0, buffers);
  auto bytesRead = std::move(future).get();
  EXPECT_EQ(bytesRead, 10);
  EXPECT_EQ(std::string_view(bufferA, 5), "aaaaa");
  EXPECT_EQ(std::string_view(bufferB, 5), "bbbbb");
}

TEST_F(IoUringReadFileTest, bytesReadTracking) {
  EXPECT_EQ(readFile_->bytesRead(), 0);

  char buffer[10];
  readFile_->pread(0, 5, buffer);
  EXPECT_EQ(readFile_->bytesRead(), 5);

  readFile_->pread(5, 5, buffer);
  EXPECT_EQ(readFile_->bytesRead(), 10);

  // Verify preadv also updates bytesRead.
  std::vector<folly::Range<char*>> buffers = {
      folly::Range<char*>(buffer, 10),
  };
  readFile_->preadv(0, buffers);
  EXPECT_EQ(readFile_->bytesRead(), 20);

  readFile_->resetBytesRead();
  EXPECT_EQ(readFile_->bytesRead(), 0);
}

TEST_F(IoUringReadFileTest, openNonExistentFile) {
  VELOX_ASSERT_THROW(
      IoUringReadFile("/tmp/velox_nonexistent_file_12345"),
      "No such file or directory");
}

TEST_F(IoUringReadFileTest, fileDescriptorConstructor) {
  const auto& path = tempFile_->getPath();
  int fd = ::open(path.c_str(), O_RDONLY);
  ASSERT_GE(fd, 0);

  {
    IoUringReadFile fdFile(static_cast<int32_t>(fd));
    EXPECT_EQ(fdFile.size(), kTestFileSize);

    char buffer[5];
    auto result = fdFile.pread(0, 5, buffer);
    EXPECT_EQ(result, "aaaaa");
  }

  // Caller retains ownership of fd, so close it here.
  ::close(fd);
}

TEST_F(IoUringReadFileTest, filesystemRegistration) {
  // Register local filesystem with io_uring backend.
  // This works because this test binary has not yet registered a local FS.
  filesystems::FileSystemOptions fsOptions;
  fsOptions.ioBackend = filesystems::LocalIoBackend::kIoUring;
  filesystems::registerLocalFileSystem(fsOptions);

  auto fs = filesystems::getFileSystem(tempFile_->getPath(), {});
  ASSERT_NE(fs, nullptr);

  auto readFile = fs->openFileForRead(tempFile_->getPath());
  ASSERT_NE(readFile, nullptr);

  char buffer[5];
  auto result = readFile->pread(0, 5, buffer);
  EXPECT_EQ(result, "aaaaa");
}

#endif // VELOX_HAS_IO_URING
