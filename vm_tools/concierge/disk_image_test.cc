// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "vm_tools/concierge/disk_image.h"

#include <archive.h>
#include <archive_entry.h>
#include <fcntl.h>
#include <zstd.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <base/containers/span.h>
#include <base/files/file.h>
#include <base/files/file_path.h>
#include <base/files/file_util.h>
#include <base/files/scoped_file.h>
#include <base/files/scoped_temp_dir.h>
#include <base/posix/eintr_wrapper.h>
#include <gtest/gtest.h>
#include <vm_applications/apps.pb.h>
#include <vm_concierge/concierge_service.pb.h>

#include "vm_tools/common/vm_id.h"
#include "vm_tools/concierge/byte_unit.h"

namespace vm_tools::concierge {
namespace {

constexpr uint32_t kZstdVmMetadataSkippableFrameMagic = 0x184D2A55;
constexpr uint32_t kZstdSeekSkippableFrameMagic = 0x184D2A5E;
constexpr uint32_t kZstdGenericSkippableFrameMagic = 0x184D2A50;
constexpr uint32_t kZstdSeekFooterMagic = 0x8F92EAB1;
constexpr char kVmMetadataMagic[] = "CROSVMEXPMETA";

struct __attribute__((packed)) SeekTableFooter {
  uint32_t num_of_frames;
  uint8_t seek_table_descriptor;
  uint32_t magic;
};
static_assert(sizeof(SeekTableFooter) == 9);

struct __attribute__((packed)) SeekTableEntryWithChecksum {
  uint32_t compressed_size;
  uint32_t decompressed_size;
  uint32_t checksum;
};
static_assert(sizeof(SeekTableEntryWithChecksum) == 12);

// Builds an 8 MiB skewed disk image: 2 MiB of deterministic pseudo-random
// incompressible data followed by 6 MiB of zeros.
std::vector<uint8_t> MakeSkewedDiskImage() {
  std::vector<uint8_t> data(MiB(8), 0);
  uint32_t state = 0x12345678;
  for (size_t i = 0; i < static_cast<size_t>(MiB(2)); ++i) {
    state = state * 1664525u + 1013904223u;
    data[i] = static_cast<uint8_t>(state >> 24);
  }
  return data;
}

std::vector<uint8_t> CompressSingleFrameZstd(const std::vector<uint8_t>& src) {
  size_t bound = ZSTD_compressBound(src.size());
  std::vector<uint8_t> dst(bound);
  size_t compressed_size =
      ZSTD_compress(dst.data(), dst.size(), src.data(), src.size(), 3);
  EXPECT_FALSE(ZSTD_isError(compressed_size))
      << ZSTD_getErrorName(compressed_size);
  dst.resize(compressed_size);
  return dst;
}

std::vector<uint8_t> CompressStreamingZstdNoContentSize(
    const std::vector<uint8_t>& src) {
  std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)> cctx(ZSTD_createCCtx(),
                                                            &ZSTD_freeCCtx);
  EXPECT_NE(cctx, nullptr);

  std::vector<uint8_t> dst;
  std::vector<uint8_t> out_buf(ZSTD_CStreamOutSize());

  // Stream in 64 KiB chunks with ZSTD_e_continue before ZSTD_e_end so libzstd
  // does not emit frameContentSize in the frame header.
  const size_t chunk_size = KiB(64);
  for (size_t offset = 0; offset < src.size(); offset += chunk_size) {
    size_t len = std::min(chunk_size, src.size() - offset);
    ZSTD_inBuffer in{src.data() + offset, len, 0};
    ZSTD_EndDirective mode =
        (offset + len == src.size()) ? ZSTD_e_end : ZSTD_e_continue;
    size_t remaining = 1;
    while (in.pos < in.size || (mode == ZSTD_e_end && remaining != 0)) {
      ZSTD_outBuffer out{out_buf.data(), out_buf.size(), 0};
      remaining = ZSTD_compressStream2(cctx.get(), &out, &in, mode);
      EXPECT_FALSE(ZSTD_isError(remaining)) << ZSTD_getErrorName(remaining);
      dst.insert(dst.end(), out_buf.data(), out_buf.data() + out.pos);
    }
  }
  return dst;
}

void AppendSkippableFrame(std::vector<uint8_t>& dst,
                          uint32_t magic,
                          const void* payload,
                          uint32_t payload_size) {
  size_t old_size = dst.size();
  dst.resize(old_size + 8 + payload_size);
  std::memcpy(dst.data() + old_size, &magic, sizeof(magic));
  std::memcpy(dst.data() + old_size + 4, &payload_size, sizeof(payload_size));
  if (payload_size > 0) {
    std::memcpy(dst.data() + old_size + 8, payload, payload_size);
  }
}

base::ScopedFD OpenReadFD(const base::FilePath& path) {
  return base::ScopedFD(HANDLE_EINTR(open(path.value().c_str(), O_RDONLY)));
}

class TestDiskImageOperation : public DiskImageOperation {
 public:
  explicit TestDiskImageOperation(const VmId& vm_id)
      : DiskImageOperation(vm_id) {}

  void SetStatus(DiskImageStatus status) { set_status(status); }
  void SetSourceSize(uint64_t size) { set_source_size(size); }
  void SetProcessedSize(uint64_t size) { set_processed_size(size); }

 protected:
  bool ExecuteIo(uint64_t io_limit) override { return true; }
  void Finalize() override {}
};

class DiskImageTest : public testing::Test {
 protected:
  void SetUp() override { ASSERT_TRUE(temp_dir_.CreateUniqueTempDir()); }

  base::FilePath TempPath(const std::string& name) const {
    return temp_dir_.GetPath().Append(name);
  }

  VmId TestVmId() const { return VmId("owner_id", "termina"); }

