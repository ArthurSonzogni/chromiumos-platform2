// Copyright 2012 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "crash-reporter/crash_collector.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>  // For file creation modes.
#include <inttypes.h>
#include <linux/limits.h>  // PATH_MAX
#include <string.h>
#include <sys/mman.h>     // for memfd_create
#include <sys/types.h>    // for mode_t and gid_t.
#include <sys/utsname.h>  // For uname.
#include <sys/wait.h>     // For waitpid.
#include <unistd.h>       // For execv and fork.

#include <algorithm>
#include <cstdint>
#include <ctime>
#include <optional>
#include <set>
#include <utility>
#include <vector>

#include <base/check.h>
#include <base/check_op.h>
#include <base/containers/span.h>
#include <base/files/file_enumerator.h>
#include <base/files/file_path.h>
#include <base/files/file_util.h>
#include <base/files/scoped_file.h>
#include <base/functional/bind.h>
#include <base/logging.h>
#include <base/memory/ref_counted.h>
#include <base/memory/scoped_refptr.h>
#include <base/notreached.h>
#include <base/posix/eintr_wrapper.h>
#include <base/rand_util.h>
#include <base/run_loop.h>
#include <base/scoped_clear_last_error.h>
#include <base/strings/strcat.h>
#include <base/strings/string_number_conversions.h>
#include <base/strings/string_split.h>
#include <base/strings/string_util.h>
#include <base/strings/stringprintf.h>
#include <base/task/single_thread_task_runner.h>
#include <base/types/expected.h>
#include <brillo/dbus/data_serialization.h>
#include <brillo/key_value_store.h>
#include <brillo/process/process.h>
#include <brillo/syslog_logging.h>
#include <brillo/userdb_utils.h>
#include <chromeos/constants/crash_reporter.h>
#include <debugd/dbus-constants.h>
#include <metrics/metrics_library.h>
#include <policy/device_policy_impl.h>
#include <re2/re2.h>
#include <redaction_tool/libmetrics_metrics_recorder.h>
#include <redaction_tool/redaction_tool.h>
// clang-format off
#include <zlib.h>
// clang-format on

#include "crash-reporter/constants.h"
#include "crash-reporter/crash_collection_status.h"
#include "crash-reporter/crash_collector_names.h"
#include "crash-reporter/crash_sending_mode.h"
#include "crash-reporter/detailed_hardware_data.h"
#include "crash-reporter/paths.h"
#include "crash-reporter/util.h"
#include "crash-reporter/vm_support.h"

namespace {

const char kCollectChromeFile[] =
    "/mnt/stateful_partition/etc/collect_chrome_crashes";
const char kDefaultUserName[] = "chronos";
const char kShellPath[] = "/bin/sh";
const char kDaemonStoreKey[] = "using_daemon_store";
const char kEarlyCrashKey[] = "is_early_boot";
const char kChannelKey[] = "channel";
// These should be kept in sync with variations::kNumExperimentsKey and
// variations::kExperimentListKey in the chromium repo.
const char kVariationsKey[] = "variations";
const char kNumExperimentsKey[] = "num-experiments";
// Arbitrarily say we won't accept more than 1MiB for the variations file
const int64_t kArbitraryMaxVariationsSize = 1 << 20;

// Name for eventlog attached to report. Also used as metadata key.
constexpr char kEventLogName[] = "eventlog";

// Key of the lsb-release entry containing the OS version.
const char kLsbOsVersionKey[] = "CHROMEOS_RELEASE_VERSION";

// Key of the lsb-release entry containing the OS milestone.
const char kLsbOsMilestoneKey[] = "CHROMEOS_RELEASE_CHROME_MILESTONE";

// Key of the lsb-release entry containing the OS description.
const char kLsbOsDescriptionKey[] = "CHROMEOS_RELEASE_DESCRIPTION";

// Key of the lsb-release entry containing the channel.
const char kLsbChannelKey[] = "CHROMEOS_RELEASE_TRACK";

// Environment variable set by minijail that includes the path to a seccomp
// policy if one is defined.
constexpr char kEnvSeccompPolicyPath[] = "SECCOMP_POLICY_PATH=";

// Sentinel value indicating CrashSeverityEnumToString() received a non-enum
// value.
constexpr char kUnknownCrashSeverityEnumString[] =
    "unknown-crash-severity-enum";

// Sentinel value indicating ProductEnumToString() received a non-enum value.
constexpr char kUnknownProductEnumString[] = "unknown-product-enum";

// UMA histogram names to record the computed crash severity and product.
constexpr char kStabilityErrorHistogram[] = "ChromeOS.Stability.Error";
constexpr char kStabilityFatalHistogram[] = "ChromeOS.Stability.Fatal";
constexpr char kStabilityInfoHistogram[] = "ChromeOS.Stability.Info";
constexpr char kStabilityUnknownEnumValueHistogram[] =
    "ChromeOS.Stability.UnknownValue";
constexpr char kStabilityUnspecifiedHistogram[] =
    "ChromeOS.Stability.Unspecified";
constexpr char kStabilityWarningHistogram[] = "ChromeOS.Stability.Warning";

// UMA histogram name to record the result of adding a weight for crash metrics.
constexpr char kAddWeightResultHistogram[] =
    "Platform.CrashCollector.AddWeightResult";

#if !USE_KVM_GUEST
// Directory mode of the user crash spool directory.
// This is SGID so that files created in it are also accessible to the group.
const mode_t kUserCrashPathMode = 02770;
#endif

// Directory mode of the system crash spool directory.
// This is SGID so that files created in it are also accessible to the group.
const mode_t kSystemCrashDirectoryMode = 02770;

// Directory mode of the run time state directory.
// Since we place flag files in here for checking by tests, we make it readable.
constexpr mode_t kSystemRunStateDirectoryMode = 0755;

// Directory mode of /var/lib/crash_reporter.
constexpr mode_t kCrashReporterStateDirectoryMode = 0700;

constexpr gid_t kRootGroup = 0;

// Directory mode of /run/metrics/external/crash-reporter. Anyone in "metrics"
// group can read/write, and not readable by any other user.
constexpr mode_t kSystemRunMetricsFlagMode = 0770;

// Buffer size for reading a log into memory.
constexpr size_t kMaxLogSize = 1024 * 1024;

// Limit how many processes we walk back up.  This avoids any possible races
// and loops, and we probably don't need that many in the first place.
constexpr size_t kMaxParentProcessLogs = 8;

const char kCollectionErrorSignature[] = "crash_reporter-user-collection";

#if USE_ARCPP
constexpr char kARCStatus[] = "Built with ARC++";
#elif USE_ARCVM
constexpr char kARCStatus[] = "Built with ARCVM";
#else
constexpr char kARCStatus[] = "Not built with ARC";
#endif

#define NCG(x) "(?:" x ")"
#define OPT_NCG(x) NCG(x) "?"
#define DEC_OCTET NCG("1[0-9][0-9]|2[0-4][0-9]|25[0-5]|[1-9][0-9]|[0-9]")
#define IPV4ADDRESS DEC_OCTET "\\." DEC_OCTET "\\." DEC_OCTET "\\." DEC_OCTET
#define HEXDIG "[0-9a-f]"
#define H16 NCG(HEXDIG) "{1,4}"
#define LS32 NCG(H16 ":" H16 "|" IPV4ADDRESS)
#define WB "\\b"
// clang-format off
#define IPV6ADDRESS "(?i)(" NCG( \
                                          WB NCG(H16 ":") "{6}" LS32 WB "|" \
                                        "::" NCG(H16 ":") "{5}" LS32 WB "|" \
  /* NOLINTNEXTLINE(whitespace/parens) */ \
  OPT_NCG( WB                      H16) "::" NCG(H16 ":") "{4}" LS32 WB "|" \
  /* NOLINTNEXTLINE(whitespace/parens) */ \
  OPT_NCG( WB NCG(H16 ":") "{0,1}" H16) "::" NCG(H16 ":") "{3}" LS32 WB "|" \
  /* NOLINTNEXTLINE(whitespace/parens) */ \
  OPT_NCG( WB NCG(H16 ":") "{0,2}" H16) "::" NCG(H16 ":") "{2}" LS32 WB "|" \
  /* NOLINTNEXTLINE(whitespace/parens) */ \
  OPT_NCG( WB NCG(H16 ":") "{0,3}" H16) "::" NCG(H16 ":")       LS32 WB "|" \
  /* NOLINTNEXTLINE(whitespace/parens) */ \
  OPT_NCG( WB NCG(H16 ":") "{0,4}" H16) "::"                    LS32 WB "|" \
  /* NOLINTNEXTLINE(whitespace/parens) */ \
  OPT_NCG( WB NCG(H16 ":") "{0,5}" H16) "::"                    H16  WB "|" \
  /* NOLINTNEXTLINE(whitespace/parens) */ \
  OPT_NCG( WB NCG(H16 ":") "{0,6}" H16) "::") ")"
// clang-format on

}  // namespace

const char* const CrashCollector::kUnknownValue = "unknown";

// Maximum crash reports per crash spool directory.  Note that this is
// a separate maximum from the maximum rate at which we upload these
// diagnostics.  The higher this rate is, the more space we allow for
// core files, minidumps, and kcrash logs, and equivalently the more
// processor and I/O bandwidth we dedicate to handling these crashes when
// many occur at once.  Also note that if core files are configured to
// be left on the file system, we stop adding crashes when either the
// number of core files or minidumps reaches this number.
const int CrashCollector::kMaxCrashDirectorySize = 32;

const char CrashCollector::kDefaultLogConfig[] =
    "/etc/crash_reporter_logs.conf";

// metrics user for creating /run/metrics/external/crash-reporter.
constexpr char kMetricsUserName[] = "metrics";

// metrics group for creating /run/metrics/external/crash-reporter.
constexpr char kMetricsGroupName[] = "metrics";

// CrosEventEnum for crash reports.
constexpr char kReportCountEnum[] = "Crash.Collector.CollectionCount";

// Path to the static file that contains the version number for DriveFS.
// All crashes for "drivefs" exec will be annotated with this version number.
constexpr char kDriveFsVersionPath[] = "/opt/google/drive-file-stream/version";

using base::FileEnumerator;
using base::FilePath;
using base::StringPrintf;

bool ValidatePathAndOpen(const FilePath& dir, int* outfd) {
  std::vector<std::string> components = dir.GetComponents();
  int parentfd = AT_FDCWD;

  for (const auto& component : components) {
    int dirfd = openat(parentfd, component.c_str(),
                       O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW | O_PATH);
    if (dirfd < 0) {
      PLOG(ERROR) << "Unable to access crash path: " << dir.value() << " ("
                  << component << ")";
      if (parentfd != AT_FDCWD) {
        close(parentfd);
      }
      return false;
    }
    if (parentfd != AT_FDCWD) {
      close(parentfd);
    }
    parentfd = dirfd;
  }
  *outfd = parentfd;
  return true;
}

void ExtractEnvironmentVars(const std::string& contents,
                            std::ostringstream* stream) {
  // SplitString is used instead of base::SplitStringIntoKeyValuePairs because
  // base::SplitStringIntoKeyValuePairs fails when there are two delimiters in
  // a row which happens in practice.
  std::vector<std::string> environ =
      SplitString(contents, std::string(1, '\0'), base::TRIM_WHITESPACE,
                  base::SPLIT_WANT_NONEMPTY);
  for (const std::string& line : environ) {
    if (base::StartsWith(line, kEnvSeccompPolicyPath)) {
      *stream << line << std::endl;
      break;
    }
  }
}

