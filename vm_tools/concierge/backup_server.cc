// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "vm_tools/concierge/backup_server.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

// clang-format off
#include <linux/vm_sockets.h>  // Needs to come after sys/socket.h
// clang-format on

#include <algorithm>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

#include <base/files/file_path.h>
#include <base/files/file_util.h>
#include <base/logging.h>
#include <base/memory/ptr_util.h>
#include <base/posix/eintr_wrapper.h>
#include <base/strings/stringprintf.h>
#include <chromeos/scoped_minijail.h>

namespace vm_tools::concierge {
namespace {

constexpr char k9sBinaryPath[] = "/usr/bin/9s";
constexpr char k9sSeccompPolicyPath[] = "/usr/share/policy/9s-seccomp.policy";

constexpr uint32_t kZstdFrameMagic = 0xFD2FB528;
constexpr uint32_t kZstdSeekTableSkippableMagic = 0x184D2A5E;
constexpr uint32_t kZstdSeekTableFooterMagic = 0x8F92EAB1;
constexpr uint64_t kZstdSeekTableFooterSize = 9;
constexpr uint64_t kZstdSkippableHeaderSize = 8;
constexpr uint64_t kMaxSeekTableBytes = 64ULL * 1024 * 1024;
constexpr uint64_t kMaxZstdFrameSize = 16ULL * 1024 * 1024;

constexpr char kBtrfsMagic[] = "_BHRfS_M";
constexpr size_t kBtrfsMagicLen = 8;
constexpr off_t kBtrfsMagicOffset = 0x10040;

constexpr off_t kTarUstarOffset = 257;
constexpr char kTarUstarMagic[] = "ustar";
constexpr uint8_t kGzipMagic0 = 0x1F;
constexpr uint8_t kGzipMagic1 = 0x8B;

bool PreadExact(int fd, void* buf, size_t count, off_t offset) {
  uint8_t* dst = static_cast<uint8_t*>(buf);
  size_t total = 0;
  while (total < count) {
    ssize_t n = HANDLE_EINTR(pread(fd, dst + total, count - total,
                                   offset + static_cast<off_t>(total)));
    if (n <= 0) {
      return false;
    }
    total += static_cast<size_t>(n);
  }
  return true;
}

uint32_t ReadLe32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

enum class SeekableZstdStatus {
  kValid,
  kNotSeekable,
  kCorrupt,
};

SeekableZstdStatus CheckSeekableZstd(int fd,
                                     uint64_t file_size,
                                     std::string* out_error) {
  if (file_size < kZstdSkippableHeaderSize + kZstdSeekTableFooterSize) {
    return SeekableZstdStatus::kNotSeekable;
  }

  uint8_t footer[kZstdSeekTableFooterSize];
  if (!PreadExact(fd, footer, sizeof(footer),
                  static_cast<off_t>(file_size - kZstdSeekTableFooterSize))) {
    *out_error = "Failed to read backup file footer.";
    return SeekableZstdStatus::kCorrupt;
  }

  if (ReadLe32(footer + 5) != kZstdSeekTableFooterMagic) {
    return SeekableZstdStatus::kNotSeekable;
  }

  const uint32_t num_frames = ReadLe32(footer);
  const uint8_t descriptor = footer[4];
  if ((descriptor & 0x7C) != 0) {
    *out_error = "Seekable zstd archive has unsupported seek table flags.";
    return SeekableZstdStatus::kCorrupt;
  }

  const bool checksum_flag = (descriptor & 0x80) != 0;
  const uint64_t entry_size = checksum_flag ? 12 : 8;
  const uint64_t entries_size = static_cast<uint64_t>(num_frames) * entry_size;
  if (entries_size > kMaxSeekTableBytes ||
      entries_size + kZstdSkippableHeaderSize + kZstdSeekTableFooterSize >
          file_size) {
    *out_error = "Corrupted seekable zstd archive: invalid seek table size.";
    return SeekableZstdStatus::kCorrupt;
  }

  const uint64_t seek_frame_offset = file_size - kZstdSeekTableFooterSize -
                                     entries_size - kZstdSkippableHeaderSize;
  uint8_t header[kZstdSkippableHeaderSize];
  if (!PreadExact(fd, header, sizeof(header),
                  static_cast<off_t>(seek_frame_offset))) {
    *out_error = "Failed to read seekable zstd skippable frame header.";
    return SeekableZstdStatus::kCorrupt;
  }

  if (ReadLe32(header) != kZstdSeekTableSkippableMagic ||
      ReadLe32(header + 4) != entries_size + kZstdSeekTableFooterSize) {
    *out_error = "Corrupted seekable zstd archive: invalid seek table header.";
    return SeekableZstdStatus::kCorrupt;
  }

  uint64_t total_compressed = 0;
  uint64_t total_decompressed = 0;
  const uint64_t entries_offset = seek_frame_offset + kZstdSkippableHeaderSize;
  constexpr uint64_t kChunkEntries = 4096;
  std::vector<uint8_t> buf(std::min<uint64_t>(num_frames, kChunkEntries) *
                           entry_size);

  uint64_t processed = 0;
  while (processed < num_frames) {
    const uint64_t batch =
        std::min<uint64_t>(num_frames - processed, kChunkEntries);
    const size_t batch_bytes = static_cast<size_t>(batch * entry_size);
    if (!PreadExact(
            fd, buf.data(), batch_bytes,
            static_cast<off_t>(entries_offset + processed * entry_size))) {
      *out_error = "Failed to read seekable zstd seek table entries.";
      return SeekableZstdStatus::kCorrupt;
    }

    for (uint64_t i = 0; i < batch; ++i) {
      const uint8_t* e = buf.data() + i * entry_size;
      const uint64_t csize = ReadLe32(e);
      const uint64_t dsize = ReadLe32(e + 4);
      if (csize > kMaxZstdFrameSize || dsize > kMaxZstdFrameSize) {
        *out_error =
            "Corrupted seekable zstd archive: frame exceeds size limit.";
        return SeekableZstdStatus::kCorrupt;
      }
      total_compressed += csize;
      total_decompressed += dsize;
      if (total_compressed > seek_frame_offset) {
        *out_error =
            "Corrupted seekable zstd archive: compressed frames exceed file "
            "size.";
        return SeekableZstdStatus::kCorrupt;
      }
    }
    processed += batch;
  }

  if (total_decompressed == 0) {
    *out_error = "Seekable zstd backup archive is empty.";
    return SeekableZstdStatus::kCorrupt;
  }

  return SeekableZstdStatus::kValid;
}

bool ClearCloexec(int fd) {
  int flags = fcntl(fd, F_GETFD);
  if (flags < 0) {
    return false;
  }
  return fcntl(fd, F_SETFD, flags & ~FD_CLOEXEC) == 0;
}

}  // namespace

bool ValidateBackupDiskImageFd(int fd, std::string* out_error) {
  if (fd < 0) {
    *out_error = "Invalid backup file descriptor.";
    return false;
  }

  int accmode = fcntl(fd, F_GETFL);
  if (accmode < 0) {
    *out_error = base::StringPrintf(
        "Failed to inspect file descriptor flags: %s", strerror(errno));
    return false;
  }
  if ((accmode & O_ACCMODE) != O_RDONLY) {
    *out_error = "Backup file descriptor must be opened read-only.";
    return false;
  }

  struct stat st = {};
  if (fstat(fd, &st) != 0) {
    *out_error =
        base::StringPrintf("Failed to stat backup file: %s", strerror(errno));
    return false;
  }
  if (!S_ISREG(st.st_mode)) {
    *out_error = "Backup file must be a regular file.";
    return false;
  }
  if (st.st_size < 0) {
    *out_error = "Invalid backup file size.";
    return false;
  }
  const uint64_t file_size = static_cast<uint64_t>(st.st_size);

  std::string zstd_err;
  switch (CheckSeekableZstd(fd, file_size, &zstd_err)) {
    case SeekableZstdStatus::kValid:
      return true;
    case SeekableZstdStatus::kCorrupt:
      *out_error = std::move(zstd_err);
      return false;
    case SeekableZstdStatus::kNotSeekable:
      break;
  }

  if (file_size >= static_cast<uint64_t>(kBtrfsMagicOffset) + kBtrfsMagicLen) {
    char magic[kBtrfsMagicLen] = {};
    if (PreadExact(fd, magic, sizeof(magic), kBtrfsMagicOffset) &&
        memcmp(magic, kBtrfsMagic, kBtrfsMagicLen) == 0) {
      return true;
    }
  }

  uint8_t head[4] = {};
  if (file_size >= sizeof(head) && PreadExact(fd, head, sizeof(head), 0)) {
    bool is_legacy_tar = false;
    if (file_size >= static_cast<uint64_t>(kTarUstarOffset) + 5) {
      char ustar[5] = {};
      if (PreadExact(fd, ustar, sizeof(ustar), kTarUstarOffset) &&
          memcmp(ustar, kTarUstarMagic, sizeof(ustar)) == 0) {
        is_legacy_tar = true;
      }
    }

    if ((head[0] == kGzipMagic0 && head[1] == kGzipMagic1) || is_legacy_tar) {
      *out_error =
          "Unsupported backup format: legacy container backups (.tini/.tar.gz) "
          "are not supported; only seekable zstd VM disk backups (.img.zst) or "
          "raw btrfs images are supported.";
      return false;
    }

    if (ReadLe32(head) == kZstdFrameMagic) {
      *out_error =
          "Unsupported backup format: non-seekable zstd archives cannot be "
          "mounted directly; only seekable zstd VM disk backups (.img.zst) or "
          "raw btrfs images are supported.";
      return false;
    }
  }

  *out_error =
      "Unsupported backup format: expected a seekable zstd VM disk backup "
      "(.img.zst) or raw btrfs disk image.";
  return false;
}

// static
std::unique_ptr<BackupServer> BackupServer::Create(uint32_t vsock_cid,
                                                   base::ScopedFD image_fd,
                                                   std::string* out_error) {
  if (!image_fd.is_valid()) {
    *out_error = "Invalid backup file descriptor.";
    return nullptr;
  }

  base::ScopedFD listen_fd(socket(AF_VSOCK, SOCK_STREAM | SOCK_CLOEXEC, 0));
  if (!listen_fd.is_valid()) {
    *out_error = base::StringPrintf("Failed to create vsock listener: %s",
                                    strerror(errno));
    return nullptr;
  }

  struct sockaddr_vm svm = {
      .svm_family = AF_VSOCK,
      .svm_port = VMADDR_PORT_ANY,
      .svm_cid = VMADDR_CID_ANY,
  };
  if (bind(listen_fd.get(), reinterpret_cast<struct sockaddr*>(&svm),
           sizeof(svm)) != 0) {
    *out_error = base::StringPrintf("Failed to bind vsock listener: %s",
                                    strerror(errno));
    return nullptr;
  }

  if (listen(listen_fd.get(), 1) != 0) {
    *out_error = base::StringPrintf("Failed to listen on vsock socket: %s",
                                    strerror(errno));
    return nullptr;
  }

  struct sockaddr_vm bound = {};
  socklen_t bound_len = sizeof(bound);
  if (getsockname(listen_fd.get(), reinterpret_cast<struct sockaddr*>(&bound),
                  &bound_len) != 0 ||
      bound.svm_port == 0) {
    *out_error = base::StringPrintf("Failed to query bound vsock port: %s",
                                    strerror(errno));
    return nullptr;
  }

  ScopedMinijail jail(minijail_new());
  if (!jail) {
    *out_error = "Failed to allocate minijail for 9s backup server.";
    return nullptr;
  }

  minijail_namespace_pids(jail.get());
  minijail_namespace_user(jail.get());
  minijail_namespace_vfs(jail.get());
  minijail_namespace_ipc(jail.get());
  minijail_namespace_net(jail.get());
  minijail_namespace_cgroups(jail.get());
  minijail_namespace_uts(jail.get());

  std::string uid_map = base::StringPrintf("0 %d 1", geteuid());
  std::string gid_map = base::StringPrintf("0 %d 1", getegid());
  minijail_uidmap(jail.get(), uid_map.c_str());
  minijail_gidmap(jail.get(), gid_map.c_str());

  minijail_run_as_init(jail.get());
  minijail_use_caps(jail.get(), 0);
  minijail_no_new_privs(jail.get());

  if (minijail_enter_pivot_root(jail.get(), "/mnt/empty") < 0) {
    *out_error = "Failed to set pivot_root for 9s backup server.";
    return nullptr;
  }

  if (minijail_mount_with_data(jail.get(), "none", "/", "tmpfs",
                               MS_NOSUID | MS_NODEV | MS_NOEXEC,
                               "size=16777216") < 0) {
    *out_error = "Failed to mount tmpfs root for 9s backup server.";
    return nullptr;
  }

  if (minijail_bind(jail.get(), "/dev/null", "/dev/null", 1) < 0) {
    *out_error = "Failed to bind-mount /dev/null for 9s backup server.";
    return nullptr;
  }
  if (base::PathExists(base::FilePath("/dev/log")) &&
      minijail_bind(jail.get(), "/dev/log", "/dev/log", 1) < 0) {
    *out_error = "Failed to bind-mount /dev/log for 9s backup server.";
    return nullptr;
  }

  minijail_parse_seccomp_filters(jail.get(), k9sSeccompPolicyPath);
  minijail_use_seccomp_filter(jail.get());

  constexpr int kChildListenFd = 3;
  constexpr int kChildImageFd = 4;
  // Keep stdin/stdout/stderr open on /dev/null so child runtimes (e.g. Rust
  // std::sys::pal::unix::init) do not attempt dup() to sanitize standard FDs.
  base::ScopedFD dev_null_stdin(
      HANDLE_EINTR(open("/dev/null", O_RDWR | O_CLOEXEC)));
  base::ScopedFD dev_null_stdout(
      HANDLE_EINTR(open("/dev/null", O_RDWR | O_CLOEXEC)));
  base::ScopedFD dev_null_stderr(
      HANDLE_EINTR(open("/dev/null", O_RDWR | O_CLOEXEC)));
  if (!dev_null_stdin.is_valid() || !dev_null_stdout.is_valid() ||
      !dev_null_stderr.is_valid()) {
    *out_error = base::StringPrintf(
        "Failed to open /dev/null for 9s backup server: %s", strerror(errno));
    return nullptr;
  }
  if (!ClearCloexec(listen_fd.get()) || !ClearCloexec(image_fd.get())) {
    *out_error = "Failed to prepare file descriptors for 9s backup server.";
    return nullptr;
  }
  minijail_close_open_fds(jail.get());
  if (minijail_preserve_fd(jail.get(), dev_null_stdin.get(), STDIN_FILENO) <
          0 ||
      minijail_preserve_fd(jail.get(), dev_null_stdout.get(), STDOUT_FILENO) <
          0 ||
      minijail_preserve_fd(jail.get(), dev_null_stderr.get(), STDERR_FILENO) <
          0 ||
      minijail_preserve_fd(jail.get(), listen_fd.get(), kChildListenFd) < 0 ||
      minijail_preserve_fd(jail.get(), image_fd.get(), kChildImageFd) < 0) {
    *out_error = "Failed to preserve file descriptors for 9s backup server.";
    return nullptr;
  }

  // Concierge blocks SIGCHLD/SIGTERM for signalfd; restore defaults in child.
  minijail_reset_signal_mask(jail.get());
  minijail_reset_signal_handlers(jail.get());

  std::string cid_arg = std::to_string(vsock_cid);
  std::string image_fd_arg = std::to_string(kChildImageFd);
  std::string listen_arg = base::StringPrintf("vsock-fd:%d", kChildListenFd);
  char* const argv[] = {
      const_cast<char*>(k9sBinaryPath),
      const_cast<char*>("--accept_cid"),
      const_cast<char*>(cid_arg.c_str()),
      const_cast<char*>("--disk-image-fd"),
      const_cast<char*>(image_fd_arg.c_str()),
      const_cast<char*>(listen_arg.c_str()),
      nullptr,
  };

  pid_t child_pid = -1;
  int ret = minijail_run_pid(jail.get(), k9sBinaryPath, argv, &child_pid);
  if (ret < 0 || child_pid <= 0) {
    *out_error = base::StringPrintf("Failed to launch 9s backup server: %s",
                                    strerror(-ret));
    return nullptr;
  }

  return base::WrapUnique(new BackupServer(bound.svm_port, child_pid));
}

BackupServer::BackupServer(uint32_t port, pid_t pid) : port_(port), pid_(pid) {}

BackupServer::~BackupServer() {
  if (pid_ > 0) {
    if (kill(pid_, SIGKILL) != 0 && errno != ESRCH) {
      PLOG(WARNING) << "Failed to send SIGKILL to 9s backup server pid "
                    << pid_;
    }
    pid_ = -1;
  }
}

bool BackupServer::OnChildExited(pid_t pid) {
  if (pid > 0 && pid == pid_) {
    pid_ = -1;
    return true;
  }
  return false;
}

}  // namespace vm_tools::concierge