  base::ScopedTempDir temp_dir_;
};

TEST_F(DiskImageTest, SeekableZstdRoundTripUncompressedProgress) {
  std::vector<uint8_t> original = MakeSkewedDiskImage();
  base::FilePath src_path = TempPath("source.img");
  ASSERT_TRUE(base::WriteFile(src_path, original));

  {
    base::ScopedFD src_fd(
        HANDLE_EINTR(open(src_path.value().c_str(), O_WRONLY)));
    ASSERT_TRUE(src_fd.is_valid());
    ASSERT_TRUE(SetDiskImageVmType(src_fd, apps::VmType::BAGUETTE));
  }

  base::FilePath exported_path = TempPath("exported.zst");
  base::ScopedFD export_fd(HANDLE_EINTR(
      open(exported_path.value().c_str(), O_CREAT | O_RDWR | O_TRUNC, 0600)));
  ASSERT_TRUE(export_fd.is_valid());

  auto export_op = TerminaVmExportOperation::Create(
      TestVmId(), src_path, std::move(export_fd), base::ScopedFD());
  ASSERT_EQ(export_op->status(), DISK_STATUS_IN_PROGRESS)
      << export_op->failure_reason();
  while (export_op->status() == DISK_STATUS_IN_PROGRESS) {
    export_op->Run(MiB(1));
  }
  ASSERT_EQ(export_op->status(), DISK_STATUS_CREATED)
      << export_op->failure_reason();

  std::optional<int64_t> compressed_size = base::GetFileSize(exported_path);
  ASSERT_TRUE(compressed_size.has_value());
  ASSERT_GT(*compressed_size, 0);

  base::FilePath dest_path = TempPath("imported.img");
  base::ScopedFD import_fd = OpenReadFD(exported_path);
  ASSERT_TRUE(import_fd.is_valid());

  // Pass compressed size as fallback source_size; PrepareInput should override
  // it with the uncompressed size from the seek table.
  auto import_op = TerminaVmImportOperation::Create(
      std::move(import_fd), dest_path, static_cast<uint64_t>(*compressed_size),
      TestVmId(), apps::VmType::UNKNOWN);
  ASSERT_EQ(import_op->status(), DISK_STATUS_IN_PROGRESS)
      << import_op->failure_reason();
  EXPECT_EQ(import_op->source_size(), static_cast<uint64_t>(MiB(8)));

  int steps = 0;
  std::vector<int> progress_history;
  bool checked_around_2mib = false;
  while (import_op->status() == DISK_STATUS_IN_PROGRESS) {
    int64_t prev_processed = import_op->processed_size();
    import_op->Run(MiB(1));
    ++steps;
    int progress = import_op->GetProgress();
    EXPECT_GE(progress, 0);
    EXPECT_LE(progress, 100);
    if (!progress_history.empty()) {
      EXPECT_GE(progress, progress_history.back());
    }
    progress_history.push_back(progress);

    if (import_op->status() == DISK_STATUS_IN_PROGRESS) {
      EXPECT_LE(progress, 99);
      int64_t delta = import_op->processed_size() - prev_processed;
      // Each Run(MiB(1)) should process ~1 MiB uncompressed, even in the
      // 6 MiB zero tail, rather than consuming the entire tail in one call.
      EXPECT_LE(delta, MiB(2));
      if (import_op->processed_size() >= MiB(2) &&
          import_op->processed_size() < MiB(3) && !checked_around_2mib) {
        checked_around_2mib = true;
        EXPECT_GE(progress, 20);
        EXPECT_LE(progress, 35);
      }
    }
  }

  EXPECT_TRUE(checked_around_2mib);
  EXPECT_GE(steps, 8);
  EXPECT_EQ(import_op->status(), DISK_STATUS_CREATED)
      << import_op->failure_reason();
  EXPECT_EQ(import_op->GetProgress(), 100);

  std::optional<std::vector<uint8_t>> imported =
      base::ReadFileToBytes(dest_path);
  ASSERT_TRUE(imported.has_value());
  EXPECT_EQ(*imported, original);

  std::optional<apps::VmType> vm_type = GetDiskImageVmType(dest_path.value());
  ASSERT_TRUE(vm_type.has_value());
  EXPECT_EQ(*vm_type, apps::VmType::BAGUETTE);
}

TEST_F(DiskImageTest, SeekableZstdChecksumEntriesWithoutMetadata) {
  std::vector<uint8_t> original = MakeSkewedDiskImage();

  // Build two 4 MiB frames and a seek table with checksum_flag = 1 (12-byte
  // entries, descriptor = 0x80) and no CROSVMEXPMETA skippable frame.
  std::vector<uint8_t> part1(original.begin(), original.begin() + MiB(4));
  std::vector<uint8_t> part2(original.begin() + MiB(4), original.end());
  std::vector<uint8_t> frame1 = CompressSingleFrameZstd(part1);
  std::vector<uint8_t> frame2 = CompressSingleFrameZstd(part2);

  std::vector<uint8_t> archive_bytes;
  archive_bytes.insert(archive_bytes.end(), frame1.begin(), frame1.end());
  archive_bytes.insert(archive_bytes.end(), frame2.begin(), frame2.end());

  std::vector<uint8_t> seek_payload(2 * sizeof(SeekTableEntryWithChecksum) +
                                    sizeof(SeekTableFooter));
  SeekTableEntryWithChecksum entries[2] = {
      {static_cast<uint32_t>(frame1.size()),
       static_cast<uint32_t>(part1.size()), 0x11111111u},
      {static_cast<uint32_t>(frame2.size()),
       static_cast<uint32_t>(part2.size()), 0x22222222u},
  };
  SeekTableFooter footer{
      .num_of_frames = 2,
      .seek_table_descriptor = 0x80,
      .magic = kZstdSeekFooterMagic,
  };
  std::memcpy(seek_payload.data(), entries, sizeof(entries));
  std::memcpy(seek_payload.data() + sizeof(entries), &footer, sizeof(footer));
  AppendSkippableFrame(archive_bytes, kZstdSeekSkippableFrameMagic,
                       seek_payload.data(),
                       static_cast<uint32_t>(seek_payload.size()));

  base::FilePath src_path = TempPath("checksum_seek.zst");
  ASSERT_TRUE(base::WriteFile(src_path, archive_bytes));
  base::FilePath dest_path = TempPath("dest.img");

  auto import_op = TerminaVmImportOperation::Create(
      OpenReadFD(src_path), dest_path, archive_bytes.size(), TestVmId(),
      apps::VmType::TERMINA);
  ASSERT_EQ(import_op->status(), DISK_STATUS_IN_PROGRESS)
      << import_op->failure_reason();
  EXPECT_EQ(import_op->source_size(), static_cast<uint64_t>(MiB(8)));

  while (import_op->status() == DISK_STATUS_IN_PROGRESS) {
    import_op->Run(MiB(1));
  }
  ASSERT_EQ(import_op->status(), DISK_STATUS_CREATED)
      << import_op->failure_reason();
  EXPECT_EQ(import_op->GetProgress(), 100);

  std::optional<std::vector<uint8_t>> imported =
      base::ReadFileToBytes(dest_path);
  ASSERT_TRUE(imported.has_value());
  EXPECT_EQ(*imported, original);
}

TEST_F(DiskImageTest, SingleFrameZstdWithFrameContentSize) {
  std::vector<uint8_t> original = MakeSkewedDiskImage();
  std::vector<uint8_t> compressed = CompressSingleFrameZstd(original);
  ASSERT_NE(ZSTD_getFrameContentSize(compressed.data(), compressed.size()),
            ZSTD_CONTENTSIZE_UNKNOWN);

  base::FilePath src_path = TempPath("single_frame.zst");
  ASSERT_TRUE(base::WriteFile(src_path, compressed));
  base::FilePath dest_path = TempPath("dest.img");

  auto import_op = TerminaVmImportOperation::Create(
      OpenReadFD(src_path), dest_path, compressed.size(), TestVmId(),
      apps::VmType::BAGUETTE);
  ASSERT_EQ(import_op->status(), DISK_STATUS_IN_PROGRESS)
      << import_op->failure_reason();
  EXPECT_EQ(import_op->source_size(), static_cast<uint64_t>(MiB(8)));

  bool checked_around_2mib = false;
  int steps = 0;
  while (import_op->status() == DISK_STATUS_IN_PROGRESS) {
    import_op->Run(MiB(1));
    ++steps;
    if (import_op->status() == DISK_STATUS_IN_PROGRESS &&
        import_op->processed_size() >= MiB(2) &&
        import_op->processed_size() < MiB(3) && !checked_around_2mib) {
      checked_around_2mib = true;
      int progress = import_op->GetProgress();
      EXPECT_GE(progress, 20);
      EXPECT_LE(progress, 35);
    }
  }

  EXPECT_TRUE(checked_around_2mib);
  EXPECT_GE(steps, 8);
  ASSERT_EQ(import_op->status(), DISK_STATUS_CREATED)
      << import_op->failure_reason();

  std::optional<std::vector<uint8_t>> imported =
      base::ReadFileToBytes(dest_path);
  ASSERT_TRUE(imported.has_value());
  EXPECT_EQ(*imported, original);
}

TEST_F(DiskImageTest, StreamingZstdFallbackToCompressedSize) {
  std::vector<uint8_t> original = MakeSkewedDiskImage();
  std::vector<uint8_t> compressed =
      CompressStreamingZstdNoContentSize(original);
  ASSERT_EQ(ZSTD_getFrameContentSize(compressed.data(), compressed.size()),
            ZSTD_CONTENTSIZE_UNKNOWN);

  base::FilePath src_path = TempPath("streaming.zst");
  ASSERT_TRUE(base::WriteFile(src_path, compressed));

  for (uint64_t caller_source_size :
       {static_cast<uint64_t>(compressed.size()), uint64_t{0}}) {
    base::FilePath dest_path =
        TempPath("dest_" + std::to_string(caller_source_size) + ".img");
    auto import_op = TerminaVmImportOperation::Create(
        OpenReadFD(src_path), dest_path, caller_source_size, TestVmId(),
        apps::VmType::TERMINA);
    ASSERT_EQ(import_op->status(), DISK_STATUS_IN_PROGRESS)
        << import_op->failure_reason();
    EXPECT_EQ(import_op->source_size(),
              static_cast<uint64_t>(compressed.size()));

    int steps = 0;
    int prev_progress = 0;
    bool saw_nonzero_progress = false;
    while (import_op->status() == DISK_STATUS_IN_PROGRESS) {
      import_op->Run(MiB(1));
      ++steps;
      int progress = import_op->GetProgress();
      EXPECT_GE(progress, prev_progress);
      if (import_op->status() == DISK_STATUS_IN_PROGRESS) {
        EXPECT_LE(progress, 99);
        if (progress > 0) {
          saw_nonzero_progress = true;
        }
      } else {
        EXPECT_LE(progress, 100);
      }
      prev_progress = progress;
    }

    EXPECT_TRUE(saw_nonzero_progress);
    EXPECT_GE(steps, 8);
    ASSERT_EQ(import_op->status(), DISK_STATUS_CREATED)
        << import_op->failure_reason();
    EXPECT_EQ(import_op->GetProgress(), 100);

    std::optional<std::vector<uint8_t>> imported =
        base::ReadFileToBytes(dest_path);
    ASSERT_TRUE(imported.has_value());
    EXPECT_EQ(*imported, original);
  }
}

TEST_F(DiskImageTest, LegacyZipArchiveUsesEntryUncompressedSize) {
  std::vector<uint8_t> original = MakeSkewedDiskImage();
  base::FilePath zip_path = TempPath("legacy.zip");
  base::FilePath dest_path = TempPath("termina.img");

  {
    ArchiveWriter writer(archive_write_new());
    ASSERT_NE(writer, nullptr);
    ASSERT_EQ(archive_write_set_format_zip(writer.get()), ARCHIVE_OK);
    ASSERT_EQ(
        archive_write_open_filename(writer.get(), zip_path.value().c_str()),
        ARCHIVE_OK);

    struct archive_entry* entry = archive_entry_new();
    ASSERT_NE(entry, nullptr);
    archive_entry_set_pathname(entry, dest_path.BaseName().value().c_str());
    archive_entry_set_size(entry, original.size());
    archive_entry_set_filetype(entry, AE_IFREG);
    archive_entry_set_perm(entry, 0644);
    ASSERT_EQ(archive_write_header(writer.get(), entry), ARCHIVE_OK);
    archive_entry_free(entry);

    size_t written = 0;
    while (written < original.size()) {
      ssize_t ret = archive_write_data(writer.get(), original.data() + written,
                                       original.size() - written);
      ASSERT_GT(ret, 0);
      written += static_cast<size_t>(ret);
    }
    ASSERT_EQ(archive_write_finish_entry(writer.get()), ARCHIVE_OK);
    ASSERT_EQ(archive_write_close(writer.get()), ARCHIVE_OK);
  }

  std::optional<int64_t> zip_size = base::GetFileSize(zip_path);
  ASSERT_TRUE(zip_size.has_value());
  ASSERT_GT(*zip_size, 0);

  auto import_op = TerminaVmImportOperation::Create(
      OpenReadFD(zip_path), dest_path, static_cast<uint64_t>(*zip_size),
      TestVmId(), apps::VmType::TERMINA);
  ASSERT_EQ(import_op->status(), DISK_STATUS_IN_PROGRESS)
      << import_op->failure_reason();

  import_op->Run(MiB(1));
  ASSERT_EQ(import_op->status(), DISK_STATUS_IN_PROGRESS)
      << import_op->failure_reason();
  EXPECT_EQ(import_op->source_size(), static_cast<uint64_t>(MiB(8)));

  int prev_progress = import_op->GetProgress();
  EXPECT_GT(prev_progress, 0);
  EXPECT_LT(prev_progress, 30);

  while (import_op->status() == DISK_STATUS_IN_PROGRESS) {
    import_op->Run(MiB(1));
    int progress = import_op->GetProgress();
    EXPECT_GE(progress, prev_progress);
    if (import_op->status() == DISK_STATUS_IN_PROGRESS) {
      EXPECT_LE(progress, 99);
    } else {
      EXPECT_LE(progress, 100);
    }
    prev_progress = progress;
  }

  ASSERT_EQ(import_op->status(), DISK_STATUS_CREATED)
      << import_op->failure_reason();
  EXPECT_EQ(import_op->GetProgress(), 100);

  std::optional<std::vector<uint8_t>> imported =
      base::ReadFileToBytes(dest_path);
  ASSERT_TRUE(imported.has_value());
  EXPECT_EQ(*imported, original);
}

TEST_F(DiskImageTest, MultiFrameNonSeekableZstdClampsProgress) {
  std::vector<uint8_t> original = MakeSkewedDiskImage();
  std::vector<uint8_t> part1(original.begin(), original.begin() + MiB(4));
  std::vector<uint8_t> part2(original.begin() + MiB(4), original.end());
  std::vector<uint8_t> frame1 = CompressSingleFrameZstd(part1);
  std::vector<uint8_t> frame2 = CompressSingleFrameZstd(part2);

  std::vector<uint8_t> combined;
  combined.insert(combined.end(), frame1.begin(), frame1.end());
  combined.insert(combined.end(), frame2.begin(), frame2.end());

  base::FilePath src_path = TempPath("multi_frame.zst");
  ASSERT_TRUE(base::WriteFile(src_path, combined));
  base::FilePath dest_path = TempPath("dest.img");

  auto import_op = TerminaVmImportOperation::Create(
      OpenReadFD(src_path), dest_path, combined.size(), TestVmId(),
      apps::VmType::TERMINA);
  ASSERT_EQ(import_op->status(), DISK_STATUS_IN_PROGRESS)
      << import_op->failure_reason();

  while (import_op->status() == DISK_STATUS_IN_PROGRESS) {
    import_op->Run(MiB(1));
    int progress = import_op->GetProgress();
    EXPECT_GE(progress, 0);
    if (import_op->status() == DISK_STATUS_IN_PROGRESS) {
      EXPECT_LE(progress, 99);
    } else {
      EXPECT_LE(progress, 100);
    }
  }

  ASSERT_EQ(import_op->status(), DISK_STATUS_CREATED)
      << import_op->failure_reason();
  EXPECT_EQ(import_op->GetProgress(), 100);

  std::optional<std::vector<uint8_t>> imported =
      base::ReadFileToBytes(dest_path);
  ASSERT_TRUE(imported.has_value());
  EXPECT_EQ(*imported, original);
}

TEST_F(DiskImageTest, IncompressibleMultiFrameZstdFallsBackToCompressedSize) {
  std::vector<uint8_t> part1(MiB(2));
  std::vector<uint8_t> part2(MiB(2));
  uint32_t state = 0x87654321;
  for (uint8_t& b : part1) {
    state = state * 1664525u + 1013904223u;
    b = static_cast<uint8_t>(state >> 24);
  }
  for (uint8_t& b : part2) {
    state = state * 1664525u + 1013904223u;
    b = static_cast<uint8_t>(state >> 24);
  }

  std::vector<uint8_t> frame1 = CompressSingleFrameZstd(part1);
  std::vector<uint8_t> frame2 = CompressSingleFrameZstd(part2);
  std::vector<uint8_t> combined;
  combined.insert(combined.end(), frame1.begin(), frame1.end());
  combined.insert(combined.end(), frame2.begin(), frame2.end());
  ASSERT_GT(combined.size(), ZSTD_compressBound(part1.size()));

  base::FilePath src_path = TempPath("incompressible_multi_frame.zst");
  ASSERT_TRUE(base::WriteFile(src_path, combined));
  base::FilePath dest_path = TempPath("dest.img");

  auto import_op = TerminaVmImportOperation::Create(
      OpenReadFD(src_path), dest_path, combined.size(), TestVmId(),
      apps::VmType::TERMINA);
  ASSERT_EQ(import_op->status(), DISK_STATUS_IN_PROGRESS)
      << import_op->failure_reason();
  // file_size exceeds ZSTD_compressBound(frame1), so PrepareInput should skip
  // frame 1's frameContentSize and fall back to compressed size.
  EXPECT_EQ(import_op->source_size(), combined.size());

  int prev_progress = 0;
  while (import_op->status() == DISK_STATUS_IN_PROGRESS) {
    import_op->Run(MiB(1));
    int progress = import_op->GetProgress();
    EXPECT_GE(progress, prev_progress);
    if (import_op->status() == DISK_STATUS_IN_PROGRESS) {
      EXPECT_LE(progress, 99);
    } else {
      EXPECT_LE(progress, 100);
    }
    prev_progress = progress;
  }

  ASSERT_EQ(import_op->status(), DISK_STATUS_CREATED)
      << import_op->failure_reason();
  EXPECT_EQ(import_op->GetProgress(), 100);

  std::vector<uint8_t> expected;
  expected.insert(expected.end(), part1.begin(), part1.end());
  expected.insert(expected.end(), part2.begin(), part2.end());
  std::optional<std::vector<uint8_t>> imported =
      base::ReadFileToBytes(dest_path);
  ASSERT_TRUE(imported.has_value());
  EXPECT_EQ(*imported, expected);
}

TEST_F(DiskImageTest, MalformedSeekTablesFallBackSafely) {
  std::vector<uint8_t> original(MiB(1), 0x5A);
  std::vector<uint8_t> base_zstd = CompressStreamingZstdNoContentSize(original);
  ASSERT_EQ(ZSTD_getFrameContentSize(base_zstd.data(), base_zstd.size()),
            ZSTD_CONTENTSIZE_UNKNOWN);

  auto run_malformed_case = [&](const std::string& case_name,
                                const std::vector<uint8_t>& crafted_archive) {
    SCOPED_TRACE(case_name);
    base::FilePath src_path = TempPath(case_name + ".zst");
    ASSERT_TRUE(base::WriteFile(src_path, crafted_archive));
    base::FilePath dest_path = TempPath(case_name + "_dest.img");

    auto import_op = TerminaVmImportOperation::Create(
        OpenReadFD(src_path), dest_path, crafted_archive.size(), TestVmId(),
        apps::VmType::TERMINA);
    ASSERT_EQ(import_op->status(), DISK_STATUS_IN_PROGRESS)
        << import_op->failure_reason();
    EXPECT_EQ(import_op->source_size(), crafted_archive.size());

    while (import_op->status() == DISK_STATUS_IN_PROGRESS) {
      import_op->Run(MiB(1));
      int progress = import_op->GetProgress();
      EXPECT_GE(progress, 0);
      if (import_op->status() == DISK_STATUS_IN_PROGRESS) {
        EXPECT_LE(progress, 99);
      } else {
        EXPECT_LE(progress, 100);
      }
    }
    ASSERT_EQ(import_op->status(), DISK_STATUS_CREATED)
        << import_op->failure_reason();
    EXPECT_EQ(import_op->GetProgress(), 100);

    std::optional<std::vector<uint8_t>> imported =
        base::ReadFileToBytes(dest_path);
    ASSERT_TRUE(imported.has_value());
    EXPECT_EQ(*imported, original);
  };

  // 1. Bad skippable magic (valid generic skippable frame) with matching
  // footer.
  {
    std::vector<uint8_t> buf = base_zstd;
    std::vector<uint8_t> payload(8 + sizeof(SeekTableFooter));
    TerminaVmExportOperation::SeekTableEntry entry{
        static_cast<uint32_t>(base_zstd.size()),
        static_cast<uint32_t>(original.size())};
    SeekTableFooter footer{1, 0, kZstdSeekFooterMagic};
    std::memcpy(payload.data(), &entry, sizeof(entry));
    std::memcpy(payload.data() + sizeof(entry), &footer, sizeof(footer));
    AppendSkippableFrame(buf, kZstdGenericSkippableFrameMagic, payload.data(),
                         static_cast<uint32_t>(payload.size()));
    run_malformed_case("bad_skippable_magic", buf);
  }

  // 2. Mismatched frame_size: seek_table_start lands on payload[0..7] with the
  // expected skippable magic but a bogus content size, exercising
  // seek_header[1] validation while keeping the outer frame valid.
  {
    std::vector<uint8_t> buf = base_zstd;
    std::vector<uint8_t> payload(16 + sizeof(SeekTableFooter), 0);
    uint32_t fake_seek_header[2] = {kZstdSeekSkippableFrameMagic, 0x12345678u};
    TerminaVmExportOperation::SeekTableEntry entry{
        static_cast<uint32_t>(base_zstd.size()),
        static_cast<uint32_t>(original.size())};
    SeekTableFooter footer{1, 0, kZstdSeekFooterMagic};
    std::memcpy(payload.data(), fake_seek_header, sizeof(fake_seek_header));
    std::memcpy(payload.data() + 8, &entry, sizeof(entry));
    std::memcpy(payload.data() + 16, &footer, sizeof(footer));
    AppendSkippableFrame(buf, kZstdSeekSkippableFrameMagic, payload.data(),
                         static_cast<uint32_t>(payload.size()));
    run_malformed_case("mismatched_frame_size", buf);
  }

  // 3. num_of_frames exceeding file_size.
  {
    std::vector<uint8_t> buf = base_zstd;
    SeekTableFooter footer{0x10000000u, 0, kZstdSeekFooterMagic};
    AppendSkippableFrame(buf, kZstdSeekSkippableFrameMagic, &footer,
                         sizeof(footer));
    run_malformed_case("num_frames_exceeds_file_size", buf);
  }

  // 4. Non-zero reserved descriptor bits.
  {
    std::vector<uint8_t> buf = base_zstd;
    std::vector<uint8_t> payload(8 + sizeof(SeekTableFooter));
    TerminaVmExportOperation::SeekTableEntry entry{
        static_cast<uint32_t>(base_zstd.size()),
        static_cast<uint32_t>(original.size())};
    SeekTableFooter footer{1, 0x04, kZstdSeekFooterMagic};
    std::memcpy(payload.data(), &entry, sizeof(entry));
    std::memcpy(payload.data() + sizeof(entry), &footer, sizeof(footer));
    AppendSkippableFrame(buf, kZstdSeekSkippableFrameMagic, payload.data(),
                         static_cast<uint32_t>(payload.size()));
    run_malformed_case("nonzero_reserved_descriptor", buf);
  }

  // 5. Compressed size exceeds seek_table_start.
  {
    std::vector<uint8_t> buf = base_zstd;
    std::vector<uint8_t> payload(8 + sizeof(SeekTableFooter));
    TerminaVmExportOperation::SeekTableEntry entry{0xFFFFFFFFu, 0xFFFFFFFFu};
    SeekTableFooter footer{1, 0, kZstdSeekFooterMagic};
    std::memcpy(payload.data(), &entry, sizeof(entry));
    std::memcpy(payload.data() + sizeof(entry), &footer, sizeof(footer));
    AppendSkippableFrame(buf, kZstdSeekSkippableFrameMagic, payload.data(),
                         static_cast<uint32_t>(payload.size()));
    run_malformed_case("compressed_size_exceeds_file", buf);
  }

  // 6. Valid compressed size but zero total decompressed size.
  {
    std::vector<uint8_t> buf = base_zstd;
    std::vector<uint8_t> payload(8 + sizeof(SeekTableFooter));
    TerminaVmExportOperation::SeekTableEntry entry{
        static_cast<uint32_t>(base_zstd.size()), 0u};
    SeekTableFooter footer{1, 0, kZstdSeekFooterMagic};
    std::memcpy(payload.data(), &entry, sizeof(entry));
    std::memcpy(payload.data() + sizeof(entry), &footer, sizeof(footer));
    AppendSkippableFrame(buf, kZstdSeekSkippableFrameMagic, payload.data(),
                         static_cast<uint32_t>(payload.size()));
    run_malformed_case("zero_decompressed_size", buf);
  }

  // 7. Partial seek table covering less than seek_table_start.
  {
    std::vector<uint8_t> buf = base_zstd;
    std::vector<uint8_t> payload(8 + sizeof(SeekTableFooter));
    TerminaVmExportOperation::SeekTableEntry entry{
        static_cast<uint32_t>(base_zstd.size() - 1),
        static_cast<uint32_t>(original.size())};
    SeekTableFooter footer{1, 0, kZstdSeekFooterMagic};
    std::memcpy(payload.data(), &entry, sizeof(entry));
    std::memcpy(payload.data() + sizeof(entry), &footer, sizeof(footer));
    AppendSkippableFrame(buf, kZstdSeekSkippableFrameMagic, payload.data(),
                         static_cast<uint32_t>(payload.size()));
    run_malformed_case("partial_seek_table", buf);
  }

  // 8. Entry with zero compressed_size.
  {
    std::vector<uint8_t> buf = base_zstd;
    std::vector<uint8_t> payload(16 + sizeof(SeekTableFooter));
    TerminaVmExportOperation::SeekTableEntry entries[2] = {
        {0u, static_cast<uint32_t>(original.size())},
        {static_cast<uint32_t>(base_zstd.size()), 0u},
    };
    SeekTableFooter footer{2, 0, kZstdSeekFooterMagic};
    std::memcpy(payload.data(), entries, sizeof(entries));
    std::memcpy(payload.data() + sizeof(entries), &footer, sizeof(footer));
    AppendSkippableFrame(buf, kZstdSeekSkippableFrameMagic, payload.data(),
                         static_cast<uint32_t>(payload.size()));
    run_malformed_case("zero_compressed_size_entry", buf);
  }
}

TEST_F(DiskImageTest, RejectedSeekTableSkipsFirstFrameContentSizeFallback) {
  std::vector<uint8_t> original = MakeSkewedDiskImage();
  std::vector<uint8_t> part1(original.begin(), original.begin() + MiB(4));
  std::vector<uint8_t> part2(original.begin() + MiB(4), original.end());
  std::vector<uint8_t> frame1 = CompressSingleFrameZstd(part1);
  std::vector<uint8_t> frame2 = CompressSingleFrameZstd(part2);
  ASSERT_EQ(ZSTD_getFrameContentSize(frame1.data(), frame1.size()),
            static_cast<uint64_t>(MiB(4)));

  std::vector<uint8_t> archive_bytes;
  archive_bytes.insert(archive_bytes.end(), frame1.begin(), frame1.end());
  archive_bytes.insert(archive_bytes.end(), frame2.begin(), frame2.end());

  // append a rejected seek table (reserved descriptor bit set).
  std::vector<uint8_t> seek_payload(
      2 * sizeof(TerminaVmExportOperation::SeekTableEntry) +
      sizeof(SeekTableFooter));
  TerminaVmExportOperation::SeekTableEntry entries[2] = {
      {static_cast<uint32_t>(frame1.size()),
       static_cast<uint32_t>(part1.size())},
      {static_cast<uint32_t>(frame2.size()),
       static_cast<uint32_t>(part2.size())},
  };
  SeekTableFooter footer{2, 0x04, kZstdSeekFooterMagic};
  std::memcpy(seek_payload.data(), entries, sizeof(entries));
  std::memcpy(seek_payload.data() + sizeof(entries), &footer, sizeof(footer));
  AppendSkippableFrame(archive_bytes, kZstdSeekSkippableFrameMagic,
                       seek_payload.data(),
                       static_cast<uint32_t>(seek_payload.size()));

  base::FilePath src_path = TempPath("rejected_seek_with_fcs.zst");
  ASSERT_TRUE(base::WriteFile(src_path, archive_bytes));
  base::FilePath dest_path = TempPath("dest.img");

  auto import_op = TerminaVmImportOperation::Create(
      OpenReadFD(src_path), dest_path, archive_bytes.size(), TestVmId(),
      apps::VmType::TERMINA);
  ASSERT_EQ(import_op->status(), DISK_STATUS_IN_PROGRESS)
      << import_op->failure_reason();
  // must fall back to compressed file size rather than frame 1's 4 MiB content
  // size.
  EXPECT_EQ(import_op->source_size(), archive_bytes.size());

  while (import_op->status() == DISK_STATUS_IN_PROGRESS) {
    import_op->Run(MiB(1));
    if (import_op->status() == DISK_STATUS_IN_PROGRESS) {
      EXPECT_LE(import_op->GetProgress(), 99);
    }
  }
  ASSERT_EQ(import_op->status(), DISK_STATUS_CREATED)
      << import_op->failure_reason();
  EXPECT_EQ(import_op->GetProgress(), 100);

  std::optional<std::vector<uint8_t>> imported =
      base::ReadFileToBytes(dest_path);
  ASSERT_TRUE(imported.has_value());
  EXPECT_EQ(*imported, original);
}

TEST_F(DiskImageTest, MultiChunkSeekTableUsesUncompressedSize) {
  std::vector<uint8_t> original(MiB(1), 0x3C);
  std::vector<uint8_t> base_zstd = CompressStreamingZstdNoContentSize(original);
  ASSERT_EQ(ZSTD_getFrameContentSize(base_zstd.data(), base_zstd.size()),
            ZSTD_CONTENTSIZE_UNKNOWN);

  // append 4096 empty 8-byte skippable frames so total frame count (4097)
  // spans multiple ReadSeekTableUncompressedSize read chunks.
  constexpr uint32_t kExtraSkippableFrames = 4096;
  std::vector<uint8_t> archive_bytes = base_zstd;
  archive_bytes.reserve(base_zstd.size() + kExtraSkippableFrames * 8 +
                        (1 + kExtraSkippableFrames) * 8 + 8 +
                        sizeof(SeekTableFooter));
  for (uint32_t i = 0; i < kExtraSkippableFrames; ++i) {
    AppendSkippableFrame(archive_bytes, kZstdGenericSkippableFrameMagic,
                         nullptr, 0);
  }

  const uint32_t total_frames = 1 + kExtraSkippableFrames;
  std::vector<uint8_t> seek_payload(
      total_frames * sizeof(TerminaVmExportOperation::SeekTableEntry) +
      sizeof(SeekTableFooter));
  TerminaVmExportOperation::SeekTableEntry first_entry{
      static_cast<uint32_t>(base_zstd.size()),
      static_cast<uint32_t>(original.size())};
  std::memcpy(seek_payload.data(), &first_entry, sizeof(first_entry));
  TerminaVmExportOperation::SeekTableEntry skippable_entry{8u, 0u};
  for (uint32_t i = 0; i < kExtraSkippableFrames; ++i) {
    std::memcpy(seek_payload.data() + (1 + i) * sizeof(skippable_entry),
                &skippable_entry, sizeof(skippable_entry));
  }
  SeekTableFooter footer{total_frames, 0, kZstdSeekFooterMagic};
  std::memcpy(
      seek_payload.data() +
          total_frames * sizeof(TerminaVmExportOperation::SeekTableEntry),
      &footer, sizeof(footer));
  AppendSkippableFrame(archive_bytes, kZstdSeekSkippableFrameMagic,
                       seek_payload.data(),
                       static_cast<uint32_t>(seek_payload.size()));

  base::FilePath src_path = TempPath("multi_chunk_seek.zst");
  ASSERT_TRUE(base::WriteFile(src_path, archive_bytes));
  base::FilePath dest_path = TempPath("dest.img");

  auto import_op = TerminaVmImportOperation::Create(
      OpenReadFD(src_path), dest_path, archive_bytes.size(), TestVmId(),
      apps::VmType::TERMINA);
  ASSERT_EQ(import_op->status(), DISK_STATUS_IN_PROGRESS)
      << import_op->failure_reason();
  EXPECT_EQ(import_op->source_size(), static_cast<uint64_t>(MiB(1)));

  while (import_op->status() == DISK_STATUS_IN_PROGRESS) {
    import_op->Run(MiB(1));
  }
  ASSERT_EQ(import_op->status(), DISK_STATUS_CREATED)
      << import_op->failure_reason();
  EXPECT_EQ(import_op->GetProgress(), 100);

  std::optional<std::vector<uint8_t>> imported =
      base::ReadFileToBytes(dest_path);
  ASSERT_TRUE(imported.has_value());
  EXPECT_EQ(*imported, original);
}

TEST_F(DiskImageTest, OversizedSeekTableFallsBackAndPreservesVmTypeMetadata) {
  std::vector<uint8_t> part1(MiB(2), 0x11);
  std::vector<uint8_t> part2(MiB(2), 0x22);
  std::vector<uint8_t> frame1 = CompressSingleFrameZstd(part1);
  std::vector<uint8_t> frame2 = CompressSingleFrameZstd(part2);

  std::vector<uint8_t> prefix;
  prefix.insert(prefix.end(), frame1.begin(), frame1.end());
  prefix.insert(prefix.end(), frame2.begin(), frame2.end());

  // append CROSVMEXPMETA skippable frame for BAGUETTE right before the seek
  // table so we verify vm_type extraction still works when seek table reading
  // is skipped due to the size cap.
  std::vector<uint8_t> meta_payload(
      sizeof(kVmMetadataMagic) + sizeof(kDiskImageVmTypeXattr) + 3, 0);
  std::memcpy(meta_payload.data(), kVmMetadataMagic, sizeof(kVmMetadataMagic));
  std::memcpy(meta_payload.data() + sizeof(kVmMetadataMagic),
              kDiskImageVmTypeXattr, sizeof(kDiskImageVmTypeXattr));
  std::string vm_type_str =
      std::to_string(static_cast<int>(apps::VmType::BAGUETTE));
  ASSERT_LE(vm_type_str.size(), 2u);
  std::memcpy(meta_payload.data() + sizeof(kVmMetadataMagic) +
                  sizeof(kDiskImageVmTypeXattr),
              vm_type_str.c_str(), vm_type_str.size() + 1);
  AppendSkippableFrame(prefix, kZstdVmMetadataSkippableFrameMagic,
                       meta_payload.data(),
                       static_cast<uint32_t>(meta_payload.size()));

  // craft a sparse oversized seek table (> 32 MiB cap).
  constexpr uint32_t kOversizedFrames = static_cast<uint32_t>(MiB(32) / 8) + 1u;
  constexpr uint64_t kSeekTableBytes =
      static_cast<uint64_t>(kOversizedFrames) * 8u;
  constexpr uint32_t kFrameContentSize =
      static_cast<uint32_t>(kSeekTableBytes + sizeof(SeekTableFooter));

  base::FilePath src_path = TempPath("oversized_seek.zst");
  {
    base::File file(src_path,
                    base::File::FLAG_CREATE_ALWAYS | base::File::FLAG_WRITE);
    ASSERT_TRUE(file.IsValid());
    ASSERT_TRUE(file.WriteAndCheck(0, prefix));
    uint32_t seek_header[2] = {kZstdSeekSkippableFrameMagic, kFrameContentSize};
    int64_t seek_table_start = static_cast<int64_t>(prefix.size());
    ASSERT_TRUE(file.WriteAndCheck(seek_table_start,
                                   base::byte_span_from_ref(seek_header)));
    SeekTableFooter footer{kOversizedFrames, 0, kZstdSeekFooterMagic};
    int64_t footer_offset =
        seek_table_start + 8 + static_cast<int64_t>(kSeekTableBytes);
    ASSERT_TRUE(
        file.WriteAndCheck(footer_offset, base::byte_span_from_ref(footer)));
  }

  std::optional<int64_t> file_size = base::GetFileSize(src_path);
  ASSERT_TRUE(file_size.has_value());
  base::FilePath dest_path = TempPath("dest.img");

  auto import_op = TerminaVmImportOperation::Create(
      OpenReadFD(src_path), dest_path, static_cast<uint64_t>(*file_size),
      TestVmId(), apps::VmType::UNKNOWN);
  ASSERT_EQ(import_op->status(), DISK_STATUS_IN_PROGRESS)
      << import_op->failure_reason();
  // oversized seek table must fall back to compressed file size rather than
  // frame 1's 2 MiB frameContentSize.
  EXPECT_EQ(import_op->source_size(), static_cast<uint64_t>(*file_size));

  while (import_op->status() == DISK_STATUS_IN_PROGRESS) {
    import_op->Run(MiB(1));
    if (import_op->status() == DISK_STATUS_IN_PROGRESS) {
      EXPECT_LE(import_op->GetProgress(), 99);
    }
  }
  ASSERT_EQ(import_op->status(), DISK_STATUS_CREATED)
      << import_op->failure_reason();
  EXPECT_EQ(import_op->GetProgress(), 100);

  std::vector<uint8_t> expected;
  expected.insert(expected.end(), part1.begin(), part1.end());
  expected.insert(expected.end(), part2.begin(), part2.end());
  std::optional<std::vector<uint8_t>> imported =
      base::ReadFileToBytes(dest_path);
  ASSERT_TRUE(imported.has_value());
  EXPECT_EQ(*imported, expected);

  std::optional<apps::VmType> vm_type = GetDiskImageVmType(dest_path.value());
  ASSERT_TRUE(vm_type.has_value());
  EXPECT_EQ(*vm_type, apps::VmType::BAGUETTE);
}

TEST_F(DiskImageTest, OverwriteImportPreservesVmTypeXattr) {
  base::FilePath dest_path = TempPath("existing.img");
  std::vector<uint8_t> old_bytes(KiB(64), 0xAA);
  ASSERT_TRUE(base::WriteFile(dest_path, old_bytes));
  {
    base::ScopedFD fd(HANDLE_EINTR(open(dest_path.value().c_str(), O_WRONLY)));
    ASSERT_TRUE(fd.is_valid());
    ASSERT_TRUE(SetDiskImageVmType(fd, apps::VmType::TERMINA));
  }

  std::vector<uint8_t> new_bytes(KiB(64), 0xBB);
  std::vector<uint8_t> compressed = CompressSingleFrameZstd(new_bytes);
  base::FilePath src_path = TempPath("new_image.zst");
  ASSERT_TRUE(base::WriteFile(src_path, compressed));

  auto import_op = TerminaVmImportOperation::Create(
      OpenReadFD(src_path), dest_path, compressed.size(), TestVmId(),
      apps::VmType::BAGUETTE);
  ASSERT_EQ(import_op->status(), DISK_STATUS_IN_PROGRESS)
      << import_op->failure_reason();
  while (import_op->status() == DISK_STATUS_IN_PROGRESS) {
    import_op->Run(MiB(1));
  }
  ASSERT_EQ(import_op->status(), DISK_STATUS_CREATED)
      << import_op->failure_reason();

  std::optional<std::vector<uint8_t>> imported =
      base::ReadFileToBytes(dest_path);
  ASSERT_TRUE(imported.has_value());
  EXPECT_EQ(*imported, new_bytes);

  std::optional<apps::VmType> vm_type = GetDiskImageVmType(dest_path.value());
  ASSERT_TRUE(vm_type.has_value());
  EXPECT_EQ(*vm_type, apps::VmType::BAGUETTE);
}

TEST_F(DiskImageTest, GetProgressEdgeCases) {
  TestDiskImageOperation op(TestVmId());
  op.SetStatus(DISK_STATUS_IN_PROGRESS);

  // source_size == 0 returns 0.
  op.SetSourceSize(0);
  op.SetProcessedSize(0);
  EXPECT_EQ(op.GetProgress(), 0);
  op.SetProcessedSize(100);
  EXPECT_EQ(op.GetProgress(), 0);

  // processed_size >= source_size clamps to 99 while in progress.
  op.SetSourceSize(1000);
  op.SetProcessedSize(1000);
  EXPECT_EQ(op.GetProgress(), 99);
  op.SetProcessedSize(2500);
  EXPECT_EQ(op.GetProgress(), 99);

  // Very large uint64_t values near UINT64_MAX do not overflow and clamp to 99
  // while in progress.
  constexpr uint64_t kMax = std::numeric_limits<uint64_t>::max();
  op.SetSourceSize(kMax);
  op.SetProcessedSize(kMax / 2);
  EXPECT_EQ(op.GetProgress(), 50);

  op.SetProcessedSize(kMax - 1);
  EXPECT_EQ(op.GetProgress(), 99);

  // Completed / failed status returns 100.
  op.SetSourceSize(0);
  op.SetProcessedSize(0);
  op.SetStatus(DISK_STATUS_CREATED);
  EXPECT_EQ(op.GetProgress(), 100);
  op.SetStatus(DISK_STATUS_FAILED);
  EXPECT_EQ(op.GetProgress(), 100);
}

}  // namespace
}  // namespace vm_tools::concierge