CrashCollector::ForcedGetCreatedCrashDirectoryByEuidStatus::
    ForcedGetCreatedCrashDirectoryByEuidStatus(
        CrashCollectionStatus status_parameter, bool out_of_capacity_parameter)
    : status(status_parameter), out_of_capacity(out_of_capacity_parameter) {}

// static
bool CrashCollector::OpenCrashDirectory(const base::FilePath& dir,
                                        mode_t expected_mode,
                                        uid_t expected_owner,
                                        gid_t expected_group,
                                        int* dirfd_out) {
  const FilePath parent_dir = dir.DirName();
  const FilePath final_dir = dir.BaseName();

  base::ScopedFD parentfd;
  if (!ValidatePathAndOpen(parent_dir,
                           base::ScopedFD::Receiver(parentfd).get())) {
    return false;
  }

  // Now handle the final part of the crash dir. Note: We omit O_CLOEXEC on
  // purpose as children will use it. (Which is why we can't get use
  // ValidatePathAndOpen to get this file descriptor.)
  const char* final_dir_str = final_dir.value().c_str();
  int dirfd_int = openat(parentfd.get(), final_dir_str,
                         O_DIRECTORY | O_NOFOLLOW | O_RDONLY);
  if (dirfd_int < 0) {
    PLOG(ERROR) << "Unable to open crash directory " << dir.value() << ": ";
    return false;
  }
  base::ScopedFD dirfd(dirfd_int);

  struct stat st;
  if (fstat(dirfd.get(), &st) < 0) {
    PLOG(ERROR) << "Unable to stat crash path: " << dir.value();
    return false;
  }

  if (st.st_uid != expected_owner) {
    LOG(ERROR) << "Incorrect owner for " << dir.value() << "; expected "
               << expected_owner << " got " << st.st_uid;
    return false;
  }
  if (st.st_gid != expected_group) {
    LOG(ERROR) << "Incorrect group for " << dir.value() << "; expected "
               << expected_group << " got " << st.st_gid;
    return false;
  }
  if ((st.st_mode & 07777) != expected_mode) {
    LOG(ERROR) << "Incorrect mode for " << dir.value() << "; expected "
               << expected_mode << " got " << st.st_mode;
    return false;
  }

  *dirfd_out = dirfd.release();
  return true;
}

// Create a directory using the specified mode/user/group, and make sure it
// is actually a directory with the specified permissions.
// static
bool CrashCollector::CreateDirectoryWithSettings(const FilePath& dir,
                                                 mode_t mode,
                                                 uid_t owner,
                                                 gid_t group,
                                                 int* dirfd_out,
                                                 mode_t files_mode) {
  const FilePath parent_dir = dir.DirName();
  const FilePath final_dir = dir.BaseName();

  int parentfd;
  if (!ValidatePathAndOpen(parent_dir, &parentfd)) {
    return false;
  }

  // Now handle the final part of the crash dir.  This one we can initialize.
  // Note: We omit O_CLOEXEC on purpose as children will use it.
  const char* final_dir_str = final_dir.value().c_str();
  int dirfd =
      openat(parentfd, final_dir_str, O_DIRECTORY | O_NOFOLLOW | O_RDONLY);
  if (dirfd < 0) {
    // We expect the directory will not always exist, so don't write an error
    // message until the creation fails as well.
    const char* errno_message = strerrordesc_np(errno);
    if (errno_message == nullptr) {
      errno_message = "Invalid errno";
    }
    std::string original_error =
        base::StrCat({"Unable to open directory ", dir.value(), ": ",
                      errno_message, "; trying to create..."});
    if (errno != ENOENT) {
      // Delete whatever is there.
      if (unlinkat(parentfd, final_dir_str, 0) < 0) {
        LOG(ERROR) << original_error;
        PLOG(ERROR) << "Unable to clean up crash path: " << dir.value();
        close(parentfd);
        return false;
      }
    }

    // It doesn't exist, so create it!  We'll recheck the mode below.
    if (mkdirat(parentfd, final_dir_str, mode) < 0) {
      if (errno != EEXIST) {
        LOG(ERROR) << original_error;
        PLOG(ERROR) << "Unable to create crash directory: " << dir.value();
        close(parentfd);
        return false;
      }
    }

    // Try once more before we give up.
    // Note: We omit O_CLOEXEC on purpose as children will use it.
    dirfd =
        openat(parentfd, final_dir_str, O_DIRECTORY | O_NOFOLLOW | O_RDONLY);
    if (dirfd < 0) {
      PLOG(ERROR) << "Unable to open crash directory: " << dir.value();
      close(parentfd);
      return false;
    }
  }
  close(parentfd);

  // Make sure the ownership/permissions are correct in case they got reset.
  // We stat it to avoid pointless metadata updates in the common case.
  struct stat st;
  if (fstat(dirfd, &st) < 0) {
    PLOG(ERROR) << "Unable to stat crash path: " << dir.value();
    close(dirfd);
    return false;
  }

  // Change the ownership before we change the mode.
  if (st.st_uid != owner || st.st_gid != group) {
    if (fchown(dirfd, owner, group)) {
      PLOG(ERROR) << "Unable to chown crash directory: " << dir.value();
      close(dirfd);
      return false;
    }
  }

  // Update the mode bits.
  if ((st.st_mode & 07777) != mode) {
    if (fchmod(dirfd, mode)) {
      PLOG(ERROR) << "Unable to chmod crash directory: " << dir.value();
      close(dirfd);
      return false;
    }
  }

  if (files_mode) {
    FileEnumerator files(dir, /*recursive=*/true,
                         FileEnumerator::FILES | FileEnumerator::DIRECTORIES |
                             FileEnumerator::SHOW_SYM_LINKS);
    for (FilePath name = files.Next(); !name.empty(); name = files.Next()) {
      const base::stat_wrapper_t st = files.GetInfo().stat();
      const FilePath subdir_path = name.DirName();
      const FilePath file = name.BaseName();

      mode_t desired_mode = files.GetInfo().IsDirectory() ? mode : files_mode;

      if (st.st_uid != owner || st.st_gid != group ||
          (st.st_mode & 07777) != desired_mode) {
        // Something needs to change, so open the file.
        int subdir_fd;
        if (subdir_path == dir) {
          subdir_fd = dirfd;
        } else {
          if (!ValidatePathAndOpen(subdir_path, &subdir_fd)) {
            close(dirfd);
            return false;
          }
        }

        int file_fd =
            openat(subdir_fd, file.value().c_str(), O_NOFOLLOW | O_RDONLY);
        if (file_fd < 0) {
          PLOG(ERROR) << "Unable to open subfile: " << name.value();
          if (subdir_fd != dirfd) {
            close(subdir_fd);
          }
          close(dirfd);
          return false;
        }

        if (subdir_fd != dirfd) {
          close(subdir_fd);
        }

        if (st.st_uid != owner || st.st_gid != group) {
          if (fchown(file_fd, owner, group)) {
            PLOG(ERROR) << "Unable to chown crash file: " << name.value();
            close(file_fd);
            close(dirfd);
            return false;
          }
        }
        if ((st.st_mode & 07777) != desired_mode) {
          if (fchmod(file_fd, desired_mode)) {
            PLOG(ERROR) << "Unable to chmod crash file: " << name.value();
            close(file_fd);
            close(dirfd);
            return false;
          }
        }

        close(file_fd);
      }
    }
  }

  if (dirfd_out) {
    *dirfd_out = dirfd;
  } else {
    close(dirfd);
  }
  return true;
}

