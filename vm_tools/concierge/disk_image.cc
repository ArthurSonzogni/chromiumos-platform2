// Copyright 2019 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "vm_tools/concierge/disk_image.h"

#include <archive.h>
#include <archive_entry.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/xattr.h>
#include <unistd.h>
#include <zstd.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

#include <base/check.h>
#include <base/files/file.h>
#include <base/files/file_util.h>
#include <base/logging.h>
#include <base/memory/ptr_util.h>
#include <base/numerics/checked_math.h>
#include <base/stl_util.h>
#include <base/strings/string_number_conversions.h>
#include <base/strings/stringprintf.h>
#include <base/uuid.h>
#include <vm_applications/apps.pb.h>
#include <vm_concierge/concierge_service.pb.h>

#include "vm_tools/concierge/byte_unit.h"
#include "vm_tools/concierge/plugin_vm_config.h"
#include "vm_tools/concierge/plugin_vm_helper.h"

namespace {

constexpr gid_t kCrosvmUGid = 299;
constexpr uint32_t kZstdMagic = 0xFD2FB528;
constexpr uint32_t kZstdVmMetadataSkippableFrameMagic = 0x184D2A55;
constexpr uint32_t kZstdSeekSkippableFrameMagic = 0x184D2A5E;
constexpr uint32_t kZstdSeekFooterMagic = 0x8F92EAB1;
constexpr char kVmMetadataMagic[] = "CROSVMEXPMETA";
// ZSTD_FRAMEHEADERSIZE_MAX is gated behind ZSTD_STATIC_LINKING_ONLY in zstd.h.
constexpr size_t kZstdFrameHeaderSizeMax = 18;
// cap synchronous seek table reads on the main dbus thread (32 MiB covers
// ~512 GiB of 128 KiB seekable frames).
constexpr uint64_t kMaxSeekTableSize =
    static_cast<uint64_t>(vm_tools::concierge::MiB(32));

bool ReadExactAt(int fd, void* buf, size_t size, off_t offset) {
  uint8_t* dst = static_cast<uint8_t*>(buf);
  size_t remaining = size;
  while (remaining > 0) {
    ssize_t bytes_read = HANDLE_EINTR(pread(fd, dst, remaining, offset));
    if (bytes_read <= 0) {
      return false;
    }
    dst += bytes_read;
    offset += bytes_read;
    remaining -= static_cast<size_t>(bytes_read);
  }
  return true;
}

std::optional<uint64_t> ReadSeekTableUncompressedSize(int fd,
                                                      off_t seek_table_start,
                                                      uint32_t num_of_frames,
                                                      bool has_checksum) {
  using SeekTableEntry =
      vm_tools::concierge::TerminaVmExportOperation::SeekTableEntry;
  if (num_of_frames == 0 || seek_table_start < 0) {
    return std::nullopt;
  }

  const size_t entry_size = has_checksum ? 12 : sizeof(SeekTableEntry);
  constexpr uint32_t kMaxEntriesPerRead = 4096;
  std::vector<uint8_t> buffer(
      static_cast<size_t>(std::min(num_of_frames, kMaxEntriesPerRead)) *
      entry_size);
  base::CheckedNumeric<uint64_t> total_compressed_size = 0;
  base::CheckedNumeric<uint64_t> total_decompressed_size = 0;

  off_t offset = seek_table_start + 8;
  uint32_t remaining = num_of_frames;
  while (remaining > 0) {
    uint32_t chunk_entries = std::min(remaining, kMaxEntriesPerRead);
    size_t chunk_bytes = static_cast<size_t>(chunk_entries) * entry_size;
    if (!ReadExactAt(fd, buffer.data(), chunk_bytes, offset)) {
      return std::nullopt;
    }

    for (uint32_t i = 0; i < chunk_entries; ++i) {
      SeekTableEntry entry;
      memcpy(&entry, buffer.data() + static_cast<size_t>(i) * entry_size,
             sizeof(entry));
      if (entry.compressed_size == 0) {
        return std::nullopt;
      }
      total_compressed_size += entry.compressed_size;
      total_decompressed_size += entry.decompressed_size;
    }

    if (!total_compressed_size.IsValid() ||
        !total_decompressed_size.IsValid() ||
        total_compressed_size.ValueOrDie() >
            static_cast<uint64_t>(seek_table_start)) {
      return std::nullopt;
    }

    offset += static_cast<off_t>(chunk_bytes);
    remaining -= chunk_entries;
  }

  if (total_compressed_size.ValueOrDie() !=
          static_cast<uint64_t>(seek_table_start) ||
      total_decompressed_size.ValueOrDie() == 0) {
    return std::nullopt;
  }

  return total_decompressed_size.ValueOrDie();
}

struct __attribute__((packed)) SeekTableFooter {
  uint32_t num_of_frames;
  uint8_t seek_table_descriptor;
  uint32_t magic;
};

static_assert(sizeof(SeekTableFooter) == 9);

int OutputFileOpenCallback(archive* a, void* data) {
  // We expect that we are writing into a regular file, so no padding is needed.
  archive_write_set_bytes_in_last_block(a, 1);
  return ARCHIVE_OK;
}

int OutputFileCloseCallback(archive* a, void* data) {
  return ARCHIVE_OK;
}

}  // namespace

