// Copyright 2020 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "crash-reporter/vm_support_proper.h"

#include <sys/socket.h>
// clang-format off
#include <linux/vm_sockets.h>  // Depends on <sys/socket.h>.
// clang-format on

#include <algorithm>
#include <array>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include <base/files/file.h>
#include <base/files/file_path.h>
#include <base/files/file_util.h>
#include <base/logging.h>
#include <base/strings/string_number_conversions.h>
#include <base/strings/string_split.h>
#include <base/strings/string_util.h>
#include <base/strings/stringprintf.h>
#include <base/types/expected.h>
#include <brillo/key_value_store.h>
#include <chromeos/constants/vm_tools.h>
#include <google/protobuf/text_format.h>
#include <grpcpp/grpcpp.h>

#include "crash-reporter/constants.h"
#include "crash-reporter/crash_collection_status.h"
#include "crash-reporter/crash_reporter.pb.h"
#include "crash-reporter/paths.h"
#include "crash-reporter/user_collector.h"
#include "crash-reporter/util.h"

namespace {

constexpr char kLsbBoardKey[] = "CHROMEOS_RELEASE_BOARD";
constexpr char kOsNameKey[] = "PRETTY_NAME";
constexpr char kContainerOsReleasePath[] =
    "/mnt/stateful/lxd/storage-pools/default/containers/penguin/rootfs/etc/"
    "os-release";
constexpr char kCrosContainersLibDir[] = "/opt/google/cros-containers/lib";
constexpr char kCrosContainersEtcDir[] = "/opt/google/cros-containers/etc";

constexpr std::array<std::string_view, 7> kOneArgLdOptions = {
    "--argv0", "--library-path",         "--inhibit-rpath",     "--preload",
    "--audit", "--glibc-hwcaps-prepend", "--glibc-hwcaps-mask",
};

// Parses /proc/<pid>/cmdline for an lddtree ld-linux invocation and returns the
// target ELF path if well-formed and absolute, or std::nullopt otherwise.
std::optional<base::FilePath> ParseLdLinuxTarget(std::string_view raw_cmdline) {
  // Strip at most one trailing NUL terminator so internal empty arguments
  // (e.g. `--inhibit-rpath ""`) remain intact as empty tokens.
  if (!raw_cmdline.empty() && raw_cmdline.back() == '\0') {
    raw_cmdline.remove_suffix(1);
  }
  std::vector<std::string_view> args =
      base::SplitStringPiece(raw_cmdline, std::string_view("\0", 1),
                             base::KEEP_WHITESPACE, base::SPLIT_WANT_ALL);
  size_t i = 1;
  while (i < args.size()) {
    std::string_view arg = args[i];
    if (arg.empty() || arg[0] != '-') {
      break;
    }
    if (arg == "--") {
      ++i;
      break;
    }
    if (std::ranges::find(kOneArgLdOptions, arg) != kOneArgLdOptions.end()) {
      if (i + 1 >= args.size()) {
        return std::nullopt;
      }
      i += 2;
      continue;
    }
    if (arg == "--inhibit-cache") {
      ++i;
      continue;
    }
    // Fail closed on unrecognized ld.so flags (including --option=value and
    // non-exec options like --list or --verify).
    return std::nullopt;
  }
  if (i >= args.size() || args[i].empty()) {
    return std::nullopt;
  }
  base::FilePath candidate(args[i]);
  if (!candidate.IsAbsolute()) {
    return std::nullopt;
  }
  return candidate;
}

bool IsExecutableMappedInMaps(pid_t pid, const base::FilePath& target) {
  base::FilePath maps_path =
      paths::Get(base::StringPrintf("/proc/%d/maps", pid));
  std::string maps_contents;
  if (!base::ReadFileToString(maps_path, &maps_contents)) {
    LOG(WARNING) << "failed to read " << maps_path;
    return false;
  }
  std::vector<std::string_view> lines = base::SplitStringPiece(
      maps_contents, "\n", base::KEEP_WHITESPACE, base::SPLIT_WANT_NONEMPTY);
  for (std::string_view line : lines) {
    size_t pos = 0;
    std::string_view perms;
    bool parsed_fields = true;
    for (int field = 0; field < 5; ++field) {
      size_t start = line.find_first_not_of(" \t", pos);
      if (start == std::string_view::npos) {
        parsed_fields = false;
        break;
      }
      size_t end = line.find_first_of(" \t", start);
      if (end == std::string_view::npos) {
        parsed_fields = false;
        break;
      }
      if (field == 1) {
        perms = line.substr(start, end - start);
      }
      pos = end;
    }
    if (!parsed_fields || perms.size() < 3 || perms[2] != 'x') {
      continue;
    }
    size_t path_start = line.find_first_not_of(" \t", pos);
    if (path_start == std::string_view::npos) {
      continue;
    }
    if (line.substr(path_start) == target.value()) {
      return true;
    }
  }
  return false;
}

}  // namespace

