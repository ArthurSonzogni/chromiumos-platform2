// Copyright 2022 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "diagnostics/cros_healthd/executor/utils/sandboxed_process.h"

#include <inttypes.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>

#include <string>
#include <string_view>
#include <vector>

#include <base/files/file_path.h>
#include <base/files/file_util.h>
#include <base/logging.h>
#include <base/strings/string_number_conversions.h>
#include <base/strings/string_util.h>
#include <base/strings/stringprintf.h>
#include <base/time/time.h>
#include <brillo/process/process.h>
#include <vboot/crossystem.h>

#include "diagnostics/base/file_utils.h"

namespace diagnostics {

// This flag is for development only. Setting it to `1` disables the seccomp
// policy and generates the strace log at /tmp/delegate_strace.log.
// Note that the unit tests will fail if it is on to prevent landing it
// accidentally.
// After trigger the process, the following commands can be used to generate the
// secommp policy:
/*
DUT={Your DUT}
scp $DUT:/tmp/delegate_strace.log /tmp/delegate_strace.log
# Try to remove all the minijail syscalls
sed -i '0,/prctl(0x26/d' /tmp/delegate_strace.log
~/chromiumos/src/platform/minijail/tools/generate_seccomp_policy.py \
  /tmp/delegate_strace.log
*/
#define GENERATE_STRACE_LOG_MODE 0

namespace {

uint32_t FetchJailedProcessPid(uint32_t parent_pid) {
  base::FilePath pid_file = base::FilePath("/proc")
                                .Append(base::NumberToString(parent_pid))
                                .Append("task")
                                .Append(base::NumberToString(parent_pid))
                                .Append("children");

  std::string pid_str;
  if (!ReadAndTrimString(pid_file, &pid_str)) {
    return 0;
  }

  // We assume that the minijail only has one child process.
  uint32_t pid;
  if (!base::StringToUint(pid_str, &pid)) {
    return 0;
  }

  return pid;
}

}  // namespace

SandboxedProcess::SandboxedProcess() = default;

SandboxedProcess::~SandboxedProcess() {
  Reset(0);
}

SandboxedProcess::SandboxedProcess(const std::vector<std::string>& command,
                                   std::string_view seccomp_filename,
                                   const Options& options)
    : command_(command),
      mount_points_(options.mount_points),
      enable_landlock_(options.enable_landlock),
      skip_sandbox_(options.skip_sandbox) {
  // Per our security requirement, it is not allowed to invoke a sandboxed
  // process as root. In addition, minijail would refuse to start the subprocess
  // when the user is specified as root.
  CHECK(options.user != "root")
      << "Invoking a sandboxed process as root is not allowed.";
  auto seccomp_file =
      base::FilePath(kSeccompPolicyDirectory).Append(seccomp_filename);
  sandbox_arguments_ = {
      // Enter new pivot_root.
      "-P", "/mnt/empty",
      // Enter a new VFS mount namespace.
      "-v",
      // Slvae is the default mount mode for "-v". Set it explicitly for DLC.
      "-Kslave",
      // Remount /proc readonly.
      "-r",
      // Run inside a new IPC namespace.
      "-l",
      // Create a new UTS/hostname namespace.
      "--uts",
      // Set user.
      "-u", options.user,
      // Set group. The group is assume to be the same as user.
      "-g", options.user,
      // Inherit all the supplementary groups of the user specified with -u.
      "-G",
      // Restrict capabilities.
      "-c", base::StringPrintf("0x%" PRIx64, options.capabilities_mask),
      // Set the process’s no_new_privs bit.
      "-n",
      // Bind mount root.
      "-b", "/",
      // Mount minimal nodes from /dev.
      "-d",
      // Bind mount /dev/log for logging.
      "-b", "/dev/log",
      // Create a new tmpfs filesystem for /tmp and others paths so we can mount
      // necessary files under these paths.
      // We should not use minijail_mount_tmp() to create /tmp when we have file
      // to bind mount. See minijail_enter() for more details.
      "-k", "tmpfs,/tmp,tmpfs",
      // Mount tmpfs on /proc. Note that if whole proc is needed, `-b /proc` is
      // still applicatibable.
      "-k", "tmpfs,/proc,tmpfs",
      // Mount tmpfs on /run.
      "-k", "tmpfs,/run,tmpfs",
      // Mount tmpfs on /sys.
      "-k", "tmpfs,/sys,tmpfs",
      // Mount tmpfs on /var.
      "-k", "tmpfs,/var,tmpfs"};

  if constexpr (GENERATE_STRACE_LOG_MODE) {
    sandbox_arguments_.push_back("--no-default-runtime-environment");
  } else {
    // Set seccomp policy file.
    sandbox_arguments_.push_back("-S");
    sandbox_arguments_.push_back(seccomp_file.value());
  }

  if (options.enter_network_namespace) {
    // Enter a new network namespace.
    sandbox_arguments_.push_back("-e");
  }
  if (options.mount_dlc) {
    // The arguments "-v -Kslave" could allow propagation of mounted DLC image.
    // Recursively bind mount "/run/imageloader" to access DLC.
    sandbox_arguments_.push_back("-k");
    sandbox_arguments_.push_back(
        "/run/imageloader,/run/imageloader,none,MS_BIND|MS_REC");
  }
}

void SandboxedProcess::AddArg(const std::string& arg) {
  command_.push_back(arg);
}

bool SandboxedProcess::Start() {
  if (!PrepareSandboxArguments()) {
    return false;
  }

  if constexpr (GENERATE_STRACE_LOG_MODE) {
    LOG(ERROR) << "Executer is in GENERATE_STRACE_LOG_MODE. Seccomp policy is "
                  "skipped.";
    BrilloProcessAddArg("/usr/local/bin/strace");
    BrilloProcessAddArg("-f");
    BrilloProcessAddArg("-X");
    BrilloProcessAddArg("verbose");
    BrilloProcessAddArg("-o");
    BrilloProcessAddArg("/tmp/delegate_strace.log");
    BrilloProcessAddArg("--");
  }

  if (!skip_sandbox_) {
    BrilloProcessAddArg(kMinijailBinary);
    for (const std::string& arg : sandbox_arguments_) {
      BrilloProcessAddArg(arg);
    }
    BrilloProcessAddArg("--");
  } else {
    // Should skip the sandbox.
    if (!IsDevMode()) {
      LOG(ERROR) << "Cannot skip sandbox in normal mode.";
      return false;
    }
  }

  for (const std::string& arg : command_) {
    BrilloProcessAddArg(arg);
  }
  SetCloseUnusedFileDescriptors(true);
  return BrilloProcessStart();
}

bool SandboxedProcess::Kill(int signal, int timeout) {
  LOG(ERROR)
      << "You should not call |Kill| function in Sandbox Process which might "
         "generate zombie process. Use |KillAndWaitSandboxProcess| instead.";
  return brillo::ProcessImpl::Kill(signal, timeout);
}

void SandboxedProcess::Reset(pid_t new_pid) {
  if (pid() != 0) {
    KillAndWaitSandboxProcess();
  }
  brillo::ProcessImpl::Reset(new_pid);
}

int SandboxedProcess::KillAndWaitSandboxProcess() {
  if (pid() == 0) {
    LOG(ERROR) << "Try to kill a SandboxedProcess which is not tracking any "
                  "running process";
    // No process is running and there is nothing to be killed.
    return -1;
  }
  constexpr base::TimeDelta timeout = base::Seconds(3);
  // Send SIGTERM first to prevent minijail show the warning message of SIGKILL.
  int return_code = KillJailedProcess(SIGTERM, timeout);
  if (pid() == 0) {
    return return_code;
  }
  return KillJailedProcess(SIGKILL, timeout);
}

int SandboxedProcess::KillJailedProcess(int signal, base::TimeDelta timeout) {
  CHECK(pid() != 0) << "No process is currently running";
  // If we send SIGKILL to minijail first, it will become zombie because the
  // mojo socket is still there. Killing the jailed process first will make sure
  // we release the socket resources.
  uint32_t jailed_process_pid = 0;
  base::TimeTicks start_signal = base::TimeTicks::Now();
  do {
    if (jailed_process_pid == 0) {
      if (skip_sandbox_) {
        jailed_process_pid = pid();
      } else {
        jailed_process_pid = FetchJailedProcessPid(pid());
      }
      // If jailed_process_pid is 0, the jailed process could be not started yet
      // or had terminated. So we need to retry for the first case.
      if (jailed_process_pid != 0 && kill(jailed_process_pid, signal) < 0) {
        PLOG(ERROR) << "Unable to send signal to " << jailed_process_pid;
        return -1;
      }
    }

    int status = 0;
    pid_t w = waitpid(pid(), &status, WNOHANG);
    if (w < 0) {
      if (errno == ECHILD) {
        UpdatePid(0);
        return status;
      }
      PLOG(ERROR) << "Waitpid returned " << w;
      return -1;
    }

    // In normal case, the first |w| we receive is the pid of jailed process. We
    // still need to wait until the minijail process is terminated. Once it's
    // done, we update the pid to 0 so the brillo::Process won't kill the
    // process again.
    if (w == pid()) {
      UpdatePid(0);
      return status;
    }
    usleep(100);
  } while ((base::TimeTicks::Now() - start_signal) <= timeout);

  LOG(ERROR) << "Failed to kill jail process by signal within "
             << timeout.InSeconds() << " seconds";
  return -1;
}

// Prepares some arguments which need to be handled before use.
bool SandboxedProcess::PrepareSandboxArguments() {
  if (enable_landlock_) {
    sandbox_arguments_.push_back("--fs-default-paths");

    // Apply landlock option to `/dev` subdirectories that are bind-mounted by
    // --mount-dev option.
    for (const auto& mount_dev_node : kMountDevNodes) {
      sandbox_arguments_.push_back("--fs-path-rw");
      sandbox_arguments_.push_back(std::string(mount_dev_node));
    }
  }

  for (const MountPoint& mount_point : mount_points_) {
    if (!IsPathExists(mount_point.path)) {
      if (mount_point.is_required) {
        LOG(ERROR) << "Required mount file does not exist: "
                   << mount_point.path;
        return false;
      }
      DLOG(INFO) << "Try to mount a file which doesn't exist: "
                 << mount_point.path;
      continue;
    }

    // Bind mount arguments, must be included for process access to the files.
    sandbox_arguments_.push_back("-b");
    if (mount_point.writable) {
      sandbox_arguments_.push_back(mount_point.path.value() + "," +
                                   mount_point.path.value() + ",1");
    } else {
      sandbox_arguments_.push_back(mount_point.path.value());
    }

    // Landlock arguments, provide an additional layer of security on top of
    // bind-mount. This argument will have no effect in kernel version < 5.10.
    if (enable_landlock_) {
      if (mount_point.writable) {
        sandbox_arguments_.push_back("--fs-path-rw");
      } else {
        sandbox_arguments_.push_back("--fs-path-ro");
      }
      sandbox_arguments_.push_back(mount_point.path.value());
    }
  }

  return true;
}

void SandboxedProcess::BrilloProcessAddArg(const std::string& arg) {
  brillo::ProcessImpl::AddArg(arg);
}

bool SandboxedProcess::BrilloProcessStart() {
  return brillo::ProcessImpl::Start();
}

// Checks if a file exist. For mocking.
bool SandboxedProcess::IsPathExists(const base::FilePath& path) const {
  return base::PathExists(path);
}

bool SandboxedProcess::IsDevMode() const {
  int value = ::VbGetSystemPropertyInt("cros_debug");
  LOG_IF(ERROR, value == -1) << "Cannot get cros_debug from crossystem.";
  // If fails to get value, the value will be -1. Treat it as false.
  return value == 1;
}

#undef GENERATE_STRACE_LOG_MODE

}  // namespace diagnostics
