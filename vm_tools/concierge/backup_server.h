// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef VM_TOOLS_CONCIERGE_BACKUP_SERVER_H_
#define VM_TOOLS_CONCIERGE_BACKUP_SERVER_H_

#include <stdint.h>
#include <sys/types.h>

#include <memory>
#include <string>

#include <base/files/scoped_file.h>

namespace vm_tools::concierge {

// Validates that |fd| is a read-only regular file containing a supported backup
// image (seekable zstd VM disk image or raw btrfs disk image). Legacy
// container backups (.tini/.tar.gz) and non-seekable zstd archives are rejected
// with a descriptive message in |out_error|.
bool ValidateBackupDiskImageFd(int fd, std::string* out_error);

// Manages a minijailed host /usr/bin/9s process serving a single read-only
// backup disk image over an ephemeral AF_VSOCK listener to one VM CID.
class BackupServer {
 public:
  static std::unique_ptr<BackupServer> Create(uint32_t vsock_cid,
                                              base::ScopedFD image_fd,
                                              std::string* out_error);

  BackupServer(const BackupServer&) = delete;
  BackupServer& operator=(const BackupServer&) = delete;
  ~BackupServer();

  uint32_t port() const { return port_; }
  pid_t pid() const { return pid_; }

  // Called when concierge reaps a child process. If |pid| matches this server,
  // clears |pid_| so the destructor does not signal a recycled PID and returns
  // true.
  bool OnChildExited(pid_t pid);

 private:
  BackupServer(uint32_t port, pid_t pid);

  uint32_t port_;
  pid_t pid_;
};

}  // namespace vm_tools::concierge

#endif  // VM_TOOLS_CONCIERGE_BACKUP_SERVER_H_