const char VmSupportProper::kFilterConfigPath[] =
    "/etc/vm_crash_filter.textproto";
const char VmSupportProper::kBaguetteFilterConfigPath[] =
    "/opt/google/cros-containers/etc/baguette_crash_filter.textproto";

class ScopedFileDeleter {
 public:
  explicit ScopedFileDeleter(base::FilePath path) : path_(path) {}
  ~ScopedFileDeleter() {
    if (!base::DeleteFile(path_)) {
      LOG(ERROR) << "Failed to delete file " << path_.value();
    }
  }

 private:
  const base::FilePath path_;
};

VmSupportProper::VmSupportProper() {
  std::string addr = base::StringPrintf("vsock:%u:%u", VMADDR_CID_HOST,
                                        vm_tools::kCrashListenerPort);

  // It's safe to use an unencrypted/authenticated channel here because the
  // whole channel exists within a single machine, and so we can rely on the
  // kernel to provide us with confidentiality and integrity. Our usage of a
  // vsock address guarantees this.
  auto channel =
      grpc::CreateChannel(std::move(addr), grpc::InsecureChannelCredentials());
  stub_ = std::make_unique<vm_tools::cicerone::CrashListener::Stub>(
      std::move(channel));
}

void VmSupportProper::AddMetadata(UserCollector* collector) {
  base::FilePath lsb_path =
      paths::Get(paths::kEtcDirectory).Append(paths::kLsbRelease);
  std::string board;
  util::GetCachedKeyValue(
      lsb_path.BaseName(), kLsbBoardKey,
      {lsb_path.DirName(), paths::Get(kCrosContainersEtcDir)}, &board);
  collector->AddCrashMetaData("board", board);

  base::FilePath os_dir = baguette_mode_
                              ? paths::Get(paths::kEtcDirectory)
                              : paths::Get(kContainerOsReleasePath).DirName();
  std::string os_release;
  util::GetCachedKeyValue(base::FilePath("os-release"), kOsNameKey, {os_dir},
                          &os_release);
  collector->AddCrashMetaData("upload_var_vm_os_release", os_release);

  if (baguette_mode_) {
    collector->AddCrashMetaData("upload_var_vm_type", "baguette");
  }
}

void VmSupportProper::ProcessFileData(
    const base::FilePath& crash_meta_path,
    const brillo::KeyValueStore& metadata,
    const std::string& key,
    vm_tools::cicerone::CrashReport* crash_report) {
  std::string file_name;
  metadata.GetString(key, &file_name);
  base::FilePath path = crash_meta_path.DirName().Append(file_name);
  ScopedFileDeleter file_deleter(path);

  std::string* dest = nullptr;
  if (key == "payload") {
    dest = crash_report->mutable_minidump();
  } else if (key ==
             std::string(constants::kUploadTextPrefix) + "process_tree") {
    dest = crash_report->mutable_process_tree();
  }
  if (dest && !base::ReadFileToString(path, dest)) {
    LOG(ERROR) << "Failed to read file " << file_name;
  }
}