bool CarefullyReadFileToStringWithMaxSize(const base::FilePath& path,
                                          int64_t max_size,
                                          std::string* contents) {
  const FilePath parent_dir = path.DirName();
  const FilePath file = path.BaseName();

  int parentfd;
  if (!ValidatePathAndOpen(parent_dir, &parentfd)) {
    LOG(ERROR) << "Failed to open parent dir ";
    return false;
  }
  base::ScopedFD scoped_parentfd(parentfd);
  int fd = HANDLE_EINTR(openat(parentfd, file.value().c_str(),
                               O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
  if (fd < 0) {
    PLOG(ERROR) << "Failed to open " << file.value();
    return false;
  }

  base::File f(fd);
  base::File::Info info;
  if (!f.GetInfo(&info)) {
    PLOG(ERROR) << "Failed to get file info";
    return false;
  }
  int64_t size = info.size;
  if (size > max_size) {
    LOG(ERROR) << path.value() << " is too large (" << size
               << " bytes, wanted at most " << max_size << ")";
    return false;
  }

  std::vector<uint8_t> data(size);
  // Then, read the file in to memory.
  if (!f.ReadAtCurrentPosAndCheck(data)) {
    PLOG(ERROR) << "Failed to read variant file";
    return false;
  }
  contents->append(data.begin(), data.end());

  return true;
}

CrashCollector::CrashCollector(
    CrashReporterCollector collector,
    const scoped_refptr<
        base::RefCountedData<std::unique_ptr<MetricsLibraryInterface>>>&
        metrics_lib,
    const std::string& tag)
    : CrashCollector(collector,
                     kUseNormalCrashDirectorySelectionMethod,
                     CrashSendingMode::kNormal,
                     metrics_lib,
                     tag) {}

CrashCollector::CrashCollector(
    CrashReporterCollector collector,
    CrashDirectorySelectionMethod crash_directory_selection_method,
    CrashSendingMode crash_sending_mode,
    const scoped_refptr<
        base::RefCountedData<std::unique_ptr<MetricsLibraryInterface>>>&
        metrics_lib,
    const std::string& tag)
    : collector_(collector),
      lsb_release_(FilePath(paths::kEtcDirectory).Append(paths::kLsbRelease)),
      drivefs_version_path_(FilePath(kDriveFsVersionPath)),
      system_crash_path_(paths::kSystemCrashDirectory),
      crash_reporter_state_path_(paths::kCrashReporterStateDirectory),
      log_config_path_(kDefaultLogConfig),
      max_log_size_(kMaxLogSize),
      device_policy_loaded_(false),
      device_policy_(std::make_unique<policy::DevicePolicyImpl>()),
      crash_directory_selection_method_(crash_directory_selection_method),
      crash_sending_mode_(crash_sending_mode),
      force_daemon_store_(std::nullopt),
      is_finished_(false),
      bytes_written_(0),
      metrics_lib_(metrics_lib),
      tag_(tag) {
  AddCrashMetaUploadData(constants::kCollectorKey,
                         GetNameForCollector(collector));
  if (crash_sending_mode_ == CrashSendingMode::kCrashLoop) {
    AddCrashMetaUploadData(constants::kCrashLoopModeKey, "true");
  }
}

CrashCollector::~CrashCollector() {
  if (bus_) {
    bus_->ShutdownAndBlock();
  }
}

void CrashCollector::Initialize(bool early) {
  // For early boot crash collectors, /var and /home will not be accessible.
  // Instead, collect the crashes into /run.
  if (early) {
    early_ = true;
    AddCrashMetaUploadData(kEarlyCrashKey, "true");
    system_crash_path_ = base::FilePath(paths::kSystemRunCrashDirectory);
  }
#if USE_KVM_GUEST
  if (log_config_path_ == FilePath(kDefaultLogConfig) &&
      !base::PathExists(paths::Get(kDefaultLogConfig))) {
    base::FilePath cros_containers_log_config =
        paths::Get("/opt/google/cros-containers/etc/crash_reporter_logs.conf");
    if (base::PathExists(cros_containers_log_config)) {
      log_config_path_ = cros_containers_log_config;
    }
  }
#endif  // USE_KVM_GUEST
}

bool CrashCollector::TrySetUpDBus() {
  if (bus_) {
    return true;
  }

  dbus::Bus::Options options;
  options.bus_type = dbus::Bus::SYSTEM;

  bus_ = new dbus::Bus(std::move(options));
  if (!bus_->Connect()) {
    return false;
  }

  session_manager_proxy_.reset(
      new org::chromium::SessionManagerInterfaceProxy(bus_));

  debugd_proxy_.reset(new org::chromium::debugdProxy(bus_));
  return true;
}

void CrashCollector::SetUpDBus() {
  CHECK(TrySetUpDBus());
}

bool CrashCollector::InMemoryFileExists(const base::FilePath& filename) const {
  base::FilePath base_name = filename.BaseName();
  for (const auto& in_memory_file : in_memory_files_) {
    if (std::get<0>(in_memory_file) == base_name.value()) {
      return true;
    }
  }
  return false;
}

base::ScopedFD CrashCollector::GetNewFileHandle(
    const base::FilePath& filename) {
  DCHECK(!is_finished_);
  int fd = -1;
  // Note: Getting the c_str() before calling open or memfd_create ensures that
  // PLOG works correctly -- there won't be intervening standard library calls
  // between the open / memfd_create and PLOG which could overwrite errno.
  std::string filename_string;
  const char* filename_cstr;
  switch (crash_sending_mode_) {
    case CrashSendingMode::kNormal:
      filename_string = filename.value();
      filename_cstr = filename_string.c_str();
      // The O_NOFOLLOW is redundant with O_CREAT|O_EXCL, but doesn't hurt.
      fd = HANDLE_EINTR(
          open(filename_cstr,
               O_CREAT | O_WRONLY | O_TRUNC | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
               constants::kSystemCrashFilesMode));
      if (fd < 0) {
        PLOG(ERROR) << "Could not open " << filename_cstr;
      }
      break;
    case CrashSendingMode::kCrashLoop:
      filename_string = filename.BaseName().value();
      filename_cstr = filename_string.c_str();
      fd = memfd_create(filename_cstr, MFD_CLOEXEC);
      if (fd < 0) {
        PLOG(ERROR) << "Could not memfd_create " << filename_cstr;
      }
      break;
    default:
      NOTREACHED();
  }
  return base::ScopedFD(fd);
}

int CrashCollector::WriteNewFile(const FilePath& filename,
                                 std::string_view data) {
  base::ScopedFD fd = GetNewFileHandle(filename);
  if (!fd.is_valid()) {
    PLOG(ERROR) << "WriteNewFile: Cannot open " << filename.value();
    return -1;
  }

  if (!base::WriteFileDescriptor(fd.get(), data)) {
    PLOG(ERROR) << "WriteNewFile: Cannot write " << filename.value();
    base::ScopedClearLastError restore_error;
    fd.reset();
    return -1;
  }

  if (HANDLE_EINTR(fdatasync(fd.get())) < 0) {
    PLOG(WARNING) << "WriteNewFile: Cannot sync " << filename.value();
  }

  if (crash_sending_mode_ == CrashSendingMode::kCrashLoop) {
    if (InMemoryFileExists(filename)) {
      LOG(ERROR)
          << "Duplicate file names not allowed in crash loop sending mode: "
          << filename.value();
      errno = EEXIST;
      return -1;
    }
    in_memory_files_.emplace_back(filename.BaseName().value(), std::move(fd));
  }

  int size = data.size();
  bytes_written_ += size;
  return size;
}

bool CrashCollector::CopyFdToNewFile(base::ScopedFD source_fd,
                                     const base::FilePath& target_path) {
  base::File source = base::File(std::move(source_fd));
  base::ScopedFD target_fd = GetNewFileHandle(target_path);
  if (!target_fd.is_valid()) {
    return false;
  }
  base::File target = base::File(std::move(target_fd));
  bool success = base::CopyFileContents(source, target);
  if (success && !target.Flush()) {
    PLOG(WARNING) << "CopyFdToNewFile: Cannot sync " << target_path.value();
  }
  return success;
}

std::optional<int> CrashCollector::CopyFirstNBytesOfFdToNewFile(
    int source_pipe_fd, const base::FilePath& target_path, int bytes_to_copy) {
  int bytes_written = 0;
  base::ScopedFD target_fd = GetNewFileHandle(target_path);
  if (!target_fd.is_valid()) {
    return std::nullopt;
  }

  while (bytes_to_copy > bytes_written) {
    // splice() allows us to ask the kernel to transfer the data directly from
    // the pipe (normally STDIN) to disk, without passing through our userspace.
    // In the best case, this is a zero-copy operation where the kernel just
    // transfers ownership of the memory pages from the input pipe to the
    // output. This is considerably more efficient than having us read the pipe
    // to a buffer and then write the buffer.
    ssize_t res = splice(source_pipe_fd, /*off_in=*/nullptr, target_fd.get(),
                         /*off_out=*/nullptr,
                         /*length=*/bytes_to_copy - bytes_written, /*flags=*/0);
    if (res == 0) {
      // man page: "A return value of 0 means end of input."
      return bytes_written;
    }

    if (res < 0) {
      PLOG(ERROR) << "splice failed: ";
      return std::nullopt;
    }

    bytes_written += res;
  }

  if (HANDLE_EINTR(fdatasync(target_fd.get())) < 0) {
    PLOG(WARNING) << "CopyFirstNBytesOfFdToNewFile: Cannot sync "
                  << target_path.value();
  }

  return bytes_written;
}

base::ScopedFD CrashCollector::OpenNewCompressedFileForWriting(
    const base::FilePath& filename, gzFile* compressed_output) {
  DCHECK_EQ(filename.FinalExtension(), ".gz")
      << filename.value() << " must end in .gz";
  base::ScopedFD fd = GetNewFileHandle(filename);
  if (!fd.is_valid()) {
    LOG(ERROR) << "Failed to open " << filename.value();
    return fd;
  }
  // No way to stop gzclose_w from closing the file descriptor, but we need a
  // copy to send to debugd if crash_sending_mode_ == kCrashLoopSendingMode, so
  // duplicate first. We don't *need* a duplicate for kNormalCrashSendMode, but
  // it makes the bytes_written_-updating code easier below, so we duplicate in
  // both crash sending modes.
  base::ScopedFD fd_dup(dup(fd.get()));
  if (!fd_dup.is_valid()) {
    PLOG(ERROR) << "Failed to dup file descriptor";
    return fd_dup;
  }

  *compressed_output = gzdopen(fd.get(), "wba");
  if (*compressed_output == nullptr) {
    LOG(ERROR) << "Failed to gzip " << filename.value();
    return base::ScopedFD();
  }

  // zlib now owns the file descriptor; we must not close it past this point.
  // Note that if gzdopen fails, we are still responsible for closing the file,
  // so we can't just put the release() call inside gzdopen().
  (void)fd.release();

  return fd_dup;
}

bool CrashCollector::WriteCompressedFile(gzFile compressed_output,
                                         const char* data,
                                         size_t bytes) {
  // Allow for partial writes
  ssize_t bytes_written_per_read = 0;
  do {
    int result = gzwrite(compressed_output, &data[bytes_written_per_read],
                         bytes - bytes_written_per_read);
    if (result < 0) {
      int saved_errno = errno;
      int errnum = 0;
      const char* error_msg = gzerror(compressed_output, &errnum);
      if (errnum == Z_ERRNO) {
        LOG(ERROR) << "gzwrite failed with file system error: "
                   << strerror(saved_errno);
      } else {
        LOG(ERROR) << "gzwrite failed: error code " << errnum << ", error msg: "
                   << (error_msg == nullptr ? "None" : error_msg);
      }
      gzclose_w(compressed_output);
      return false;
    }
    bytes_written_per_read += result;
  } while (bytes_written_per_read < bytes);
  return true;
}

bool CrashCollector::CloseCompressedFileAndUpdateStats(
    gzFile compressed_output,
    base::ScopedFD fd_dup,
    const base::FilePath& filename) {
  int result = gzclose_w(compressed_output);
  if (result != Z_OK) {
    LOG(ERROR) << "gzclose_w failed with error code " << result;
    return false;
  }

  if (HANDLE_EINTR(fdatasync(fd_dup.get())) < 0) {
    PLOG(WARNING) << "CloseCompressedFileAndUpdateStats: Cannot sync "
                  << filename.value();
  }

  struct stat compressed_output_stats;
  if (fstat(fd_dup.get(), &compressed_output_stats) < 0) {
    PLOG(WARNING) << "Failed to fstat compressed file";
    // Make sure st_size is set so we don't add junk to bytes_written.
    compressed_output_stats.st_size = 0;
  }

  if (crash_sending_mode_ == CrashSendingMode::kCrashLoop) {
    if (InMemoryFileExists(filename)) {
      LOG(ERROR)
          << "Duplicate file names not allowed in crash loop sending mode: "
          << filename.value();
      return false;
    }
    in_memory_files_.emplace_back(filename.BaseName().value(),
                                  std::move(fd_dup));
  }
  bytes_written_ += compressed_output_stats.st_size;
  return true;
}

bool CrashCollector::CopyFdToNewCompressedFile(
    base::ScopedFD source_fd, const base::FilePath& target_path) {
  static constexpr size_t kBufferSize = 32768;
  std::vector<char> buffer(kBufferSize);
  base::File source = base::File(std::move(source_fd));
  base::ScopedFD fd_dup;
  gzFile compressed_output;

  fd_dup = OpenNewCompressedFileForWriting(target_path, &compressed_output);
  if (!fd_dup.is_valid()) {
    return false;
  }

  ssize_t bytes_read;

  do {
    auto count = source.ReadAtCurrentPos(base::as_writable_byte_span(buffer));
    if (!count.has_value()) {
      gzclose_w(compressed_output);
      return false;
    }
    bytes_read = *count;
    if (!WriteCompressedFile(compressed_output, buffer.data(), bytes_read)) {
      return false;
    }
  } while (bytes_read > 0);

  return CloseCompressedFileAndUpdateStats(compressed_output, std::move(fd_dup),
                                           target_path);
}

bool CrashCollector::WriteNewCompressedFile(const FilePath& filename,
                                            const char* data,
                                            size_t size) {
  base::ScopedFD fd_dup;
  gzFile compressed_output;

  fd_dup = OpenNewCompressedFileForWriting(filename, &compressed_output);
  if (!fd_dup.is_valid()) {
    return false;
  }

  if (!WriteCompressedFile(compressed_output, data, size)) {
    return false;
  }

  return CloseCompressedFileAndUpdateStats(compressed_output, std::move(fd_dup),
                                           filename);
}

bool CrashCollector::RemoveNewFile(const base::FilePath& file_name) {
  switch (crash_sending_mode_) {
    case CrashSendingMode::kNormal: {
      if (!base::PathExists(file_name)) {
        return false;
      }
      std::optional<int64_t> file_size = base::GetFileSize(file_name);
      if (file_size.has_value()) {
        bytes_written_ -= file_size.value();
      }
      return base::DeleteFile(file_name);
    }
    case CrashSendingMode::kCrashLoop: {
      auto it =
          std::ranges::find(in_memory_files_, file_name.BaseName().value(),
                            [](const auto& elem) { return std::get<0>(elem); });
      if (it == in_memory_files_.end()) {
        return false;
      }
      struct stat file_stat;
      if (fstat(std::get<1>(*it).get(), &file_stat) == 0) {
        bytes_written_ -= file_stat.st_size;
      }
      // Resources for memfd_create files are automatically released once
      // the last file descriptor is closed, and this will close what should
      // be the last file descriptor, so we are effectively deleting the
      // file by erasing the vector entry.
      in_memory_files_.erase(it);
      return true;
    }
    default:
      NOTREACHED();
  }
}

std::string CrashCollector::Sanitize(const std::string& name) {
  // Make sure the sanitized name does not include any periods.
  // The logic in crash_sender relies on this.
  std::string result = name;
  for (size_t i = 0; i < name.size(); ++i) {
    if (!isalnum(result[i]) && result[i] != '_') {
      result[i] = '_';
    }
  }
  return result;
}

void CrashCollector::StripSensitiveData(std::string* contents) const {
  redaction::RedactionTool redactor(
      nullptr,
      std::make_unique<redaction::LibMetricsMetricsRecorder>(metrics_lib_));
  *contents = redactor.Redact(*contents);
}

std::string CrashCollector::FormatDumpBasename(const std::string& exec_name,
                                               time_t timestamp,
                                               pid_t pid) {
  struct tm tm;
  gmtime_r(&timestamp, &tm);
  std::string sanitized_exec_name = Sanitize(exec_name);
  // Add a random 5-digit number to reduce the chance of filename collisions.
  int rand = base::RandGenerator(100'000);
  return StringPrintf("%s.%04d%02d%02d.%02d%02d%02d.%05d.%d",
                      sanitized_exec_name.c_str(), tm.tm_year + 1900,
                      tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min,
                      tm.tm_sec, rand, pid);
}

FilePath CrashCollector::GetCrashPath(const FilePath& crash_directory,
                                      const std::string& basename,
                                      const std::string& extension) {
  return crash_directory.Append(
      StringPrintf("%s.%s", basename.c_str(), extension.c_str()));
}

bool CrashCollector::GetUserCrashDirectoriesOld(
    std::vector<FilePath>* directories, bool use_daemon_store) {
  SetUpDBus();
  if (use_daemon_store) {
    return util::GetDaemonStoreCrashDirectories(session_manager_proxy_.get(),
                                                directories);
  } else {
    return util::GetUserCrashDirectories(session_manager_proxy_.get(),
                                         directories);
  }
}

FilePath CrashCollector::GetUserCrashDirectoryOld(bool use_daemon_store) {
  FilePath user_directory = FilePath(paths::kFallbackUserCrashDirectory);
  // When testing, store crashes in the fallback crash directory; otherwise, the
  // test framework can't get to them after logging the user out. We don't so
  // this when using the daemon-store crash directory because crash_reporter
  // won't be able to write to the fallback directory.
  if ((util::IsTestImage() || ShouldHandleChromeCrashes()) &&
      !use_daemon_store) {
    return user_directory;
  }
  // In this multiprofile world, there is no one-specific user dir anymore.
  // Ask the session manager for the active ones, then just run with the
  // first result we get back.
  std::vector<FilePath> directories;
  if (!GetUserCrashDirectoriesOld(&directories, use_daemon_store) ||
      directories.empty()) {
    LOG(ERROR) << "Could not get user crash directories, using default.";
    return user_directory;
  }

  user_directory = directories[0];
  return user_directory;
}

std::optional<FilePath> CrashCollector::GetUserCrashDirectoryNew() {
  if (util::IsTestImage() || ShouldHandleChromeCrashes()) {
    // When testing, store crashes in the fallback crash directory
    // (/var/spool/crash or /home/chronos/crash); otherwise,
    // the test framework can't get to them after logging the user out.
    // ...unless we are in kAlwaysUseDaemonStore mode, in which case crash
    // reporter really truly can't use the fallback. Since crash reporter can't
    // use the fallback, it must try to use the daemon store.
    if (crash_directory_selection_method_ != kAlwaysUseDaemonStore) {
      return std::nullopt;
    }
  }
  // In this multiprofile world, there is no one-specific user dir anymore.
  // Ask the session manager for the active ones, then just run with the
  // first result we get back.
  std::vector<FilePath> directories;
  SetUpDBus();
  if (!util::GetDaemonStoreCrashDirectories(session_manager_proxy_.get(),
                                            &directories) ||
      directories.empty()) {
    LOG(ERROR) << "Could not get user crash directories";
    return std::nullopt;
  }

  return directories[0];
}

bool CrashCollector::UseDaemonStore() {
  if (force_daemon_store_.has_value()) {
    LOG(WARNING) << "force_daemon_store_ is " << force_daemon_store_.value()
                 << ". Returning that.";
    return force_daemon_store_.value();
  }

  if (early_) {
    // When early in boot, daemon-store isn't available, so don't try it.
    return false;
  }
  return true;
}

base::expected<base::FilePath, CrashCollectionStatus>
CrashCollector::GetCrashDirectoryInfoOld(uid_t process_euid,
                                         uid_t default_user_id,
                                         mode_t* mode,
                                         uid_t* directory_owner,
                                         gid_t* directory_group) {
  // User crashes should go into the cryptohome, since they may contain PII.
  // For system crashes, and crashes in the VM, there may not be a cryptohome
  // mounted, so we use the system crash path.
#if !USE_KVM_GUEST
  if (process_euid == default_user_id ||
      crash_directory_selection_method_ == kAlwaysUseUserCrashDirectory ||
      crash_directory_selection_method_ == kAlwaysUseDaemonStore) {
    if (crash_directory_selection_method_ == kAlwaysUseDaemonStore) {
      *mode = constants::kDaemonStoreCrashPathMode;
      if (!brillo::userdb::GetGroupInfo(constants::kCrashName,
                                        directory_owner)) {
        PLOG(ERROR) << "Couldn't look up user " << constants::kCrashName;
        return base::unexpected(
            CrashCollectionStatus::kFailedCrashNameGroupInfoForOld);
      }
    } else {
      *mode = kUserCrashPathMode;
      *directory_owner = default_user_id;
    }
    if (!brillo::userdb::GetGroupInfo(constants::kCrashUserGroupName,
                                      directory_group)) {
      PLOG(ERROR) << "Couldn't look up group "
                  << constants::kCrashUserGroupName;
      return base::unexpected(
          CrashCollectionStatus::kFailedCrashUserGroupNameGroupInfoForOld);
    }
    std::optional<base::FilePath> maybe_path = GetUserCrashDirectoryOld(
        crash_directory_selection_method_ == kAlwaysUseDaemonStore);
    if (!maybe_path) {
      return base::unexpected(
          CrashCollectionStatus::kFailedGetUserCrashDirectoryOld);
    }
    return *maybe_path;
  }
#endif  // !USE_KVM_GUEST
  *mode = kSystemCrashDirectoryMode;
  *directory_owner = constants::kRootUid;
  if (!brillo::userdb::GetGroupInfo(constants::kCrashGroupName,
                                    directory_group)) {
#if USE_KVM_GUEST
    PLOG(WARNING) << "Couldn't look up group " << constants::kCrashGroupName
                  << "; falling back to root";
    *directory_group = kRootGroup;
#else
    PLOG(ERROR) << "Couldn't look up group " << constants::kCrashGroupName;
    return base::unexpected(
        CrashCollectionStatus::kFailedCrashGroupNameGroupInfoForOld);
#endif  // USE_KVM_GUEST
  }
  return system_crash_path_;
}

base::expected<base::FilePath, CrashCollectionStatus>
CrashCollector::GetCrashDirectoryInfoNew(uid_t process_euid,
                                         uid_t default_user_id,
                                         bool* can_create_or_fix,
                                         mode_t* mode,
                                         uid_t* directory_owner,
                                         gid_t* directory_group) {
  // Crashes that happen while a user is logged-in should go into the
  // cryptohome, since they may contain PII.
  // For crashes that occur when no one is logged in, or test device
  // crashes:
  // * For user crashes, we use /home/chronos/crash, as the cryptohome is
  //   unavailable and we don't have access to /var/spool/crash.
  // * For system crashes, we use the system crash path.
  // For crashes that occur during integration tests of the crash reporter
  // system itself, we use regular (non-test-device) behavior.
  *can_create_or_fix = false;
  *mode = kSystemCrashDirectoryMode;
  *directory_owner = constants::kRootUid;
  *directory_group = 0;

#if USE_KVM_GUEST
  // In the VM, there is no cryptohome or /home/chronos, so we'll fall back to
  // the system crash directory after the #if.
#else
  if (crash_directory_selection_method_ != kAlwaysUseSystemCrashDirectory) {
    *mode = constants::kDaemonStoreCrashPathMode;
    if (!brillo::userdb::GetGroupInfo(constants::kCrashName, directory_owner)) {
      PLOG(ERROR) << "Couldn't look up user " << constants::kCrashName;
      return base::unexpected(CrashCollectionStatus::kFailedCrashNameGroupInfo);
    }
    if (!brillo::userdb::GetGroupInfo(constants::kCrashUserGroupName,
                                      directory_group)) {
      PLOG(ERROR) << "Couldn't look up group "
                  << constants::kCrashUserGroupName;
      return base::unexpected(
          CrashCollectionStatus::kFailedCrashUserGroupNameGroupInfo);
    }
    std::optional<base::FilePath> maybe_path = GetUserCrashDirectoryNew();
    if (maybe_path) {
      // We *cannot* create or fix /run/daemon-store/crash/..., so don't try.
      // Only cryptohome's namespace mounter is capable of mounting it
      // correctly.
      *can_create_or_fix = false;
      return *maybe_path;
    }
  }

  if (crash_directory_selection_method_ == kAlwaysUseDaemonStore) {
    LOG(ERROR) << "Using daemon-store failed but daemon-store was required";
    return base::unexpected(
        CrashCollectionStatus::kNoUserCrashDirectoryWhenRequired);
  }

  // Otherwise, we can't use daemon store, so try the fallback directory if
  // appropriate.
  if (process_euid == default_user_id ||
      crash_directory_selection_method_ == kAlwaysUseUserCrashDirectory) {
    if (!brillo::userdb::GetGroupInfo(constants::kCrashUserGroupName,
                                      directory_group)) {
      PLOG(ERROR) << "Couldn't look up group "
                  << constants::kCrashUserGroupName;
      return base::unexpected(
          CrashCollectionStatus::kFailedCrashUserGroupNameGroupInfo);
    }
    *mode = kUserCrashPathMode;
    *directory_owner = default_user_id;
    // We could create /home/chronos/crash if needed
    *can_create_or_fix = true;

    // Fall back to /home/chronos/crash
    return paths::Get(paths::kFallbackUserCrashDirectory);
  }
#endif  // USE_KVM_GUEST
  // Otherwise, no one is logged in and crash_reporter is running as something
  // other than chronos, so fall back to the system directory.
  *mode = kSystemCrashDirectoryMode;
  *directory_owner = constants::kRootUid;
  // We could create /var/spool/crash if needed
  *can_create_or_fix = true;
  if (!brillo::userdb::GetGroupInfo(constants::kCrashGroupName,
                                    directory_group)) {
#if USE_KVM_GUEST
    PLOG(WARNING) << "Couldn't look up group " << constants::kCrashGroupName
                  << "; falling back to root";
    *directory_group = kRootGroup;
#else
    PLOG(ERROR) << "Couldn't look up group " << constants::kCrashGroupName;
    return base::unexpected(
        CrashCollectionStatus::kFailedCrashGroupNameGroupInfo);
#endif  // USE_KVM_GUEST
  }
  return system_crash_path_;
}

base::expected<base::FilePath, CrashCollectionStatus>
CrashCollector::GetCreatedCrashDirectory(base::FilePath& full_path,
                                         bool can_create_or_fix,
                                         mode_t directory_mode,
                                         mode_t directory_owner,
                                         mode_t directory_group,
                                         bool* out_of_capacity) {
  // Note: We "leak" dirfd to children so the /proc symlink below stays valid
  // in their own context.  We can't pass other /proc paths as they might not
  // be accessible in the children (when dropping privs), and we don't want to
  // pass the direct path in the filesystem as it'd be subject to TOCTOU.
  int dirfd;
  if (can_create_or_fix) {
    if (!CreateDirectoryWithSettings(full_path, directory_mode, directory_owner,
                                     directory_group, &dirfd)) {
      LOG(ERROR) << "CreateDirectory failed.";
      return base::unexpected(
          CrashCollectionStatus::kCreateCrashDirectoryFailed);
    }
  } else {
    if (!OpenCrashDirectory(full_path, directory_mode, directory_owner,
                            directory_group, &dirfd)) {
      LOG(ERROR) << "OpenCrashDirectory(" << full_path.value() << ") failed.";
      return base::unexpected(CrashCollectionStatus::kOpenCrashDirectoryFailed);
    }
  }

  // Have all the rest of the tools access the directory by file handle.  This
  // avoids any TOCTOU races in case the underlying dir is changed on us.
  const FilePath crash_dir_procfd =
      FilePath("/proc/self/fd").Append(std::to_string(dirfd));
  LOG(INFO) << "Accessing crash dir '" << (full_path).value()
            << "' via symlinked handle '" << crash_dir_procfd.value() << "'";

  if (!CheckHasCapacity(crash_dir_procfd, (full_path).value())) {
    // TODO(b/177552411): Remove the out_of_capacity output parameter and just
    // have callers check the return value of kOutOfCapacity.
    if (out_of_capacity) {
      *out_of_capacity = true;
    }
    return base::unexpected(CrashCollectionStatus::kOutOfCapacity);
  }
  return crash_dir_procfd;
}

CrashCollectionStatus CrashCollector::GetCreatedCrashDirectoryByEuid(
    uid_t euid, FilePath* crash_directory, bool* out_of_capacity) {
  if (out_of_capacity) {
    *out_of_capacity = false;
  }

  // In crash loop mode, we don't actually need a crash directory, so don't
  // bother creating one.
  if (crash_sending_mode_ == CrashSendingMode::kCrashLoop) {
    crash_directory->clear();
    return CrashCollectionStatus::kSuccess;
  }

  // For testing.
  if (forced_get_created_crash_directory_by_euid_status_) {
    if (out_of_capacity) {
      *out_of_capacity =
          forced_get_created_crash_directory_by_euid_status_->out_of_capacity;
    }
    return forced_get_created_crash_directory_by_euid_status_->status;
  }

  // Also for testing.
  if (!forced_crash_directory_.empty()) {
    *crash_directory = forced_crash_directory_;
    return CrashCollectionStatus::kSuccess;
  }

  uid_t default_user_id = constants::kRootUid;
#if !USE_KVM_GUEST
  if (!brillo::userdb::GetUserInfo(kDefaultUserName, &default_user_id,
                                   nullptr)) {
    LOG(ERROR) << "Could not find default user info";
    return CrashCollectionStatus::kGetDefaultUserInfoFailed;
  }
#endif  // !USE_KVM_GUEST

  mode_t directory_mode;
  uid_t directory_owner;
  gid_t directory_group;
  base::expected<base::FilePath, CrashCollectionStatus> maybe_path;
  bool can_create_or_fix = true;
  // Roll a die to decide whether to attempt using daemon-store. Even if this
  // comes up as true, we might not use daemon-store (for example if the user is
  // logged out, or we otherwise fail to get the daemon-store directory)
  // TODO(b/186659673): Validate daemon-store usage and always use it.
  if (UseDaemonStore()) {
    AddCrashMetaUploadData(kDaemonStoreKey, "true");
    maybe_path = GetCrashDirectoryInfoNew(euid, default_user_id,
                                          &can_create_or_fix, &directory_mode,
                                          &directory_owner, &directory_group);
  } else {
    AddCrashMetaUploadData(kDaemonStoreKey, "false");
    maybe_path =
        GetCrashDirectoryInfoOld(euid, default_user_id, &directory_mode,
                                 &directory_owner, &directory_group);
  }
  if (!maybe_path.has_value()) {
    return maybe_path.error();
  }
  base::expected<base::FilePath, CrashCollectionStatus> maybe_dir;

  maybe_dir = GetCreatedCrashDirectory(*maybe_path, can_create_or_fix,
                                       directory_mode, directory_owner,
                                       directory_group, out_of_capacity);

  if (!maybe_dir.has_value()) {
    return maybe_dir.error();
  }
  *crash_directory = *maybe_dir;
  return CrashCollectionStatus::kSuccess;
}

// static
FilePath CrashCollector::GetProcessPath(pid_t pid) {
  return paths::Get(StringPrintf("/proc/%d", pid));
}

void CrashCollector::set_current_uptime_for_test(base::TimeDelta uptime) {
  override_uptime_for_testing_ = std::make_unique<base::TimeDelta>(uptime);
}

bool CrashCollector::GetUptime(base::TimeDelta* uptime) {
  if (override_uptime_for_testing_) {
    *uptime = *override_uptime_for_testing_;
    return true;
  }
  timespec boot_time;
  if (clock_gettime(CLOCK_BOOTTIME, &boot_time) != 0) {
    PLOG(ERROR) << "Failed to get boot time.";
    return false;
  }

  *uptime =
      base::Seconds(boot_time.tv_sec) + base::Nanoseconds(boot_time.tv_nsec);
  return true;
}

// static
bool CrashCollector::GetUptimeAtProcessStart(pid_t pid,
                                             base::TimeDelta* uptime) {
  std::string stat;
  if (!base::ReadFileToString(GetProcessPath(pid).Append("stat"), &stat)) {
    PLOG(ERROR) << "Failed to read process status.";
    return false;
  }

  uint64_t ticks;
  if (!ParseProcessTicksFromStat(stat, &ticks)) {
    LOG(ERROR) << "Failed to parse process status: " << stat;
    return false;
  }

  *uptime = base::Seconds(static_cast<double>(ticks) / sysconf(_SC_CLK_TCK));

  return true;
}

bool CrashCollector::GetExecutableBaseNameAndDirectoryFromPid(
    pid_t pid, std::string* base_name, base::FilePath* exec_directory) {
  if (VmSupport* vm_support = VmSupport::Get()) {
    std::optional<base::FilePath> resolved =
        vm_support->ResolveExecutablePath(pid);
    if (resolved.has_value()) {
      *exec_directory = resolved->DirName();
      *base_name = resolved->BaseName().value();
      const base::FilePath cros_containers_bin =
          paths::Get("/opt/google/cros-containers/bin");
      if (cros_containers_bin.IsParent(*resolved) &&
          base::EndsWith(*base_name, ".elf", base::CompareCase::SENSITIVE)) {
        base_name->resize(base_name->size() - 4);
      }
      return true;
    }
  }
  FilePath target;
  FilePath process_path = GetProcessPath(pid);
  FilePath exe_path = process_path.Append("exe");
  if (!base::ReadSymbolicLink(exe_path, &target)) {
    LOG(INFO) << "ReadSymbolicLink failed - Path " << process_path.value()
              << " DirectoryExists: " << base::DirectoryExists(process_path);
    // Try to further diagnose exe readlink failure cause.
    struct stat buf;
    int stat_result = stat(exe_path.value().c_str(), &buf);
    int saved_errno = errno;
    if (stat_result < 0) {
      LOG(INFO) << "stat " << exe_path.value() << " failed: " << stat_result
                << " " << saved_errno;
    } else {
      LOG(INFO) << "stat " << exe_path.value()
                << " succeeded: st_mode=" << buf.st_mode;
    }
    return false;
  }
  *base_name = target.BaseName().value();
  *exec_directory = target.DirName();
  return true;
}

// Return true if the given crash directory has not already reached
// maximum capacity.
bool CrashCollector::CheckHasCapacity(const FilePath& crash_directory,
                                      const std::string& display_path) {
  DIR* dir = opendir(crash_directory.value().c_str());
  if (!dir) {
    PLOG(ERROR) << "Unable to open directory to check capacity: "
                << crash_directory.value();
    return false;
  }
  struct dirent* ent;
  bool full = false;
  std::set<std::string> basenames;
  // readdir_r is deprecated from glibc and we need to use readdir instead.
  // readdir is safe for glibc because it guarantees readdir is thread safe,
  // and atm we aren't supporting other C libraries
  while ((ent = readdir(dir))) {
    // Only count crash reports.  Ignore all other supplemental files.
    // We define "crash reports" as .meta, .dmp, .js_stack, or .core files.
    // This does mean that we ignore random files that might accumulate but
    // didn't come from us, but not a lot we can do about that.  Our crash
    // sender process should clean up unknown files independently.
    const base::FilePath filename(ent->d_name);
    const std::string ext = filename.FinalExtension();
    if (ext != ".core" && ext != constants::kMinidumpExtensionWithDot &&
        ext != ".meta" && ext != constants::kJavaScriptStackExtensionWithDot) {
      continue;
    }

    // Track the basenames as our unique identifiers.  When the core/dmp files
    // are part of a single report, this will count them as one report.
    const std::string basename = filename.RemoveFinalExtension().value();
    basenames.insert(basename);

    if (basenames.size() >= static_cast<size_t>(kMaxCrashDirectorySize)) {
      LOG(WARNING) << "Crash directory " << display_path
                   << " already full with " << kMaxCrashDirectorySize
                   << " pending reports";
      full = true;

      if (util::IsTestImage()) {
        // Drop a file indicating to developers that the directory is now full,
        // so crashes were lost.
        // base::TouchFile sounds like what we want, but it fails if the file
        // does not already exist.
        if (!base::WriteFile(
                crash_directory.Append(paths::kAlreadyFullFileName), "")) {
          PLOG(WARNING) << "Failed to update informational directory-full file "
                        << paths::kAlreadyFullFileName;
        }
      }
      break;
    }
  }
  closedir(dir);
  return !full;
}

bool CrashCollector::CheckHasCapacity(const FilePath& crash_directory) {
  return CheckHasCapacity(crash_directory, crash_directory.value());
}

CrashCollectionStatus CrashCollector::GetLogContents(
    const FilePath& config_path,
    const std::string& exec_name,
    const FilePath& output_file) {
  return GetMultipleLogContents(config_path, {exec_name}, output_file);
}

CrashCollectionStatus CrashCollector::GetMultipleLogContents(
    const FilePath& config_path,
    const std::vector<std::string>& exec_names,
    const FilePath& output_file) {
  brillo::KeyValueStore store;
  if (!store.Load(config_path)) {
    LOG(WARNING) << "Unable to read log configuration file "
                 << config_path.value();
    return CrashCollectionStatus::kFailedReadingLogConfigFile;
  }

  CrashCollectionStatus last_error =
      CrashCollectionStatus::kNoExecSpecifiedForGetMultipleLogContents;
  std::string collated_log_contents;
  for (auto exec_name : exec_names) {
    std::string command;
    if (!store.GetString(exec_name, &command)) {
      LOG(WARNING) << "exec name '" << exec_name << "' not found in log file";
      if (last_error ==
          CrashCollectionStatus::kNoExecSpecifiedForGetMultipleLogContents) {
        // This is a "normal" error, so keep other "real" errors (below) if they
        // occurred on a previous loop.
        last_error = CrashCollectionStatus::kExecNotConfiguredForLog;
      }
      continue;
    }

    FilePath raw_output_file;
    if (!base::CreateTemporaryFile(&raw_output_file)) {
      PLOG(WARNING) << "Failed to create temporary file for raw log output.";
      last_error = CrashCollectionStatus::kFailureCreatingLogCollectionTmpFile;
      continue;
    }

    brillo::ProcessImpl diag_process;
    diag_process.AddArg(kShellPath);
    diag_process.AddStringOption("-c", command);
    diag_process.RedirectOutput(raw_output_file);

    const int result = diag_process.Run();

    std::string log_contents;
    const bool fully_read = base::ReadFileToStringWithMaxSize(
        raw_output_file, &log_contents, max_log_size_);
    base::DeleteFile(raw_output_file);

    if (!fully_read) {
      if (log_contents.empty()) {
        LOG(WARNING) << "Failed to read raw log contents.";
        last_error = CrashCollectionStatus::kFailureReadingLogCollectionTmpFile;
        continue;
      }
      // If ReadFileToStringWithMaxSize returned false and log_contents is
      // non-empty, this means the log is larger than max_log_size_.
      LOG(WARNING) << "Log is larger than " << max_log_size_
                   << " bytes. Truncating.";
      log_contents.append("\n<TRUNCATED>\n");
    }

    // If the registered command failed, we include any (partial) output it
    // might have produced to improve crash reports.  But make a note of the
    // failure.
    if (result != 0) {
      const std::string warning = StringPrintf(
          "\nLog command \"%s\" exited with %i\n", command.c_str(), result);
      log_contents.append(warning);
      LOG(WARNING) << warning;
    }

    collated_log_contents.append(log_contents);
  }

  if (collated_log_contents.empty()) {
    return last_error;
  }

  return WriteLogContents(collated_log_contents, output_file);
}

CrashCollectionStatus CrashCollector::WriteLogContents(
    std::string& log_contents, const base::FilePath& output_file) {
  // Don't accidentally leak sensitive data.
  StripSensitiveData(&log_contents);

  if (output_file.FinalExtension() == ".gz") {
    if (!WriteNewCompressedFile(output_file, log_contents.data(),
                                log_contents.size())) {
      LOG(WARNING) << "Error writing compressed sanitized log to "
                   << output_file.value();
      return CrashCollectionStatus::kFailureWritingCompressedLogContents;
    }
  } else {
    if (WriteNewFile(output_file, log_contents) !=
        static_cast<int>(log_contents.length())) {
      PLOG(WARNING) << "Error writing sanitized log to " << output_file.value();
      return CrashCollectionStatus::kFailureWritingLogContents;
    }
  }

  return CrashCollectionStatus::kSuccess;
}

bool CrashCollector::GetProcessTree(pid_t pid,
                                    const base::FilePath& output_file) {
  std::ostringstream stream;

  // Grab a limited number of parent process details.
  for (size_t depth = 0; depth < kMaxParentProcessLogs; ++depth) {
    std::string contents;

    stream << "### Process " << pid << std::endl;

    const FilePath proc_path = GetProcessPath(pid);
    const FilePath status_path = proc_path.Append("status");

    // Read the command line and append it to the log.
    if (!base::ReadFileToString(proc_path.Append("cmdline"), &contents)) {
      break;
    }
    base::ReplaceChars(contents, std::string(1, '\0'), " ", &contents);
    stream << "cmdline: " << contents << std::endl;

    // Read the status file and append it to the log.
    if (!base::ReadFileToString(proc_path.Append("status"), &contents)) {
      break;
    }
    stream << contents;

    // Include values of interest from the environment.
    if (!base::ReadFileToString(proc_path.Append("environ"), &contents)) {
      break;
    }
    ExtractEnvironmentVars(contents, &stream);
    stream << std::endl;

    // Pull out the parent pid from the status file.  The line will look like:
    // PPid:\t1234
    base::StringPairs pairs;
    if (!base::SplitStringIntoKeyValuePairs(contents, ':', '\n', &pairs)) {
      break;
    }
    pid = 0;
    for (const auto& key_value : pairs) {
      if (key_value.first == "PPid") {
        std::string value;
        int ppid;

        // Parse the parent pid.  Set it only if it's valid.
        base::TrimWhitespaceASCII(key_value.second, base::TRIM_ALL, &value);
        if (base::StringToInt(value, &ppid)) {
          pid = ppid;
        }
        break;
      }
    }
    // If we couldn't find the parent pid, break out.
    if (pid == 0) {
      break;
    }
  }

  // Always do this after log collection is "finished" so we don't accidentally
  // leak data.
  std::string log = stream.str();
  StripSensitiveData(&log);

  if (WriteNewFile(output_file, log) != static_cast<int>(log.size())) {
    PLOG(WARNING) << "Error writing sanitized PStree to "
                  << output_file.value();
    return false;
  }

  return true;
}

void CrashCollector::AddCrashMetaData(const std::string& key,
                                      const std::string& value) {
  if (key.empty()) {
    LOG(ERROR) << "Cannot use empty key";
    return;
  }

  std::string sanitized_key;
  for (char c : key) {
    if (!(base::IsAsciiAlpha(c) || base::IsAsciiDigit(c) || c == '_' ||
          c == '-' || c == '.')) {
      // Replace invalid characters with '_'
      c = '_';
    }
    sanitized_key.push_back(c);
  }

  std::string sanitized_value;
  for (char c : value) {
    if (c == '\n') {
      // append a literal '\n' to indicate to users that there was a newline
      // here, but do not use an actual newline, since brillo's KeyValueStore
      // parser cannot handle unescaped newlines, and downstream systems might
      // also have trouble with them.
      sanitized_value.append("\\n");
    } else {
      sanitized_value.push_back(c);
    }
  }
  extra_metadata_.append(
      StringPrintf("%s=%s\n", sanitized_key.c_str(), sanitized_value.c_str()));
}

void CrashCollector::AddCrashMetaUploadFile(const std::string& key,
                                            const std::string& path) {
  if (!path.empty()) {
    if (path.find('/') != std::string::npos) {
      LOG(ERROR) << "Upload files must be basenames only: " << path;
      return;
    }
    AddCrashMetaData(constants::kUploadFilePrefix + key, path);
  }
}

void CrashCollector::AddCrashMetaUploadData(const std::string& key,
                                            const std::string& value) {
  if (value.empty()) {
    return;
  }
  if (key == "weight") {
    LOG(ERROR) << "Tried adding a crash weight of " << value
               << " in AddCrashMetaUploadData(). Weights must be added with "
                  "AddCrashMetaWeight()";
    metrics_lib_->data->SendEnumToUMA(kAddWeightResultHistogram,
                                      AddWeightResult::kAddedInWrongMethod);
    return;
  }

  AddCrashMetaData(constants::kUploadVarPrefix + key, value);
}

void CrashCollector::AddCrashMetaUploadText(const std::string& key,
                                            const std::string& path) {
  if (!path.empty()) {
    if (path.find('/') != std::string::npos) {
      LOG(ERROR) << "Upload files must be basenames only: " << path;
      return;
    }
    AddCrashMetaData(constants::kUploadTextPrefix + key, path);
  }
}

void CrashCollector::AddCrashMetaWeight(int weight) {
  if (weight_ != 1) {
    LOG(ERROR) << "Tried adding crash weight twice. Tried changing weight from "
               << weight_ << " to " << weight;
    metrics_lib_->data->SendEnumToUMA(kAddWeightResultHistogram,
                                      AddWeightResult::kAddedTwice);
    return;
  }
  if (weight < 1) {
    LOG(ERROR) << "Tried adding an invalid crash weight: " << weight;
    metrics_lib_->data->SendEnumToUMA(kAddWeightResultHistogram,
                                      AddWeightResult::kBadValue);
    return;
  }
  metrics_lib_->data->SendEnumToUMA(kAddWeightResultHistogram,
                                    AddWeightResult::kGoodValue);
  weight_ = weight;
  AddCrashMetaData(constants::kUploadVarPrefix + std::string("weight"),
                   base::NumberToString(weight_));
}

void CrashCollector::AddDetailedHardwareData() {
  // Don't send if we're not supposed to.
  if (!send_detailed_hw_) {
    return;
  }

  LOG(INFO) << "Adding Manufacturer/Model info.";
  for (const auto& [key, value] : detailed_hardware_data::DmiModelInfo()) {
    // For these three we really care about the distinction between not having
    // read it and having read it but the file being empty -- some OEMs
    // put/leave "useless" values (like empty strings or "To be filled by
    // O.E.M.") in there, but even those can provide some signal. Use
    // AddCrashMetaData so present-but-empty values aren't filtered out.
    AddCrashMetaData(constants::kUploadVarPrefix + key, value);
  }

  // Make sure the device_policy_ we're about to pass has been loaded.
  if (!LoadDevicePolicy()) {
    LOG(WARNING) << "Not adding detailed hardware info without loading policy.";
    return;
  }

  if (detailed_hardware_data::FlexComponentInfoAllowedByPolicy(
          *device_policy_)) {
    LOG(INFO) << "Adding hardware component info.";
    for (const auto& [key, value] :
         detailed_hardware_data::FlexComponentInfo()) {
      AddCrashMetaUploadData(key, value);
    }
  }
}

std::string CrashCollector::GetLsbReleaseValue(const std::string& key) const {
  std::vector<base::FilePath> directories = {lsb_release_.DirName()};
  if (use_saved_lsb_) {
    directories.insert(directories.begin(), crash_reporter_state_path_);
  }
#if USE_KVM_GUEST
  directories.push_back(paths::Get("/opt/google/cros-containers/etc"));
#endif  // USE_KVM_GUEST

  std::string value;
  if (util::GetCachedKeyValue(lsb_release_.BaseName(), key, directories,
                              &value)) {
    return value;
  }
  return kUnknownValue;
}

std::string CrashCollector::GetOsVersion() const {
  return GetLsbReleaseValue(kLsbOsVersionKey);
}

std::string CrashCollector::GetOsMilestone() const {
  return GetLsbReleaseValue(kLsbOsMilestoneKey);
}

std::string CrashCollector::GetOsDescription() const {
  return GetLsbReleaseValue(kLsbOsDescriptionKey);
}

std::string CrashCollector::GetChannel() const {
  // gives a string with "-channel" suffix, e.g. "testimage-channel",
  // "stable-channel", "beta-channel", "dev-channel", "canary-channel".
  std::string channel = GetLsbReleaseValue(kLsbChannelKey);

  // strip the "-channel" suffix.
  channel = channel.substr(0, channel.find("-"));

  if (channel == "testimage") {
    return "test";
  }

  return channel;
}

std::string CrashCollector::GetProductVersion() const {
  return GetOsVersion();
}

std::string CrashCollector::GetKernelName() const {
  struct utsname buf;
  if (!test_kernel_name_.empty()) {
    return test_kernel_name_;
  }

  if (uname(&buf)) {
    return kUnknownValue;
  }

  return buf.sysname;
}

std::string CrashCollector::GetKernelVersionFromUname() const {
  struct utsname buf;
  if (!test_kernel_version_.empty()) {
    return test_kernel_version_;
  }

  if (uname(&buf)) {
    return kUnknownValue;
  }

  // 3.8.11 #1 SMP Wed Aug 22 02:18:30 PDT 2018
  return StringPrintf("%s %s", buf.release, buf.version);
}

namespace {

// Reads the saved kernel version from file at `path`. Returns an empty string
// if the read failed or the file does not contain a valid kernel version.
std::string ReadSavedKernelVersionFromFile(const base::FilePath& path) {
  std::string version;
  if (!base::ReadFileToString(path, &version)) {
    LOG(WARNING) << "Failed to read saved kernel version at " << path;
    return "";
  }
  if (version.find('\n') != std::string::npos) {
    LOG(ERROR) << "Kernel version should not contain a newline char";
    return "";
  }
  return version;
}

}  // namespace

std::string CrashCollector::GetKernelVersion() const {
  if (use_saved_lsb_) {
    std::string version = ReadSavedKernelVersionFromFile(
        crash_reporter_state_path_.Append(paths::kKernelVersion));
    if (version != "") {
      return version;
    }
    // Otherwise, fallback to uname.
  }

  return GetKernelVersionFromUname();
}

bool CrashCollector::LoadDevicePolicy() {
  DCHECK(device_policy_);
  if (!device_policy_loaded_) {
    if (device_policy_->LoadPolicy(/*delete_invalid_files=*/false)) {
      device_policy_loaded_ = true;
    } else {
      LOG(ERROR) << "Failed to load device policy";
    }
  }
  return device_policy_loaded_;
}

std::optional<bool> CrashCollector::IsEnterpriseEnrolled() {
  if (!LoadDevicePolicy()) {
    return std::nullopt;
  }
  return device_policy_->IsEnterpriseEnrolled();
}

// Callback for CallMethodWithErrorResponse(). Discards the response pointers
// and just calls |callback|.
static void IgnoreResponseOrErrorPointer(base::OnceCallback<void()> callback,
                                         dbus::Response*,
                                         dbus::ErrorResponse*) {
  // We set the timeout to 0, so of course we time out before we get a response.
  // For 99% of the errors, the ErrorResponse is just "NoReply". Don't spam the
  // error log with that information, just discard the error response.
  std::move(callback).Run();
}

bool CrashCollector::GetLogAndAddCrashMetaUploadFile(
    const base::FilePath& meta_path,
    const std::string& exec_name,
    const std::string& key) {
  std::string dump_basename =
      meta_path.RemoveFinalExtension().BaseName().value();
  FilePath log_path = meta_path.DirName().Append(
      StringPrintf("%s.%s", dump_basename.c_str(), key.c_str()));
  if (!IsSuccessCode(GetLogContents(log_config_path_, exec_name, log_path))) {
    LOG(ERROR) << "Failed to read log for " << exec_name;
    return false;
  }
  AddCrashMetaUploadFile(key, log_path.BaseName().value());
  return true;
}

CrashCollector::ComputedCrashSeverity CrashCollector::ComputeSeverity(
    const std::string& exec_name) {
  return CrashCollector::ComputedCrashSeverity{
      .crash_severity = CrashSeverity::kUnspecified,
      .product_group = Product::kUnspecified,
  };
}

CrashCollectionStatus CrashCollector::FinishCrash(
    const FilePath& meta_path,
    const std::string& exec_name,
    const std::string& payload_name) {
  DCHECK(!is_finished_);

  // All files are relative to the metadata, so reject anything else.
  if (payload_name.find('/') != std::string::npos) {
    LOG(ERROR) << "Upload files must be basenames only: " << payload_name;
    return CrashCollectionStatus::kInvalidPayloadName;
  }

  const FilePath payload_path = meta_path.DirName().Append(payload_name);

  LOG(INFO) << "Finishing crash. Meta file: " << meta_path.value();

  if (!AddVariations(paths::kVariationsListFile, kVariationsKey,
                     kNumExperimentsKey)) {
    LOG(ERROR) << "Failed to add variations to report";
  }

  // Attach eventlog into uploaded log files.
  GetLogAndAddCrashMetaUploadFile(meta_path, kEventLogName, kEventLogName);

  const std::string product_version = GetProductVersion();
  std::string product_version_info =
      StringPrintf("ver=%s\n", product_version.c_str());

  const std::string milestone = GetOsMilestone();
  const std::string description = GetOsDescription();
  // TODO(b/270434087): Use timestamp of old lsb-release?
  base::Time os_timestamp = util::GetOsTimestamp();
  std::string os_timestamp_str;
  if (!os_timestamp.is_null()) {
    os_timestamp_str =
        StringPrintf("os_millis=%" PRId64 "\n",
                     (os_timestamp - base::Time::UnixEpoch()).InMilliseconds());
  }

  // Populate the channel (if not already populated--chrome will first attempt
  // to populate this).
  if (extra_metadata_.find("upload_var_channel") == std::string::npos) {
    AddCrashMetaUploadData(kChannelKey, GetChannel());
  }

  std::string lsb_release_info = StringPrintf(
      "upload_var_lsb-release=%s\n"
      "upload_var_cros_milestone=%s\n"
      "%s",
      description.c_str(), milestone.c_str(), os_timestamp_str.c_str());

  const std::string kernel_name = GetKernelName();
  const std::string kernel_version = GetKernelVersion();
  std::string kernel_info = StringPrintf(
      "upload_var_osName=%s\n"
      "upload_var_osVersion=%s\n",
      kernel_name.c_str(), kernel_version.c_str());

  std::string version_info =
      product_version_info + lsb_release_info + kernel_info;

  std::optional<bool> is_enterprise_enrolled = IsEnterpriseEnrolled();
  if (is_enterprise_enrolled.has_value()) {
    AddCrashMetaUploadData("is-enterprise-enrolled",
                           *is_enterprise_enrolled ? "true" : "false");
  }

  AddDetailedHardwareData();

  ComputedCrashSeverity computed_crash_severity;
  if (is_crash_collector_failure_) {
    // Label crash reporting failures with INFO severity and
    // kPlatform product group when reporting to crash server.
    computed_crash_severity = ComputedCrashSeverity{
        .crash_severity = CrashSeverity::kInfo,
        .product_group = Product::kPlatform,
    };
  } else {
    computed_crash_severity = ComputeSeverity(exec_name);
  }

  std::string crash_severity =
      CrashSeverityEnumToString(computed_crash_severity.crash_severity);
  std::string product_group =
      ProductEnumToString(computed_crash_severity.product_group);
  AddCrashMetaUploadData(constants::kClientComputedSeverityKey, crash_severity);
  AddCrashMetaUploadData("client_computed_product", product_group);

  std::string in_progress_test;
  if (base::ReadFileToString(paths::GetAt(paths::kSystemRunStateDirectory,
                                          paths::kInProgressTestName),
                             &in_progress_test)) {
    AddCrashMetaUploadData("in_progress_integration_test", in_progress_test);
  }

  AddCrashMetaUploadData("arc_status", kARCStatus);

  std::string exec_name_line;
  if (!exec_name.empty()) {
    exec_name_line = base::StrCat({"exec_name=", exec_name, "\n"});

    if (exec_name == "drivefs") {
      AnnotateDriveFsVersion();
    }
  }

  base::Time now = test_clock_ ? test_clock_->Now() : base::Time::Now();
  int64_t now_millis = (now - base::Time::UnixEpoch()).InMilliseconds();
  std::string meta_data =
      StringPrintf("%supload_var_reportTimeMillis=%" PRId64
                   "\n"
                   "%s"
                   "%s"
                   "payload=%s\n"
                   "done=1\n",
                   extra_metadata_.c_str(), now_millis, exec_name_line.c_str(),
                   version_info.c_str(), payload_name.c_str());
  CrashCollectionStatus result = CrashCollectionStatus::kSuccess;
  // We must use WriteNewFile instead of base::WriteFile as we
  // do not want to write with root access to a symlink that an attacker
  // might have created.
  if (WriteNewFile(meta_path, meta_data) < 0) {
    PLOG(ERROR) << "Unable to write meta " << meta_path.value();
    result = CrashCollectionStatus::kFailedMetaWrite;
  }

  // Record report created metric in UMA.
  metrics_lib_->data->SendCrosEventToUMA(kReportCountEnum);

  // Record computed severity and product in UMA.
  computed_crash_severity.product_group =
      ValidateProductGroupForHistogram(computed_crash_severity.product_group);
  const std::string histogram =
      CrashSeverityEnumToHistogram(computed_crash_severity.crash_severity);
  metrics_lib_->data->SendRepeatedEnumToUMA(
      histogram, computed_crash_severity.product_group, weight_);

  if (crash_sending_mode_ == CrashSendingMode::kCrashLoop) {
    SetUpDBus();

    // We'd like to call debugd_proxy_->UploadSingleCrash here; that seems like
    // the simplest method. However, calling debugd_proxy_->UploadSingleCrash
    // with a timeout of zero will spam the error log with messages about timing
    // out and not receiving a response. Going through
    // CallMethodWithErrorResponse avoids the error messages, but it does mean
    // we need a RunLoop.
    base::RunLoop run_loop;
    auto quit_closure = run_loop.QuitClosure();
    dbus::MethodCall method_call(debugd::kDebugdInterface,
                                 debugd::kUploadSingleCrash);
    dbus::MessageWriter writer(&method_call);

    // Append the file list.
    brillo::dbus_utils::WriteDBusArgs(
        &writer,
        /*in_files=*/in_memory_files_,
        /*consent_already_checked_by_crash_reporter=*/true);

    debugd_proxy_->GetObjectProxy()->CallMethodWithErrorResponse(
        &method_call, 0 /*timeout_ms*/,
        base::BindOnce(IgnoreResponseOrErrorPointer, quit_closure));
    run_loop.Run();
  }

  is_finished_ = true;
  return result;
}

std::string CrashCollector::CrashSeverityEnumToString(
    CrashSeverity crash_severity) const {
  switch (crash_severity) {
    case CrashSeverity::kUnspecified:
      return constants::kClientComputedCrashSeverityUnspecified;
    case CrashSeverity::kFatal:
      return constants::kClientComputedCrashSeverityFatal;
    case CrashSeverity::kError:
      return constants::kClientComputedCrashSeverityError;
    case CrashSeverity::kWarning:
      return constants::kClientComputedCrashSeverityWarning;
    case CrashSeverity::kInfo:
      return constants::kClientComputedCrashSeverityInfo;
    default:
      LOG(ERROR) << "Unexpected enum value for CrashSeverity: "
                 << static_cast<int>(crash_severity);
      return kUnknownCrashSeverityEnumString;
  }
}

std::string CrashCollector::ProductEnumToString(Product product) const {
  switch (product) {
    case Product::kUnspecified:
      return "Unspecified";
    case Product::kUi:
      return "Ui";
    case Product::kPlatform:
      return "Platform";
    case Product::kArc:
      return "Arc";
    default:
      LOG(ERROR) << "Unexpected enum value for Product: "
                 << static_cast<int>(product);
      return kUnknownProductEnumString;
  }
}

std::string CrashCollector::CrashSeverityEnumToHistogram(
    CrashSeverity crash_severity) const {
  switch (crash_severity) {
    case CrashSeverity::kUnspecified:
      return kStabilityUnspecifiedHistogram;
    case CrashSeverity::kFatal:
      return kStabilityFatalHistogram;
    case CrashSeverity::kError:
      return kStabilityErrorHistogram;
    case CrashSeverity::kWarning:
      return kStabilityWarningHistogram;
    case CrashSeverity::kInfo:
      return kStabilityInfoHistogram;
    default:
      LOG(ERROR)
          << "Unexpected severity enum value for ChromeOS.Stability histogram: "
          << static_cast<int>(crash_severity);
      return kStabilityUnknownEnumValueHistogram;
  }
}

CrashCollector::Product CrashCollector::ValidateProductGroupForHistogram(
    Product product) const {
  switch (product) {
    case Product::kUnspecified:
    case Product::kUi:
    case Product::kPlatform:
    case Product::kArc:
      return product;
    default:
      LOG(ERROR)
          << "Unexpected product enum value for ChromeOS.Stability histogram: "
          << static_cast<int>(product);
      return Product::kUnknownValue;
  }
}

bool CrashCollector::ShouldHandleChromeCrashes() {
  // If we're testing crash reporter itself, we don't want to allow an
  // override for chrome crashes.  And, let's be conservative and only
  // allow an override for developer images.
  if (!util::IsCrashTestInProgress() && util::IsDeveloperImage()) {
    // Check if there's an override to indicate we should indeed collect
    // chrome crashes.  This allows the crashes to still be tracked when
    // they occur in integration tests.  See "crosbug.com/17987".
    if (base::PathExists(FilePath(kCollectChromeFile))) {
      return true;
    }
  }
  // We default to ignoring chrome crashes.
  return false;
}

bool CrashCollector::InitializeSystemCrashDirectories(bool early) {
  if (!CreateDirectoryWithSettings(FilePath(paths::kSystemRunStateDirectory),
                                   kSystemRunStateDirectoryMode,
                                   constants::kRootUid, kRootGroup, nullptr)) {
    return false;
  }

  if (early) {
    if (!CreateDirectoryWithSettings(FilePath(paths::kSystemRunCrashDirectory),
                                     kSystemRunStateDirectoryMode,
                                     constants::kRootUid, kRootGroup,
                                     nullptr)) {
      return false;
    }
  } else {
    gid_t directory_group;
    if (!brillo::userdb::GetGroupInfo(constants::kCrashGroupName,
                                      &directory_group)) {
#if USE_KVM_GUEST
      PLOG(WARNING) << "Group " << constants::kCrashGroupName
                    << " doesn't exist; falling back to root";
      directory_group = kRootGroup;
#else
      PLOG(ERROR) << "Group " << constants::kCrashGroupName << " doesn't exist";
      return false;
#endif  // USE_KVM_GUEST
    }
    if (!CreateDirectoryWithSettings(
            FilePath(paths::kSystemCrashDirectory), kSystemCrashDirectoryMode,
            constants::kRootUid, directory_group, nullptr,
            /*files_mode=*/constants::kSystemCrashFilesMode)) {
      return false;
    }

    if (!CreateDirectoryWithSettings(
            FilePath(paths::kCrashReporterStateDirectory),
            kCrashReporterStateDirectoryMode, constants::kRootUid, kRootGroup,
            nullptr)) {
      return false;
    }

    // Don't abort on errors creating /run/crash_reporter/crashpad_ready; the
    // system will continue working without it (it will just struggle a bit).
    uid_t chronos_uid = -1;
    gid_t chronos_gid = -1;
    if (!brillo::userdb::GetUserInfo(kDefaultUserName, &chronos_uid,
                                     &chronos_gid)) {
      LOG(ERROR) << "User " << kDefaultUserName << " doesn't exist";
    } else if (!CreateDirectoryWithSettings(
                   FilePath(crash_reporter::kCrashpadReadyDirectory),
                   kSystemRunStateDirectoryMode, chronos_uid, chronos_gid,
                   nullptr)) {
      LOG(ERROR) << "Could not create "
                 << crash_reporter::kCrashpadReadyDirectory;
    }
  }

  return true;
}

bool CrashCollector::InitializeSystemMetricsDirectories() {
  uid_t metrics_user_id;
  gid_t metrics_group_id;

  if (!brillo::userdb::GetUserInfo(kMetricsUserName, &metrics_user_id,
                                   &metrics_group_id)) {
    PLOG(ERROR) << "Could not find user " << kMetricsUserName;
    return false;
  }

  if (!brillo::userdb::GetGroupInfo(kMetricsGroupName, &metrics_group_id)) {
    PLOG(ERROR) << "Could not find group " << kMetricsGroupName;
    return false;
  }

  FilePath metrics_flag_directory(paths::kSystemRunMetricsFlagDirectory);
  FilePath metrics_external_dir = metrics_flag_directory.DirName();
  FilePath metrics_dir = metrics_external_dir.DirName();

  // Ensure /run/metrics directory exists.
  if (!CreateDirectoryWithSettings(metrics_dir, kSystemRunMetricsFlagMode,
                                   metrics_user_id, metrics_group_id,
                                   nullptr)) {
    return false;
  }

  // Ensure metrics/external exists.
  if (!CreateDirectoryWithSettings(metrics_external_dir,
                                   kSystemRunMetricsFlagMode, metrics_user_id,
                                   metrics_group_id, nullptr)) {
    return false;
  }

  // Create final crash-reporter flag directory.
  if (!CreateDirectoryWithSettings(metrics_flag_directory,
                                   kSystemRunMetricsFlagMode, metrics_user_id,
                                   metrics_group_id, nullptr)) {
    return false;
  }

  return true;
}

// static
bool CrashCollector::ParseProcessTicksFromStat(std::string_view stat,
                                               uint64_t* ticks) {
  // Skip "pid" and "comm" fields. See format in proc(5).
  const auto pos = stat.find_last_of(')');
  if (pos == std::string_view::npos) {
    return false;
  }

  stat.remove_prefix(pos + 1);
  const auto fields = base::SplitStringPiece(stat, " ", base::TRIM_WHITESPACE,
                                             base::SPLIT_WANT_NONEMPTY);

  constexpr size_t kStartTimePos = 19;
  return fields.size() > kStartTimePos &&
         base::StringToUint64(fields[kStartTimePos], ticks);
}

bool CrashCollector::AddVariations(std::string_view file,
                                   std::string_view variation_key,
                                   std::string_view num_experiment_key) {
  std::vector<FilePath> directories;
  if (extra_metadata_.find(variation_key) != std::string::npos) {
    // Don't add variations a second time if something (e.g. chrome) already
    // did.
    return true;
  }

  FilePath home_directory;
  // In this multiprofile world, there is no one-specific user dir anymore.
  // Ask the session manager for the active ones, then just run with the
  // first result we get back.
  if (!TrySetUpDBus() || !session_manager_proxy_ ||
      !util::GetUserHomeDirectories(session_manager_proxy_.get(),
                                    &directories) ||
      directories.empty()) {
    LOG(ERROR) << "Could not get user home directories, using default.";
    home_directory = paths::Get(paths::kFallbackToHomeDir);
  } else {
    home_directory = directories[0];
  }

  std::string contents;
  // TODO(mutexlox): When anomaly-detector invokes crash_reporter it cannot read
  // this file as it's in the user's home dir. Get the info to anomaly-detector
  // some other way.
  base::FilePath to_read = home_directory.Append(file);
  if (!CarefullyReadFileToStringWithMaxSize(
          to_read, kArbitraryMaxVariationsSize, &contents)) {
    LOG(ERROR) << "Couldn't read " << to_read.value();
    return false;
  }
  // Validate the variations file in case a user overwrote it.
  brillo::KeyValueStore variant_store;
  if (!variant_store.LoadFromString(contents)) {
    LOG(ERROR) << "Failed to load contents " << contents;
    return false;
  }
  std::string num_exp;
  if (!variant_store.GetString(kNumExperimentsKey, &num_exp)) {
    LOG(ERROR) << "Failed to get value for " << kNumExperimentsKey
               << " from contents " << contents;
    return false;
  }
  std::string variations;
  if (!variant_store.GetString(kVariationsKey, &variations)) {
    LOG(ERROR) << "Failed to get value for " << kVariationsKey
               << " from contents " << contents;
    return false;
  }
  AddCrashMetaUploadData(std::string(variation_key), variations);
  AddCrashMetaUploadData(std::string(num_experiment_key), num_exp);
  return true;
}

void CrashCollector::EnqueueCollectionErrorLog(CrashCollectionStatus error_type,
                                               const std::string& orig_exec) {
  std::string type = CrashCollectionStatusToString(error_type);
  LOG(INFO) << "Writing conversion problems (" << type
            << ") as separate crash report.";

  is_crash_collector_failure_ = true;
  const std::string exec = "crash_reporter_failure";
  // We use a distinct basename to avoid having to deal with any possible files
  // that the collector may have started to write before failing.
  const std::string basename =
      FormatDumpBasename(exec, time(nullptr), getpid());

  // Get rid of the existing metadata, since we're now writing info about
  // errors *pertaining to collection* rather than the original program.
  extra_metadata_.clear();
  AddCrashMetaUploadData(constants::kCollectorKey, exec);
  // Record the original collector name for analytics purposes. (e.g. to see
  // if one collector fails more often than others.)
  AddCrashMetaUploadData("orig_collector", GetNameForCollector(collector_));
  AddCrashMetaUploadData("orig_exec", orig_exec);

  FilePath crash_path;
  CrashCollectionStatus get_directory_status =
      GetCreatedCrashDirectoryByEuid(0, &crash_path, nullptr);
  if (!IsSuccessCode(get_directory_status)) {
    LOG(ERROR) << "Could not even get log directory: " << get_directory_status;
    return;
  }

  AddCrashMetaData("sig", base::StrCat({kCollectionErrorSignature, "_", type}));
  AddCrashMetaData("error_type", type);
  FilePath log_path = GetCrashPath(crash_path, basename, "log");

  std::string error_log = brillo::GetLog();
  // We must use WriteNewFile instead of base::WriteFile as we do
  // not want to write with root access to a symlink that an attacker
  // might have created.
  if (WriteNewFile(log_path, error_log) < 0) {
    LOG(ERROR) << "Error writing new file " << log_path.value();
    return;
  }

  // If we fail to get this log, still try to proceed (the other log could be
  // useful on its own).
  FilePath ps_log_path = GetCrashPath(crash_path, basename, "pslog");
  if (IsSuccessCode(GetLogContents(FilePath(log_config_path_),
                                   kCollectionErrorSignature, ps_log_path))) {
    AddCrashMetaUploadFile("pslog", ps_log_path.BaseName().value());
  } else {
    LOG(ERROR) << "Failed getting collection error log contents for "
               << kCollectionErrorSignature;
  }

  FilePath meta_path = GetCrashPath(crash_path, basename, "meta");
  FinishCrash(meta_path, exec, log_path.BaseName().value());
}

void CrashCollector::LogCrash(const std::string& message,
                              const std::string& reason) const {
  LOG(WARNING) << '[' << tag_ << "] " << message << " (" << reason << ')';
}

void CrashCollector::AnnotateDriveFsVersion() {
  std::string drivefs_version;
  if (!CarefullyReadFileToStringWithMaxSize(
          drivefs_version_path_,
          16,  // A sensible upper bound for a NN.N.N version number.
          &drivefs_version)) {
    PLOG(ERROR) << "Couldn't get DriveFS version number";
    return;
  }

  AddCrashMetaUploadData("drivefs_version", drivefs_version);
}