namespace vm_tools::concierge {

DiskImageOperation::DiskImageOperation(const VmId vm_id)
    : uuid_(base::Uuid::GenerateRandomV4().AsLowercaseString()),
      vm_id_(std::move(vm_id)) {
  CHECK(base::Uuid::ParseCaseInsensitive(uuid_).is_valid());
}

void DiskImageOperation::Run(uint64_t io_limit) {
  if (ExecuteIo(io_limit)) {
    Finalize();
  }
}

int DiskImageOperation::GetProgress() const {
  if (status() == DISK_STATUS_IN_PROGRESS) {
    if (source_size_ == 0) {
      return 0;  // We do not know any better.
    }
    if (processed_size_ >= source_size_) {
      return 99;
    }
    uint64_t progress =
        (processed_size_ <= std::numeric_limits<uint64_t>::max() / 100)
            ? (processed_size_ * 100) / source_size_
            : processed_size_ / (source_size_ / 100);
    return static_cast<int>(std::min<uint64_t>(progress, 99));
  }

  // Any other status indicates completed operation (successfully or not)
  // so return 100%.
  return 100;
}

std::unique_ptr<PluginVmCreateOperation> PluginVmCreateOperation::Create(
    base::ScopedFD fd,
    const base::FilePath& iso_dir,
    uint64_t source_size,
    const VmId vm_id,
    const std::vector<std::string> params) {
  auto op = base::WrapUnique(new PluginVmCreateOperation(
      std::move(fd), source_size, std::move(vm_id), std::move(params)));

  if (op->PrepareOutput(iso_dir)) {
    op->set_status(DISK_STATUS_IN_PROGRESS);
  }

  return op;
}

PluginVmCreateOperation::PluginVmCreateOperation(
    base::ScopedFD in_fd,
    uint64_t source_size,
    const VmId vm_id,
    const std::vector<std::string> params)
    : DiskImageOperation(std::move(vm_id)),
      params_(std::move(params)),
      in_fd_(std::move(in_fd)) {
  set_source_size(source_size);
}

bool PluginVmCreateOperation::PrepareOutput(const base::FilePath& iso_dir) {
  base::File::Error dir_error;

  if (!base::CreateDirectoryAndGetError(iso_dir, &dir_error)) {
    set_failure_reason(std::string("failed to create ISO directory: ") +
                       base::File::ErrorToString(dir_error));
    return false;
  }

  CHECK(output_dir_.Set(iso_dir));

  base::FilePath iso_path = iso_dir.Append("install.iso");
  out_fd_.reset(open(iso_path.value().c_str(), O_CREAT | O_WRONLY, 0660));
  if (!out_fd_.is_valid()) {
    PLOG(ERROR) << "Failed to create output ISO file " << iso_path.value();
    set_failure_reason("failed to create ISO file");
    return false;
  }

  return true;
}

void PluginVmCreateOperation::MarkFailed(const char* msg, int error_code) {
  if (error_code != 0) {
    set_status(error_code == ENOSPC ? DISK_STATUS_NOT_ENOUGH_SPACE
                                    : DISK_STATUS_FAILED);
    set_failure_reason(base::StringPrintf("%s: %s", msg, strerror(error_code)));
  } else {
    set_status(DISK_STATUS_FAILED);
    set_failure_reason(msg);
  }

  LOG(ERROR) << vm_id().name()
             << " PluginVm create operation failed: " << failure_reason();

  in_fd_.reset();
  out_fd_.reset();

  if (output_dir_.IsValid() && !output_dir_.Delete()) {
    LOG(WARNING) << "Failed to delete output directory on error";
  }
}

bool PluginVmCreateOperation::ExecuteIo(uint64_t io_limit) {
  do {
    uint8_t buf[65536];
    int count = HANDLE_EINTR(read(in_fd_.get(), buf, sizeof(buf)));
    if (count == 0) {
      // No more data
      return true;
    }

    if (count < 0) {
      MarkFailed("failed to read data block", errno);
      break;
    }

    int ret = HANDLE_EINTR(write(out_fd_.get(), buf, count));
    if (ret != count) {
      MarkFailed("failed to write data block", errno);
      break;
    }

    io_limit -= std::min(static_cast<uint64_t>(count), io_limit);
    AccumulateProcessedSize(count);
  } while (status() == DISK_STATUS_IN_PROGRESS && io_limit > 0);

  // More copying is to be done (or there was a failure).
  return false;
}

void PluginVmCreateOperation::Finalize() {
  // Close the file descriptors.
  in_fd_.reset();
  out_fd_.reset();

  if (!pvm::helper::CreateVm(vm_id(), std::move(params_))) {
    MarkFailed("Failed to create Plugin VM", 0);
    return;
  }

  if (!pvm::helper::AttachIso(vm_id(), "cdrom0",
                              pvm::plugin::kInstallIsoPath)) {
    MarkFailed("Failed to attach install ISO to Plugin VM", 0);
    pvm::helper::DeleteVm(vm_id());
    return;
  }

  if (!pvm::helper::CreateCdromDevice(vm_id(), pvm::plugin::kToolsIsoPath)) {
    MarkFailed("Failed to attach tools ISO to Plugin VM", 0);
    pvm::helper::DeleteVm(vm_id());
    return;
  }

  // Tell it not to try cleaning directory containing our ISO as we are
  // committed to using the image.
  output_dir_.Take();

  set_status(DISK_STATUS_CREATED);
}

std::unique_ptr<PluginVmExportOperation> PluginVmExportOperation::Create(
    const VmId vm_id,
    const base::FilePath disk_path,
    base::ScopedFD fd,
    base::ScopedFD digest_fd) {
  auto op = base::WrapUnique(
      new PluginVmExportOperation(std::move(vm_id), std::move(disk_path),
                                  std::move(fd), std::move(digest_fd)));

  if (op->PrepareInput() && op->PrepareOutput()) {
    op->set_status(DISK_STATUS_IN_PROGRESS);
  }

  return op;
}

PluginVmExportOperation::PluginVmExportOperation(const VmId vm_id,
                                                 const base::FilePath disk_path,
                                                 base::ScopedFD out_fd,
                                                 base::ScopedFD out_digest_fd)
    : DiskImageOperation(std::move(vm_id)),
      src_image_path_(std::move(disk_path)),
      out_fd_(std::move(out_fd)),
      out_digest_fd_(std::move(out_digest_fd)),
      sha256_(crypto::SecureHash::Create(crypto::SecureHash::SHA256)) {
  base::File::Info info;
  if (GetFileInfo(src_image_path_, &info) && !info.is_directory) {
    set_source_size(info.size);
    image_is_directory_ = false;
  } else {
    set_source_size(ComputeDirectorySize(src_image_path_));
    image_is_directory_ = true;
  }
}

PluginVmExportOperation::~PluginVmExportOperation() {
  // Ensure that the archive reader and writers are destroyed first, as these
  // can invoke callbacks that rely on data in this object.
  in_.reset();
  out_.reset();
}

bool PluginVmExportOperation::PrepareInput() {
  in_ = ArchiveReader(archive_read_disk_new());
  if (!in_) {
    set_failure_reason("libarchive: failed to create reader");
    return false;
  }

  // Do not cross mount points and do not archive chattr and xattr attributes.
  archive_read_disk_set_behavior(
      in_.get(), ARCHIVE_READDISK_NO_TRAVERSE_MOUNTS |
                     ARCHIVE_READDISK_NO_FFLAGS | ARCHIVE_READDISK_NO_XATTR);
  // Do not traverse symlinks.
  archive_read_disk_set_symlink_physical(in_.get());

  int ret = archive_read_disk_open(in_.get(), src_image_path_.value().c_str());
  if (ret != ARCHIVE_OK) {
    set_failure_reason("failed to open source directory as an archive");
    return false;
  }

  return true;
}

bool PluginVmExportOperation::PrepareOutput() {
  out_ = ArchiveWriter(archive_write_new());
  if (!out_) {
    set_failure_reason("libarchive: failed to create writer");
    return false;
  }

  int ret = archive_write_set_format_zip(out_.get());
  if (ret != ARCHIVE_OK) {
    set_failure_reason(base::StringPrintf(
        "libarchive: failed to initialize zip format: %s, %s",
        archive_error_string(out_.get()), strerror(archive_errno(out_.get()))));
    return false;
  }

  ret = archive_write_set_options(out_.get(), "compression-level=1");
  if (ret != ARCHIVE_OK) {
    set_failure_reason(base::StringPrintf(
        "libarchive: failed to set compression level: %s, %s",
        archive_error_string(out_.get()), strerror(archive_errno(out_.get()))));
    return false;
  }

  ret = archive_write_open(out_.get(), reinterpret_cast<void*>(this),
                           OutputFileOpenCallback, OutputFileWriteCallback,
                           OutputFileCloseCallback);
  if (ret != ARCHIVE_OK) {
    set_failure_reason("failed to open output archive");
    return false;
  }

  return true;
}

// static
ssize_t PluginVmExportOperation::OutputFileWriteCallback(archive* a,
                                                         void* data,
                                                         const void* buf,
                                                         size_t length) {
  PluginVmExportOperation* op =
      reinterpret_cast<PluginVmExportOperation*>(data);

  ssize_t bytes_written = HANDLE_EINTR(write(op->out_fd_.get(), buf, length));
  if (bytes_written <= 0) {
    archive_set_error(a, errno, "Write error");
    return -1;
  }

  op->sha256_->Update(buf, bytes_written);
  return bytes_written;
}

void PluginVmExportOperation::MarkFailed(const char* msg, struct archive* a) {
  if (a) {
    set_status(archive_errno(a) == ENOSPC ? DISK_STATUS_NOT_ENOUGH_SPACE
                                          : DISK_STATUS_FAILED);
    set_failure_reason(base::StringPrintf("%s: %s, %s", msg,
                                          archive_error_string(a),
                                          strerror(archive_errno(a))));
  } else {
    set_status(DISK_STATUS_FAILED);
    set_failure_reason(msg);
  }

  LOG(ERROR) << "Vm export failed: " << failure_reason();

  // Release resources.
  out_.reset();
  out_fd_.reset();
  out_digest_fd_.reset();
  in_.reset();
}

bool PluginVmExportOperation::ExecuteIo(uint64_t io_limit) {
  do {
    if (!copying_data_) {
      struct archive_entry* entry;
      int ret = archive_read_next_header(in_.get(), &entry);
      if (ret == ARCHIVE_EOF) {
        // Successfully copied entire archive.
        return true;
      }

      if (ret < ARCHIVE_OK) {
        MarkFailed("failed to read header", in_.get());
        break;
      }

      // Signal our intent to descend into directory (noop if current entry
      // is not a directory).
      archive_read_disk_descend(in_.get());

      const char* c_path = archive_entry_pathname(entry);
      if (!c_path || c_path[0] == '\0') {
        MarkFailed("archive entry read from disk has empty file name", nullptr);
        break;
      }

      base::FilePath path(c_path);
      if (image_is_directory_) {
        if (path == src_image_path_) {
          // Skip the image directory entry itself, as we will be storing
          // and restoring relative paths.
          continue;
        }

        // Strip the leading directory data as we want relative path,
        // and replace it with <vm_name>.pvm prefix.
        base::FilePath dest_path(vm_id().name() + ".pvm");
        if (!src_image_path_.AppendRelativePath(path, &dest_path)) {
          MarkFailed("failed to transform archive entry name", nullptr);
          break;
        }
        archive_entry_set_pathname(entry, dest_path.value().c_str());
      } else {
        archive_entry_set_pathname(entry, path.BaseName().value().c_str());
      }

      ret = archive_write_header(out_.get(), entry);
      if (ret != ARCHIVE_OK) {
        MarkFailed("failed to write header", out_.get());
        break;
      }

      copying_data_ = archive_entry_size(entry) > 0;
    }

    if (copying_data_) {
      uint64_t bytes_read = CopyEntry(io_limit);
      io_limit -= std::min(bytes_read, io_limit);
      AccumulateProcessedSize(bytes_read);
    }

    if (!copying_data_) {
      int ret = archive_write_finish_entry(out_.get());
      if (ret != ARCHIVE_OK) {
        MarkFailed("failed to finish entry", out_.get());
        break;
      }
    }
  } while (status() == DISK_STATUS_IN_PROGRESS && io_limit > 0);

  // More copying is to be done (or there was a failure).
  return false;
}

uint64_t PluginVmExportOperation::CopyEntry(uint64_t io_limit) {
  uint64_t bytes_read = 0;

  do {
    uint8_t buf[16384];
    int count = archive_read_data(in_.get(), buf, sizeof(buf));
    if (count == 0) {
      // No more data
      copying_data_ = false;
      break;
    }

    if (count < 0) {
      MarkFailed("failed to read data block", in_.get());
      break;
    }

    bytes_read += count;

    int ret = archive_write_data(out_.get(), buf, count);
    if (ret < ARCHIVE_OK) {
      MarkFailed("failed to write data block", out_.get());
      break;
    }
  } while (bytes_read < io_limit);

  return bytes_read;
}

void PluginVmExportOperation::Finalize() {
  archive_read_close(in_.get());
  // Free the input archive.
  in_.reset();

  int ret = archive_write_close(out_.get());
  if (ret != ARCHIVE_OK) {
    MarkFailed("libarchive: failed to close writer", out_.get());
    return;
  }
  // Free the output archive structures.
  out_.reset();
  // Close the file descriptor.
  out_fd_.reset();

  // Calculate and store the image hash.
  if (out_digest_fd_.is_valid()) {
    std::vector<uint8_t> digest(sha256_->GetHashLength());
    sha256_->Finish(std::data(digest), digest.size());
    std::string str =
        base::StringPrintf("%s\n", base::HexEncode(digest).c_str());
    bool written = base::WriteFileDescriptor(out_digest_fd_.get(), str);
    out_digest_fd_.reset();
    if (!written) {
      LOG(ERROR) << "Failed to write SHA256 digest of the exported image";
      set_status(DISK_STATUS_FAILED);
      return;
    }
  }

  set_status(DISK_STATUS_CREATED);
}

std::unique_ptr<TerminaVmExportOperation> TerminaVmExportOperation::Create(
    const VmId vm_id,
    const base::FilePath disk_path,
    base::ScopedFD fd,
    base::ScopedFD digest_fd) {
  auto op = base::WrapUnique(
      new TerminaVmExportOperation(std::move(vm_id), std::move(disk_path),
                                   std::move(fd), std::move(digest_fd)));

  if (op->PrepareInput() && op->PrepareOutput()) {
    op->set_status(DISK_STATUS_IN_PROGRESS);
  }

  return op;
}

TerminaVmExportOperation::TerminaVmExportOperation(
    const VmId vm_id,
    const base::FilePath disk_path,
    base::ScopedFD out_fd,
    base::ScopedFD out_digest_fd)
    : DiskImageOperation(std::move(vm_id)),
      src_image_path_(std::move(disk_path)),
      out_fd_(std::move(out_fd)),
      out_digest_fd_(std::move(out_digest_fd)),
      sha256_(crypto::SecureHash::Create(crypto::SecureHash::SHA256)) {}

TerminaVmExportOperation::~TerminaVmExportOperation() {
  // Ensure that the archive reader and writers are destroyed first, as these
  // can invoke callbacks that rely on data in this object.
  in_.reset();
  out_.reset();
}

bool TerminaVmExportOperation::PrepareInput() {
  base::File::Info info;
  bool file_info_status = GetFileInfo(src_image_path_, &info);
  if (!file_info_status) {
    set_failure_reason("Failed to get file info");
    return false;
  }
  if (info.is_directory) {
    set_failure_reason("TerminaVmExport doesn't support directory input");
    return false;
  }

  disk_vm_type_ = GetDiskImageVmType(src_image_path_.value());

  set_source_size(info.size * 2);

  in_ = ArchiveReader(archive_read_disk_new());
  if (!in_) {
    set_failure_reason("libarchive: failed to create reader");
    return false;
  }

  // Do not cross mount points and do not archive chattr and xattr attributes.
  archive_read_disk_set_behavior(
      in_.get(), ARCHIVE_READDISK_NO_TRAVERSE_MOUNTS |
                     ARCHIVE_READDISK_NO_FFLAGS | ARCHIVE_READDISK_NO_XATTR);
  // Do not traverse symlinks.
  archive_read_disk_set_symlink_physical(in_.get());

  int ret = archive_read_disk_open(in_.get(), src_image_path_.value().c_str());
  if (ret != ARCHIVE_OK) {
    set_failure_reason("failed to open source directory as an archive");
    return false;
  }

  return true;
}

bool TerminaVmExportOperation::PrepareOutput() {
  out_ = ArchiveWriter(archive_write_new());
  if (!out_) {
    set_failure_reason("libarchive: failed to create writer");
    return false;
  }

  int ret;

  ret = archive_write_add_filter_zstd(out_.get());
  if (ret != ARCHIVE_OK) {
    set_failure_reason(base::StringPrintf(
        "libarchive: failed to initialize zstd ouptut filter: %s, %s",
        archive_error_string(out_.get()), strerror(archive_errno(out_.get()))));
    return false;
  }

  ret = archive_write_set_format_raw(out_.get());
  if (ret != ARCHIVE_OK) {
    set_failure_reason(base::StringPrintf(
        "libarchive: failed to initialize raw format: %s, %s",
        archive_error_string(out_.get()), strerror(archive_errno(out_.get()))));
    return false;
  }

  ret = archive_write_set_filter_option(out_.get(), "zstd", "compression-level",
                                        "4");
  if (ret != ARCHIVE_OK) {
    set_failure_reason(base::StringPrintf(
        "libarchive: failed to set compression level: %s, %s",
        archive_error_string(out_.get()), strerror(archive_errno(out_.get()))));
    return false;
  }

  // 128 KiB = 131072 bytes
  ret = archive_write_set_filter_option(out_.get(), "zstd", "max-frame-in",
                                        "131072");
  if (ret != ARCHIVE_OK) {
    set_failure_reason(base::StringPrintf(
        "libarchive: failed to set max frame size: %s, %s",
        archive_error_string(out_.get()), strerror(archive_errno(out_.get()))));
    return false;
  }

  ret = archive_write_open(out_.get(), reinterpret_cast<void*>(this),
                           OutputFileOpenCallback, OutputFileWriteCallback,
                           OutputFileCloseCallback);
  if (ret != ARCHIVE_OK) {
    set_failure_reason("failed to open output archive");
    return false;
  }

  return true;
}

// static
ssize_t TerminaVmExportOperation::OutputFileWriteCallback(archive* a,
                                                          void* data,
                                                          const void* buf,
                                                          size_t length) {
  TerminaVmExportOperation* op =
      reinterpret_cast<TerminaVmExportOperation*>(data);

  ssize_t bytes_written = HANDLE_EINTR(write(op->out_fd_.get(), buf, length));
  if (bytes_written <= 0) {
    archive_set_error(a, errno, "Write error");
    return -1;
  }

  op->sha256_->Update(buf, bytes_written);
  return bytes_written;
}

void TerminaVmExportOperation::MarkFailed(const char* msg, struct archive* a) {
  if (a) {
    set_status(archive_errno(a) == ENOSPC ? DISK_STATUS_NOT_ENOUGH_SPACE
                                          : DISK_STATUS_FAILED);
    set_failure_reason(base::StringPrintf("%s: %s, %s", msg,
                                          archive_error_string(a),
                                          strerror(archive_errno(a))));
  } else {
    set_status(DISK_STATUS_FAILED);
    set_failure_reason(msg);
  }

  LOG(ERROR) << "Vm export failed: " << failure_reason();

  // Release resources.
  out_.reset();
  out_fd_.reset();
  out_digest_fd_.reset();
  in_.reset();
}

bool TerminaVmExportOperation::ExecuteIo(uint64_t io_limit) {
  int ret;
  switch (state_) {
    case kBeforeOnlyEntry:
      struct archive_entry* entry;
      ret = archive_read_next_header(in_.get(), &entry);
      if (ret == ARCHIVE_EOF) {
        // No entry available
        MarkFailed("no entry available to read from", in_.get());
        break;
      }

      if (ret < ARCHIVE_OK) {
        MarkFailed("failed to read header", in_.get());
        break;
      }

      ret = archive_write_header(out_.get(), entry);
      if (ret != ARCHIVE_OK) {
        MarkFailed("failed to write header", out_.get());
        break;
      }

      if (archive_entry_size(entry) <= 0) {
        MarkFailed("entry size is not greater than 0", in_.get());
        break;
      }
      state_ = kCopying;
      [[fallthrough]];
    case kCopying:
      AccumulateProcessedSize(CopyEntry(io_limit));
      break;
    case kFinishedCopy:
      ret = archive_write_finish_entry(out_.get());
      if (ret != ARCHIVE_OK) {
        MarkFailed("failed to finish entry", out_.get());
        break;
      }

      archive_read_close(in_.get());
      // Free the input archive.
      in_.reset();
      ret = archive_write_close(out_.get());
      if (ret != ARCHIVE_OK) {
        MarkFailed("libarchive: failed to close writer", out_.get());
        break;
      }
      // Free the output archive structures.
      out_.reset();

      // We insert a zstd skippable frame with magic 0x184D2A55 after the last
      // zstd data frame used to compress the disk image. The length of this
      // frame's content should be exactly 39, consists of "CROSVMEXPMETA\0"
      // "user.crostini.vm_type\0" and a 2 digit integer str (with \0) concated.
      // When reading, we can walk back from the zstd seek table (its size is
      // known via seek table footer) header exactly 47 bytes (with zstd frame
      // and magic and frame size each 4 bytes), check if all magic / keys
      // matched, if so, we treat the 2 digit integer as the vm type metadata
      // saved in the disk image.
      if (disk_vm_type_.has_value() && disk_vm_type_.value() != apps::UNKNOWN) {
        constexpr uint32_t frame_content_size =
            sizeof(kVmMetadataMagic) + sizeof(kDiskImageVmTypeXattr) + 3;
        static_assert(frame_content_size == 39);
        static_assert(sizeof(frame_content_size) == 4);
        static_assert(sizeof(kZstdVmMetadataSkippableFrameMagic) == 4);
        // 4 bytes zstd skippable magic, 4 bytes frame size, 39 bytes content
        uint8_t vm_meta_frame[39 + 4 + 4];
        uint8_t* vm_meta_frame_offset = vm_meta_frame;
        std::memcpy(vm_meta_frame_offset, &kZstdVmMetadataSkippableFrameMagic,
                    4);
        vm_meta_frame_offset += 4;
        std::memcpy(vm_meta_frame_offset, &frame_content_size, 4);
        vm_meta_frame_offset += 4;
        std::memcpy(vm_meta_frame_offset, kVmMetadataMagic,
                    sizeof(kVmMetadataMagic));
        vm_meta_frame_offset += sizeof(kVmMetadataMagic);
        std::memcpy(vm_meta_frame_offset, kDiskImageVmTypeXattr,
                    sizeof(kDiskImageVmTypeXattr));
        vm_meta_frame_offset += sizeof(kDiskImageVmTypeXattr);

        // The max digits of this is 2 digits
        std::string vm_type_str =
            base::NumberToString(static_cast<int>(disk_vm_type_.value()));
        if (vm_type_str.size() > 2) {
          MarkFailed("Failed to write disk metadata, vm type too large",
                     nullptr);
        }
        // std::string size don't count '\0' at the end of its c_str
        std::memcpy(vm_meta_frame_offset, vm_type_str.c_str(),
                    vm_type_str.size() + 1);

        ssize_t bytes_written = HANDLE_EINTR(
            write(out_fd_.get(), vm_meta_frame, sizeof(vm_meta_frame)));
        if (bytes_written != sizeof(vm_meta_frame)) {
          MarkFailed("failed to write VM metadata frame", nullptr);
          break;
        }
        sha256_->Update(vm_meta_frame, sizeof(vm_meta_frame));
      }

      {
        struct stat st;
        if (fstat(out_fd_.get(), &st) < 0) {
          MarkFailed("Failed to stat output file", nullptr);
          break;
        }
        zstd_total_frame_size_ = st.st_size;
      }

      state_ = kCalculatingSeekTable;
      break;
    case kCalculatingSeekTable:
      do {
        // We guarantee seek_table_build_offset_ points to start of a frame
        // Read up to 128KiB into compressed buffer
        ssize_t bytes_read = HANDLE_EINTR(
            pread(out_fd_.get(), compressed_fb_.data(), compressed_fb_.size(),
                  seek_table_build_offset_));
        if (bytes_read < 0) {
          MarkFailed("Failed to read from output file", nullptr);
          break;
        } else if (bytes_read < 8) {
          // each zstd frame is at least 8 bytes
          MarkFailed("Read less than 8 bytes from output file", nullptr);
          break;
        }
        io_limit -= std::min(static_cast<uint64_t>(bytes_read), io_limit);
        // this supports both normal and skippable frame
        size_t frame_compressed_size =
            ZSTD_findFrameCompressedSize(compressed_fb_.data(), bytes_read);
        if (ZSTD_isError(frame_compressed_size)) {
          LOG(ERROR) << "failed find compressed frame size at: "
                     << seek_table_build_offset_;
          MarkFailed("Failed to find frame compressed size", nullptr);
          break;
        }
        if (frame_compressed_size > bytes_read) {
          MarkFailed("Compressed frame size exceeds available data", nullptr);
          break;
        }
        // libarchive uses streaming compression mode, we can assume content
        // size info is absent from frame header. Head straight for
        // decompression
        size_t decompressed_size =
            ZSTD_decompress(decompressed_fb_.data(), decompressed_fb_.size(),
                            compressed_fb_.data(), frame_compressed_size);
        if (ZSTD_isError(decompressed_size)) {
          MarkFailed("Failed to decompress frame", nullptr);
          break;
        }
        seek_table_entries_.push_back(
            {static_cast<uint32_t>(frame_compressed_size),
             static_cast<uint32_t>(decompressed_size)});

        seek_table_build_offset_ += frame_compressed_size;
        AccumulateProcessedSize(decompressed_size);
      } while (io_limit > 0 &&
               seek_table_build_offset_ < zstd_total_frame_size_);

      if (seek_table_build_offset_ >= zstd_total_frame_size_) {
        state_ = kWriteSeekTable;
        // Seek to end of file
        if (lseek(out_fd_.get(), 0, SEEK_END) < 0) {
          MarkFailed("Failed to seek to start of output file", nullptr);
          break;
        }

        ssize_t bytes_written;
        bytes_written = HANDLE_EINTR(
            write(out_fd_.get(), &kZstdSeekSkippableFrameMagic, 4));
        if (bytes_written != 4) {
          MarkFailed("failed to write seek table skippable magic", in_.get());
          break;
        }
        sha256_->Update(&kZstdSeekSkippableFrameMagic, 4);

        uint32_t frame_size = 8 * seek_table_entries_.size() + 9;
        bytes_written = HANDLE_EINTR(write(out_fd_.get(), &frame_size, 4));
        if (bytes_written != 4) {
          MarkFailed("failed to write seek table frame size", in_.get());
          break;
        }
        sha256_->Update(&frame_size, 4);
      }
      break;
    case kWriteSeekTable:
      while (io_limit > 0 &&
             seektable_entry_written_ < seek_table_entries_.size()) {
        ssize_t bytes_written = HANDLE_EINTR(write(
            out_fd_.get(), &seek_table_entries_[seektable_entry_written_], 8));
        if (bytes_written != 8) {
          MarkFailed("failed to write seek table entry", nullptr);
          break;
        }
        sha256_->Update(&seek_table_entries_[seektable_entry_written_], 8);
        io_limit -= std::min(io_limit, static_cast<uint64_t>(bytes_written));
        seektable_entry_written_++;
      }
      if (seektable_entry_written_ >= seek_table_entries_.size()) {
        // Finished writing all seek table entries
        SeekTableFooter footer{
            .num_of_frames = static_cast<uint32_t>(seek_table_entries_.size()),
            .seek_table_descriptor = 0,
            .magic = kZstdSeekFooterMagic};
        ssize_t bytes_written = HANDLE_EINTR(write(out_fd_.get(), &footer, 9));
        if (bytes_written != 9) {
          MarkFailed("failed to write seek table footer", nullptr);
          break;
        }
        sha256_->Update(&footer, 9);
        return true;
      }
      break;
    default:
      MarkFailed("invalid state", nullptr);
  }

  // More copying is to be done (or there was a failure).
  return false;
}

uint64_t TerminaVmExportOperation::CopyEntry(uint64_t io_limit) {
  uint64_t bytes_read = 0;

  do {
    uint8_t buf[16384];
    int count = archive_read_data(in_.get(), buf, sizeof(buf));
    if (count == 0) {
      // No more data
      state_ = kFinishedCopy;
      break;
    }

    if (count < 0) {
      MarkFailed("failed to read data block", in_.get());
      break;
    }

    bytes_read += count;

    int ret = archive_write_data(out_.get(), buf, count);
    if (ret < ARCHIVE_OK) {
      MarkFailed("failed to write data block", out_.get());
      break;
    }
  } while (bytes_read < io_limit);

  return bytes_read;
}

void TerminaVmExportOperation::Finalize() {
  // Close the file descriptor.
  out_fd_.reset();

  // Calculate and store the image hash.
  if (out_digest_fd_.is_valid()) {
    std::vector<uint8_t> digest(sha256_->GetHashLength());
    sha256_->Finish(std::data(digest), digest.size());
    std::string str =
        base::StringPrintf("%s\n", base::HexEncode(digest).c_str());
    bool written = base::WriteFileDescriptor(out_digest_fd_.get(), str);
    out_digest_fd_.reset();
    if (!written) {
      LOG(ERROR) << "Failed to write SHA256 digest of the exported image";
      set_status(DISK_STATUS_FAILED);
      return;
    }
  }

  set_status(DISK_STATUS_CREATED);
}

std::unique_ptr<TerminaVmImportOperation> TerminaVmImportOperation::Create(
    base::ScopedFD fd,
    const base::FilePath disk_path,
    uint64_t source_size,
    const VmId vm_id,
    apps::VmType request_vm_type) {
  auto op = base::WrapUnique(new TerminaVmImportOperation(
      std::move(fd), source_size, std::move(disk_path), std::move(vm_id)));

  // We ensure a level of consistency of the vm type signals known here:
  // We can have max in total of 3 vm type signal sources: import request,
  // current disk's xattr, and incoming disk image's metadata.
  // We require at least one of import request or incoming disk metadata
  // present. If both are present, they need to be consistent. They are
  // combined into an "incoming vm type". So "incoming vm type" is always
  // present.
  // During an overwriting import, We DO NOT check if the "incoming vm type"
  // matches the destination disk's vm type stored in xattr, and xattr vm
  // type signal is unused. Without this check it is still enough to guard
  // against importing wrong vm typed disk images from the UI as chrome
  // always passes its current known vm type in the request.
  apps::VmType input_file_vm_type = apps::UNKNOWN;
  if (op->PrepareInput(&input_file_vm_type) && op->PrepareOutput()) {
    if (request_vm_type == apps::UNKNOWN &&
        input_file_vm_type == apps::UNKNOWN) {
      op->set_status(DISK_STATUS_FAILED);
      op->set_failure_reason(
          "No incoming vm type signal present, either specify vm type in "
          "request or in disk image metadata");
    } else if (request_vm_type != apps::UNKNOWN &&
               input_file_vm_type != apps::UNKNOWN &&
               request_vm_type != input_file_vm_type) {
      op->set_status(DISK_STATUS_FAILED);
      op->set_failure_reason(
          "Incoming vm type signals are in conflict, disk image vm type is "
          "different from request specified vm type");
    } else {
      if (request_vm_type != apps::UNKNOWN) {
        op->dest_vm_type_ = request_vm_type;
      } else {
        op->dest_vm_type_ = input_file_vm_type;
      }
      op->set_status(DISK_STATUS_IN_PROGRESS);
    }
  }

  return op;
}

TerminaVmImportOperation::TerminaVmImportOperation(
    base::ScopedFD in_fd,
    uint64_t source_size,
    const base::FilePath disk_path,
    const VmId vm_id)
    : DiskImageOperation(std::move(vm_id)),
      dest_image_path_(std::move(disk_path)),
      in_fd_(std::move(in_fd)) {
  set_source_size(source_size);
}

TerminaVmImportOperation::~TerminaVmImportOperation() {
  // Ensure that the archive reader and writers are destroyed first, as these
  // can invoke callbacks that rely on data in this object.
  in_.reset();
  out_.reset();
}

bool TerminaVmImportOperation::PrepareInput(apps::VmType* vm_type_out) {
  // Test if input file has a valid zstd header
  // only standard frame will pass the test, normally skippable frame is not
  // used as first frame.
  off_t file_size = lseek(in_fd_.get(), 0, SEEK_END);
  if (file_size < 4) {
    set_status(DISK_STATUS_BAD_IMAGE);
    set_failure_reason("input file too small to be valid");
    return false;
  }
  lseek(in_fd_.get(), 0, SEEK_SET);

  // read 4 bytes as a number
  uint32_t header_magic;
  if (HANDLE_EINTR(read(in_fd_.get(), &header_magic, 4)) != 4) {
    set_status(DISK_STATUS_BAD_IMAGE);
    set_failure_reason("failed to read header");
    return false;
  }
  lseek(in_fd_.get(), 0, SEEK_SET);

  // compare header to ZSTD magic
  if (header_magic == kZstdMagic) {
    zstd_ = true;
  } else {
    zstd_ = false;
  }

  if (zstd_) {
    bool has_seek_table_footer = false;
    // Using a do-while(false) loop for easy break-on-error.
    do {
      if (file_size < static_cast<off_t>(8 + sizeof(SeekTableFooter))) {
        LOG(ERROR) << "VM import: file too small for seek table footer.";
        break;
      }

      SeekTableFooter footer;
      if (!ReadExactAt(in_fd_.get(), &footer, sizeof(footer),
                       file_size - sizeof(footer))) {
        LOG(WARNING) << "VM import: could not read seek table footer.";
        break;
      }

      if (footer.magic != kZstdSeekFooterMagic) {
        LOG(WARNING) << "VM import: could not find seek table footer magic.";
        break;
      }
      has_seek_table_footer = true;

      if ((footer.seek_table_descriptor & 0x7C) != 0) {
        LOG(WARNING) << "VM import: invalid seek table descriptor flags.";
        break;
      }

      bool checksum_flag = (footer.seek_table_descriptor & 0x80) != 0;
      uint64_t seek_table_entry_size = checksum_flag ? 12 : 8;
      uint64_t seek_table_size =
          static_cast<uint64_t>(footer.num_of_frames) * seek_table_entry_size;

      uint64_t seek_table_frame_content_size =
          seek_table_size + sizeof(SeekTableFooter);
      uint64_t seek_table_frame_size = 8 + seek_table_frame_content_size;

      if (seek_table_frame_content_size >
          std::numeric_limits<uint32_t>::max()) {
        LOG(ERROR) << "VM import: calculated seek table frame content size "
                      "exceeds maximum.";
        break;
      }
      if (static_cast<uint64_t>(file_size) < seek_table_frame_size) {
        LOG(ERROR) << "VM import: file size smaller than calculated seek table "
                      "frame size.";
        break;
      }

      off_t seek_table_start =
          file_size - static_cast<off_t>(seek_table_frame_size);
      uint32_t seek_header[2];
      if (!ReadExactAt(in_fd_.get(), seek_header, sizeof(seek_header),
                       seek_table_start)) {
        LOG(WARNING) << "VM import: failed to read seek table frame header.";
        break;
      }
      if (seek_header[0] != kZstdSeekSkippableFrameMagic ||
          seek_header[1] !=
              static_cast<uint32_t>(seek_table_frame_content_size)) {
        LOG(WARNING) << "VM import: invalid seek table frame header.";
        break;
      }

      if (seek_table_size > kMaxSeekTableSize) {
        LOG(WARNING) << "VM import: seek table size (" << seek_table_size
                     << " bytes) exceeds cap (" << kMaxSeekTableSize
                     << " bytes), falling back to compressed progress.";
      } else if (auto uncompressed_size = ReadSeekTableUncompressedSize(
                     in_fd_.get(), seek_table_start, footer.num_of_frames,
                     checksum_flag)) {
        set_source_size(*uncompressed_size);
        use_uncompressed_progress_ = true;
      }

      off_t search_start_pos = seek_table_start;
      // assume metadata frame is less than 4096 Bytes
      constexpr off_t kMaxMetadataSearchDist = 4096;
      off_t read_start_pos =
          std::max((off_t)0, search_start_pos - kMaxMetadataSearchDist);
      off_t read_size = search_start_pos - read_start_pos;

      if (read_size <= sizeof(uint32_t)) {
        LOG(WARNING) << "VM import: no space to search for metadata frame.";
        break;
      }

      std::vector<uint8_t> search_buffer(read_size);
      if (HANDLE_EINTR(pread(in_fd_.get(), search_buffer.data(), read_size,
                             read_start_pos)) != read_size) {
        LOG(WARNING) << "VM import: failed to read data for metadata search.";
        break;
      }

      off_t metadata_frame_start_in_file = -1;
      for (off_t i = read_size - sizeof(uint32_t); i >= 0; --i) {
        uint32_t magic;
        memcpy(&magic, search_buffer.data() + i, sizeof(magic));
        if (magic == kZstdVmMetadataSkippableFrameMagic) {
          metadata_frame_start_in_file = read_start_pos + i;
          break;
        }
        if (magic == kZstdMagic) {
          break;
        }
      }

      if (metadata_frame_start_in_file == -1) {
        LOG(WARNING) << "VM import: could not find vm_type metadata frame.";
        break;
      }

      uint32_t metadata_frame_content_size;
      if (HANDLE_EINTR(pread(in_fd_.get(), &metadata_frame_content_size,
                             sizeof(metadata_frame_content_size),
                             metadata_frame_start_in_file + 4)) !=
          sizeof(metadata_frame_content_size)) {
        LOG(WARNING) << "VM import: failed to read metadata frame size.";
        break;
      }

      if (metadata_frame_content_size > 1024) {
        LOG(WARNING) << "VM import: metadata frame size is unexpectedly large: "
                     << metadata_frame_content_size;
        break;
      }

      std::vector<uint8_t> content_buffer(metadata_frame_content_size);
      if (HANDLE_EINTR(pread(in_fd_.get(), content_buffer.data(),
                             metadata_frame_content_size,
                             metadata_frame_start_in_file + 8)) !=
          metadata_frame_content_size) {
        LOG(WARNING) << "VM import: failed to read metadata frame content.";
        break;
      }

      const char* expected_magic = kVmMetadataMagic;
      const char* expected_key = kDiskImageVmTypeXattr;
      size_t magic_len = sizeof(kVmMetadataMagic);
      size_t key_len = sizeof(kDiskImageVmTypeXattr);

      if (metadata_frame_content_size < magic_len + key_len + 1) {
        LOG(WARNING) << "VM import: metadata content too small.";
        break;
      }
      if (memcmp(content_buffer.data(), expected_magic, magic_len) != 0) {
        LOG(WARNING) << "VM import: metadata content magic mismatch.";
        break;
      }
      if (memcmp(content_buffer.data() + magic_len, expected_key, key_len) !=
          0) {
        LOG(WARNING) << "VM import: metadata xattr key mismatch.";
        break;
      }

      size_t offset = magic_len + key_len;
      size_t remaining_len = metadata_frame_content_size - offset;
      std::string_view raw_slice(
          reinterpret_cast<const char*>(content_buffer.data() + offset),
          remaining_len);

      // Truncate at null terminator if present.
      size_t null_pos = raw_slice.find('\0');
      std::string_view vm_type_str = (null_pos != std::string_view::npos)
                                         ? raw_slice.substr(0, null_pos)
                                         : raw_slice;

      int vm_type_int;
      if (!base::StringToInt(vm_type_str, &vm_type_int)) {
        LOG(WARNING) << "VM import: could not parse vm type: " << vm_type_str;
      } else if (!vm_tools::apps::VmType_IsValid(vm_type_int)) {
        LOG(WARNING) << "VM import: invalid vm type: " << vm_type_int;
      } else {
        vm_tools::apps::VmType vm_type =
            static_cast<vm_tools::apps::VmType>(vm_type_int);
        LOG(INFO) << "VM import: found vm type "
                  << vm_tools::apps::VmType_Name(vm_type);
        *vm_type_out = vm_type;
      }
    } while (false);
    if (!use_uncompressed_progress_ && !has_seek_table_footer) {
      std::array<uint8_t, kZstdFrameHeaderSizeMax> frame_header;
      size_t header_size = static_cast<size_t>(std::min<uint64_t>(
          static_cast<uint64_t>(file_size), frame_header.size()));
      if (ReadExactAt(in_fd_.get(), frame_header.data(), header_size, 0)) {
        uint64_t content_size =
            ZSTD_getFrameContentSize(frame_header.data(), header_size);
        if (content_size != ZSTD_CONTENTSIZE_UNKNOWN &&
            content_size != ZSTD_CONTENTSIZE_ERROR && content_size > 0 &&
            (content_size >= ZSTD_MAX_INPUT_SIZE ||
             static_cast<uint64_t>(file_size) <=
                 ZSTD_compressBound(static_cast<size_t>(content_size)))) {
          set_source_size(content_size);
          use_uncompressed_progress_ = true;
        }
      }
    }
  }
  if (!use_uncompressed_progress_ && source_size() == 0) {
    set_source_size(static_cast<uint64_t>(file_size));
  }

  in_ = ArchiveReader(archive_read_new());
  if (!in_.get()) {
    set_status(DISK_STATUS_BAD_IMAGE);
    set_failure_reason("libarchive: failed to create reader");
    return false;
  }

  int ret;

  if (zstd_) {
    ret = archive_read_support_format_raw(in_.get());
    if (ret != ARCHIVE_OK) {
      set_failure_reason("libarchive: failed to initialize raw format");
      return false;
    }

    ret = archive_read_support_filter_zstd(in_.get());
    if (ret != ARCHIVE_OK) {
      set_failure_reason("libarchive: failed to initialize zstd filter");
      return false;
    }
  } else {
    ret = archive_read_support_format_zip(in_.get());
    if (ret != ARCHIVE_OK) {
      set_failure_reason("libarchive: failed to initialize zip format");
      return false;
    }

    ret = archive_read_support_filter_all(in_.get());
    if (ret != ARCHIVE_OK) {
      set_failure_reason("libarchive: failed to initialize filter");
      return false;
    }
  }

  ret = archive_read_open_fd(in_.get(), in_fd_.get(), 102400);
  if (ret != ARCHIVE_OK) {
    set_status(DISK_STATUS_BAD_IMAGE);
    set_failure_reason("failed to open input archive");
    return false;
  }

  return true;
}

bool TerminaVmImportOperation::PrepareOutput() {
  // We are not using CreateUniqueTempDirUnderPath() because we want
  // to be able to identify images that are being imported, and that
  // requires directory name to not be random.
  base::FilePath disk_path(dest_image_path_.AddExtension(".tmp"));
  if (base::PathExists(disk_path)) {
    set_failure_reason("VM with this name is already being imported");
    return false;
  }

  // Create a temp directory with a fixed name based on the disk image name to
  // ensure multiple import operations can't happen simultaneously for the
  // same VM.
  base::File::Error dir_error;
  if (!base::CreateDirectoryAndGetError(disk_path, &dir_error)) {
    set_failure_reason(std::string("failed to create output directory: ") +
                       base::File::ErrorToString(dir_error));
    return false;
  }

  CHECK(output_dir_.Set(disk_path));

  out_ = ArchiveWriter(archive_write_disk_new());
  if (!out_) {
    set_failure_reason("libarchive: failed to create writer");
    return false;
  }

  int ret = archive_write_disk_set_options(
      out_.get(), ARCHIVE_EXTRACT_SECURE_SYMLINKS |
                      ARCHIVE_EXTRACT_SECURE_NODOTDOT | ARCHIVE_EXTRACT_XATTR);
  if (ret != ARCHIVE_OK) {
    set_failure_reason("libarchive: failed to set disk options");
    return false;
  }

  return true;
}

void TerminaVmImportOperation::MarkFailed(const char* msg, struct archive* a) {
  if (a) {
    set_status(archive_errno(a) == ENOSPC ? DISK_STATUS_NOT_ENOUGH_SPACE
                                          : DISK_STATUS_FAILED);
    set_failure_reason(base::StringPrintf("%s: %s, %s", msg,
                                          archive_error_string(a),
                                          strerror(archive_errno(a))));
  } else {
    set_status(DISK_STATUS_FAILED);
    set_failure_reason(msg);
  }

  LOG(ERROR) << "TerminaVm import failed: " << failure_reason();

  // Release resources.
  out_.reset();
  if (output_dir_.IsValid() && !output_dir_.Delete()) {
    LOG(WARNING) << "Failed to delete output directory on error";
  }

  in_.reset();
  in_fd_.reset();
}

bool TerminaVmImportOperation::ExecuteIo(uint64_t io_limit) {
  do {
    if (!copying_data_) {
      struct archive_entry* entry;
      int ret = archive_read_next_header(in_.get(), &entry);
      if (ret == ARCHIVE_EOF) {
        // Successfully copied entire archive.
        return true;
      }

      if (ret < ARCHIVE_OK) {
        MarkFailed("failed to read header", in_.get());
        break;
      }

      const char* c_path = archive_entry_pathname(entry);
      if (!c_path || c_path[0] == '\0') {
        MarkFailed("archive entry has empty file name", nullptr);
        break;
      }

      base::FilePath path(c_path);

      mode_t mode = archive_entry_filetype(entry);

      // For zip archive:
      // The archive should contain a single file named the same as the
      // destination file ("dGVybWluYQ==.img" for termina).

      // For zstd compressed file:
      // The file is treated as a single entry archive with a generic entry
      // name
      base::FilePath dest_filename = dest_image_path_.BaseName();
      if ((!zstd_ && path != dest_filename) || mode != AE_IFREG) {
        LOG(ERROR) << "Expected TerminaVm image named " << dest_filename
                   << ", got " << path << " mode " << mode;
        MarkFailed("archive entry does not match expected file", nullptr);
        break;
      }

      base::FilePath dest_path = output_dir_.GetPath().Append(dest_filename);
      archive_entry_set_pathname(entry, dest_path.value().c_str());

      archive_entry_set_uid(entry, kCrosvmUGid);
      archive_entry_set_gid(entry, kCrosvmUGid);

      // Apply the xattr that would be set when installing a VM (not preserved
      // in export).
      static constexpr char xattr_val[] = "1";
      archive_entry_xattr_add_entry(
          entry, kDiskImagePreallocatedWithUserChosenSizeXattr, xattr_val,
          sizeof(xattr_val));

      archive_entry_set_perm(entry, 0660);

      ret = archive_write_header(out_.get(), entry);
      if (ret != ARCHIVE_OK) {
        MarkFailed("failed to write header", out_.get());
        break;
      }

      if (!zstd_ && archive_entry_size_is_set(entry) &&
          archive_entry_size(entry) > 0) {
        set_source_size(static_cast<uint64_t>(archive_entry_size(entry)));
        use_uncompressed_progress_ = true;
      }

      // zstd filter in libarchive does not have `read_header`
      // and its entry size is thus unset
      if (zstd_ && !archive_entry_size_is_set(entry)) {
        copying_data_ = true;
      } else {
        copying_data_ = archive_entry_size(entry) > 0;
      }
    }

    if (copying_data_) {
      uint64_t bytes_copied = CopyEntry(io_limit);
      io_limit -= std::min(bytes_copied, io_limit);
      if (status() == DISK_STATUS_IN_PROGRESS) {
        if (use_uncompressed_progress_) {
          AccumulateProcessedSize(bytes_copied);
        } else {
          la_int64_t compressed_bytes = archive_filter_bytes(in_.get(), -1);
          if (compressed_bytes > 0) {
            set_processed_size(static_cast<uint64_t>(compressed_bytes));
          }
        }
      }
    }

    if (!copying_data_) {
      int ret = archive_write_finish_entry(out_.get());
      if (ret != ARCHIVE_OK) {
        MarkFailed("failed to finish entry", out_.get());
        break;
      }
    }
  } while (status() == DISK_STATUS_IN_PROGRESS && io_limit > 0);

  // More copying is to be done (or there was a failure).
  return false;
}

// Note that this is extremely similar to VmExportOperation::CopyEntry()
// implementation. The difference is the disk writer supports
// archive_write_data_block() API that handles sparse files, whereas generic
// writer does not, so we have to use separate implementations.
uint64_t TerminaVmImportOperation::CopyEntry(uint64_t io_limit) {
  uint64_t bytes_copied = 0;

  do {
    const void* buff;
    size_t size;
    la_int64_t offset;
    int ret = archive_read_data_block(in_.get(), &buff, &size, &offset);
    if (ret == ARCHIVE_EOF) {
      copying_data_ = false;
      break;
    }

    if (ret != ARCHIVE_OK) {
      MarkFailed("failed to read data block", in_.get());
      break;
    }

    ret = archive_write_data_block(out_.get(), buff, size, offset);
    if (ret != ARCHIVE_OK) {
      MarkFailed("failed to write data block", out_.get());
      break;
    }

    bytes_copied += size;
  } while (bytes_copied < io_limit);
  return bytes_copied;
}

void TerminaVmImportOperation::Finalize() {
  archive_read_close(in_.get());
  // Free the input archive.
  in_.reset();
  // Close the file descriptor.
  in_fd_.reset();

  int ret = archive_write_close(out_.get());
  if (ret != ARCHIVE_OK) {
    MarkFailed("libarchive: failed to close writer", out_.get());
    return;
  }
  // Free the output archive structures.
  out_.reset();

  auto temp_disk_image_path =
      output_dir_.GetPath().Append(dest_image_path_.BaseName());

  // set vm type on the temp image before replacing the destination so a
  // failure cleans up output_dir_ without touching dest_image_path_.
  {
    base::ScopedFD fd(HANDLE_EINTR(open(temp_disk_image_path.value().c_str(),
                                        O_WRONLY | O_CLOEXEC | O_NOFOLLOW)));
    if (!fd.is_valid()) {
      MarkFailed("Unable to open temp image to write vm type", nullptr);
      return;
    }
    if (!SetDiskImageVmType(fd, dest_vm_type_)) {
      MarkFailed("Unable to set destination vm type", nullptr);
      return;
    }
  }

  // Move the disk image file to the top level where it belongs and remove the
  // temp directory.
  base::File::Error err;
  if (!base::ReplaceFile(temp_disk_image_path, dest_image_path_, &err)) {
    LOG(ERROR) << "Unable to rename imported disk image: " << err;
    MarkFailed("Unable to rename imported disk image", nullptr);
    return;
  }

  if (!output_dir_.Delete()) {
    LOG(ERROR) << "Failed to delete temporary import directory";
  }

  set_status(DISK_STATUS_CREATED);
}

std::unique_ptr<VmResizeOperation> VmResizeOperation::Create(
    const VmId vm_id,
    StorageLocation location,
    const base::FilePath disk_path,
    uint64_t disk_size,
    StartResizeCallback start_resize_cb,
    ProcessResizeCallback process_resize_cb) {
  DiskImageStatus status = DiskImageStatus::DISK_STATUS_UNKNOWN;
  std::string failure_reason;
  std::move(start_resize_cb)
      .Run(vm_id, location, disk_size, &status, &failure_reason);

  auto op = base::WrapUnique(new VmResizeOperation(
      std::move(vm_id), std::move(location), std::move(disk_path),
      std::move(disk_size), std::move(process_resize_cb)));

  op->set_status(status);
  op->set_failure_reason(failure_reason);

  return op;
}

VmResizeOperation::VmResizeOperation(const VmId vm_id,
                                     StorageLocation location,
                                     const base::FilePath disk_path,
                                     uint64_t disk_size,
                                     ProcessResizeCallback process_resize_cb)
    : DiskImageOperation(std::move(vm_id)),
      process_resize_cb_(std::move(process_resize_cb)),
      location_(std::move(location)),
      disk_path_(std::move(disk_path)),
      target_size_(std::move(disk_size)) {}

bool VmResizeOperation::ExecuteIo(uint64_t io_limit) {
  DiskImageStatus status = DiskImageStatus::DISK_STATUS_UNKNOWN;
  std::string failure_reason;
  process_resize_cb_.Run(vm_id(), location_, target_size_, &status,
                         &failure_reason);

  set_status(status);
  set_failure_reason(failure_reason);

  if (status != DISK_STATUS_IN_PROGRESS) {
    return true;
  }

  return false;
}

void VmResizeOperation::Finalize() {}

// Returns disk image vm type obtained from xattrs if it exist.
std::optional<vm_tools::apps::VmType> GetDiskImageVmType(
    const std::string& disk_path) {
  static_assert(
      vm_tools::apps::VmType_MAX < 100,
      "VmType enum has more than two digits, update xattr buffer size");
  static const int xattr_max_size = 2;
  std::string xattr_vm_type;
  xattr_vm_type.resize(xattr_max_size);

  ssize_t bytes_read = getxattr(disk_path.c_str(), kDiskImageVmTypeXattr,
                                xattr_vm_type.data(), sizeof(xattr_vm_type));
  if (bytes_read < 0) {
    PLOG(WARNING) << "Unable to obtain xattr " << kDiskImageVmTypeXattr
                  << " for file " << disk_path;
    return {};
  }
  if (bytes_read <= xattr_max_size) {
    xattr_vm_type.resize(bytes_read);
  }

  int vm_type_int;
  if (!base::StringToInt(xattr_vm_type, &vm_type_int)) {
    LOG(ERROR) << "VM type xattr of " << xattr_vm_type
               << " was not a valid int.";
    return {};
  }
  if (!vm_tools::apps::VmType_IsValid(vm_type_int)) {
    LOG(ERROR) << "VM type of " << vm_type_int << " was not valid.";
    return {};
  }
  vm_tools::apps::VmType disk_image_vm_type =
      static_cast<vm_tools::apps::VmType>(vm_type_int);

  return disk_image_vm_type;
}

bool SetDiskImageVmType(const base::ScopedFD& fd,
                        vm_tools::apps::VmType vm_type) {
  std::string vm_type_str = base::NumberToString(static_cast<int>(vm_type));
  return fsetxattr(fd.get(), kDiskImageVmTypeXattr, vm_type_str.c_str(),
                   vm_type_str.size(), 0) == 0;
}

}  // namespace vm_tools::concierge