void VmSupportProper::FinishCrash(const base::FilePath& crash_meta_path) {
  // We send crash reports outside the VM via GRPC instead of storing them on
  // disk, so we delete files as we finish processing them.
  ScopedFileDeleter metadata_deleter(crash_meta_path);
  brillo::KeyValueStore metadata;
  if (!metadata.Load(crash_meta_path)) {
    LOG(ERROR) << "Failed to read metadata file";
    return;
  }

  grpc::ClientContext ctx;
  vm_tools::cicerone::CrashReport crash_report;
  vm_tools::EmptyMessage response;
  for (const auto& key : metadata.GetKeys()) {
    // These keys store file names, not raw values, which need to be read into
    // the crash report protobuf and deleted.
    if (base::StartsWith(key, constants::kUploadFilePrefix,
                         base::CompareCase::SENSITIVE) ||
        base::StartsWith(key, constants::kUploadTextPrefix,
                         base::CompareCase::SENSITIVE) ||
        key == "payload") {
      ProcessFileData(crash_meta_path, metadata, key, &crash_report);
    } else {
      std::string value;
      metadata.GetString(key, &value);
      (*crash_report.mutable_metadata())[key] = value;
    }
  }

  grpc::Status status = stub_->SendCrashReport(&ctx, crash_report, &response);
  if (!status.ok()) {
    LOG(ERROR) << "Failed to send crash report to cicerone: "
               << status.error_code() << ", " << status.error_message();
  }
}

bool VmSupportProper::GetMetricsConsent() {
  grpc::ClientContext ctx;
  vm_tools::EmptyMessage request;
  vm_tools::cicerone::MetricsConsentResponse response;
  grpc::Status status = stub_->CheckMetricsConsent(&ctx, request, &response);
  return status.ok() && response.consent_granted();
}

base::expected<void, CrashCollectionStatus> VmSupportProper::ShouldDump(
    pid_t pid) {
  auto result = InRootProcessNamespace(pid);
  if (result.has_value()) {
    result = PassesFilterConfig(pid);
  }
  return result;
}

base::expected<void, CrashCollectionStatus>
VmSupportProper::InRootProcessNamespace(pid_t pid) {
  // Namespaces are accessed via the /proc/*/ns/* set of paths. The kernel
  // guarantees that if two processes share a namespace, their corresponding
  // namespace files will have the same inode number, as reported by stat.
  //
  // For now, we are only interested in processes in the root PID
  // namespace. When invoked by the kernel in response to a crash,
  // crash_reporter will be run in the root of all the namespace hierarchies, so
  // we can easily check this by comparing the crashed process PID namespace
  // with our own.
  struct stat st;

  auto namespace_path = base::StringPrintf("/proc/%d/ns/pid", pid);
  if (stat(namespace_path.c_str(), &st) < 0) {
    return base::unexpected(
        CrashCollectionStatus::kFailureRetrievingProcessPIDNamespace);
  }
  ino_t inode = st.st_ino;

  if (stat("/proc/self/ns/pid", &st) < 0) {
    return base::unexpected(
        CrashCollectionStatus::kFailureRetrievingOwnPIDNamespace);
  }
  ino_t self_inode = st.st_ino;

  if (inode != self_inode) {
    return base::unexpected(
        CrashCollectionStatus::kVmProcessNotInRootNamespace);
  }
  return base::ok();
}

void VmSupportProper::SetBaguetteMode(bool baguette_mode) {
  baguette_mode_ = baguette_mode;
}

std::optional<base::FilePath> VmSupportProper::ResolveExecutablePath(
    pid_t pid) const {
  base::FilePath exe_symlink =
      paths::Get(base::StringPrintf("/proc/%d/exe", pid));
  base::FilePath exe_path;
  if (!base::ReadSymbolicLink(exe_symlink, &exe_path)) {
    LOG(ERROR) << "failed to read symbolic link " << exe_symlink;
    return std::nullopt;
  }

  const base::FilePath cros_containers_lib = paths::Get(kCrosContainersLibDir);
  const std::string exe_base = exe_path.BaseName().value();
  const bool is_cros_ld_linux =
      cros_containers_lib.IsParent(exe_path) &&
      base::StartsWith(exe_base, "ld-linux", base::CompareCase::SENSITIVE) &&
      exe_base.find(".so") != std::string::npos;
  if (!is_cros_ld_linux) {
    return exe_path;
  }

  base::FilePath cmdline_path =
      paths::Get(base::StringPrintf("/proc/%d/cmdline", pid));
  std::string cmdline;
  if (!base::ReadFileToString(cmdline_path, &cmdline)) {
    LOG(WARNING) << "failed to read " << cmdline_path;
    return std::nullopt;
  }

  std::optional<base::FilePath> candidate = ParseLdLinuxTarget(cmdline);
  if (!candidate.has_value()) {
    LOG(WARNING) << "failed to determine ld-linux target from " << cmdline_path;
    return std::nullopt;
  }

  base::FilePath canonical = base::MakeAbsoluteFilePath(*candidate);
  if (canonical.empty()) {
    LOG(WARNING) << "failed to canonicalize ld-linux target " << *candidate;
    return std::nullopt;
  }

  if (!IsExecutableMappedInMaps(pid, canonical)) {
    LOG(WARNING) << "ld-linux target " << canonical
                 << " is not mapped executable in pid " << pid;
    return std::nullopt;
  }

  return canonical;
}

base::expected<void, CrashCollectionStatus> VmSupportProper::PassesFilterConfig(
    pid_t pid) {
  const char* config_path =
      baguette_mode_ ? kBaguetteFilterConfigPath : kFilterConfigPath;
  // In Baguette mode we fail closed so only explicitly allowlisted processes
  // are collected. In legacy mode we fail open on missing/invalid configs so
  // we're alerted about configuration issues.
  std::string config;
  if (!base::ReadFileToString(paths::Get(config_path), &config)) {
    if (baguette_mode_) {
      LOG(INFO) << "ignoring - failed to read " << config_path;
      return base::unexpected(CrashCollectionStatus::kFilteredOut);
    }
    LOG(WARNING) << "failed to read " << config_path;
    return base::ok();  // fail open
  }
  crash::VmCrashFilters filters;
  if (!google::protobuf::TextFormat::ParseFromString(config, &filters)) {
    if (baguette_mode_) {
      LOG(INFO) << "ignoring - failed to parse " << config_path;
      return base::unexpected(CrashCollectionStatus::kFilteredOut);
    }
    LOG(WARNING) << "failed to parse " << config_path;
    return base::ok();  // fail open
  }

  if (baguette_mode_ && filters.allowed_paths_size() == 0) {
    LOG(INFO) << "ignoring - no allowed_paths configured in " << config_path;
    return base::unexpected(CrashCollectionStatus::kFilteredOut);
  }

  if (filters.allowed_paths_size() > 0 || filters.filters_size() > 0) {
    std::optional<base::FilePath> resolved = ResolveExecutablePath(pid);
    if (!resolved.has_value()) {
      if (baguette_mode_) {
        LOG(INFO) << "ignoring - could not resolve executable path for pid "
                  << pid;
        return base::unexpected(CrashCollectionStatus::kFilteredOut);
      }
      return base::ok();  // fail open
    }
    const base::FilePath& process_path = *resolved;

    if (filters.allowed_paths_size() > 0) {
      bool allowed = false;
      for (const auto& allowed_entry : filters.allowed_paths()) {
        if (allowed_entry.empty()) {
          continue;
        }
        base::FilePath allowed_path(allowed_entry);
        if (allowed_path == process_path ||
            allowed_path.IsParent(process_path)) {
          allowed = true;
          break;
        }
      }
      if (!allowed) {
        LOG(INFO) << "ignoring - process " << process_path
                  << " is not in allowed_paths";
        return base::unexpected(CrashCollectionStatus::kFilteredOut);
      }
    }

    for (const auto& f : filters.filters()) {
      if (!f.blocked_path().empty()) {
        auto blocked_path = base::FilePath(f.blocked_path());
        if (blocked_path.IsParent(process_path) ||
            blocked_path == process_path) {
          LOG(INFO) << "ignoring - processes in " << f.blocked_path()
                    << " are blocked";
          return base::unexpected(CrashCollectionStatus::kFilteredOut);
        }
      }
    }
  }

  return base::ok();
}
