// Copyright 2021 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "crash-reporter/vm_support_proper.h"

#include <unistd.h>

#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <base/files/file.h>
#include <base/files/file_path.h>
#include <base/files/file_util.h>
#include <base/files/scoped_temp_dir.h>
#include <base/memory/ref_counted.h>
#include <base/memory/scoped_refptr.h>
#include <base/strings/stringprintf.h>
#include <base/types/expected.h>
#include <brillo/files/file_util.h>
#include <brillo/syslog_logging.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <metrics/metrics_library_mock.h>

#include "crash-reporter/crash_collection_status.h"
#include "crash-reporter/paths.h"
#include "crash-reporter/test_util.h"
#include "crash-reporter/user_collector.h"

namespace {
constexpr pid_t kTestPid = 123;
constexpr char kTestPidExePath[] = "/proc/123/exe";
constexpr char kTestPidCmdlinePath[] = "/proc/123/cmdline";
constexpr char kTestPidMapsPath[] = "/proc/123/maps";

using ::testing::AllOf;
using ::testing::HasSubstr;
using ::testing::Not;

std::string BuildCmdline(std::initializer_list<std::string_view> args) {
  std::string cmdline;
  for (std::string_view arg : args) {
    cmdline.append(arg);
    cmdline.push_back('\0');
  }
  return cmdline;
}
}  // namespace

class VmSupportProperTest : public testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(scoped_temp_dir_.CreateUniqueTempDir());
    test_dir_ = scoped_temp_dir_.GetPath();
    paths::SetPrefixForTesting(test_dir_);

    filter_config_ = paths::Get(VmSupportProper::kFilterConfigPath);
    baguette_filter_config_ =
        paths::Get(VmSupportProper::kBaguetteFilterConfigPath);
    proc_exe_ = paths::Get(kTestPidExePath);
    proc_cmdline_ = paths::Get(kTestPidCmdlinePath);
    proc_maps_ = paths::Get(kTestPidMapsPath);

    base::File::Error error = base::File::FILE_OK;
    ASSERT_TRUE(base::CreateDirectoryAndGetError(proc_exe_.DirName(), &error))
        << "directory creation error: " << error;

    config_blocking_home_ =
        base::StringPrintf("filters { blocked_path: \"%s\" }",
                           paths::Get("/home").value().c_str());
  }

  void TearDown() override { paths::SetPrefixForTesting(base::FilePath()); }

  // Forward calls to PassesFilterConfig, to avoid VmSupportProper needing to
  // declare each test case as a friend individually.
  base::expected<void, CrashCollectionStatus> PassesFilterConfig(pid_t pid) {
    return vm_support_.PassesFilterConfig(pid);
  }

  std::optional<base::FilePath> ResolveExecutablePath(pid_t pid) const {
    return vm_support_.ResolveExecutablePath(pid);
  }

  void SetupLddtreeProcess(const base::FilePath& ld_linux_path,
                           const std::string& cmdline,
                           const base::FilePath& binary_to_create,
                           const std::string& maps_contents) {
    ASSERT_TRUE(test_util::CreateFile(ld_linux_path, ""));
    ASSERT_TRUE(test_util::CreateFile(binary_to_create, ""));
    ASSERT_TRUE(base::CreateSymbolicLink(ld_linux_path, proc_exe_));
    ASSERT_TRUE(test_util::CreateFile(proc_cmdline_, cmdline));
    ASSERT_TRUE(test_util::CreateFile(proc_maps_, maps_contents));
  }

  base::FilePath test_dir_;
  base::ScopedTempDir scoped_temp_dir_;
  VmSupportProper vm_support_;
  base::FilePath filter_config_;
  base::FilePath baguette_filter_config_;
  std::string config_blocking_home_;
  base::FilePath proc_exe_;
  base::FilePath proc_cmdline_;
  base::FilePath proc_maps_;
};

TEST_F(VmSupportProperTest, FilterConfigNotRequired) {
  brillo::ClearLog();
  EXPECT_EQ(PassesFilterConfig(kTestPid), base::ok());
  EXPECT_TRUE(brillo::FindLog("failed to read"));
}

TEST_F(VmSupportProperTest, FilterConfigMayBeInvalid) {
  EXPECT_TRUE(test_util::CreateFile(filter_config_, "junk"));

  brillo::ClearLog();
  EXPECT_EQ(PassesFilterConfig(kTestPid), base::ok());
  EXPECT_TRUE(brillo::FindLog("failed to parse"));
}

TEST_F(VmSupportProperTest, EmptyFilterConfigPermitsAll) {
  EXPECT_TRUE(test_util::CreateFile(filter_config_, ""));
  EXPECT_TRUE(
      base::CreateSymbolicLink(paths::Get("/home/chronos/myprog"), proc_exe_));

  brillo::ClearLog();
  EXPECT_EQ(PassesFilterConfig(kTestPid), base::ok());
  EXPECT_FALSE(brillo::FindLog("failed to read"));
  EXPECT_FALSE(brillo::FindLog("failed to parse"));
}

TEST_F(VmSupportProperTest, EmptyFilterPermitsAll) {
  EXPECT_TRUE(test_util::CreateFile(filter_config_, "filters {}"));
  EXPECT_TRUE(
      base::CreateSymbolicLink(paths::Get("/home/chronos/myprog"), proc_exe_));

  brillo::ClearLog();
  EXPECT_EQ(PassesFilterConfig(kTestPid), base::ok());
  EXPECT_FALSE(brillo::FindLog("failed to read"));
  EXPECT_FALSE(brillo::FindLog("failed to parse"));
}

TEST_F(VmSupportProperTest, BlockedPathsAreNotPermitted) {
  EXPECT_TRUE(test_util::CreateFile(filter_config_, config_blocking_home_));
  EXPECT_TRUE(
      base::CreateSymbolicLink(paths::Get("/home/chronos/myprog"), proc_exe_));

  brillo::ClearLog();
  EXPECT_EQ(PassesFilterConfig(kTestPid),
            base::unexpected(CrashCollectionStatus::kFilteredOut));
  EXPECT_TRUE(brillo::FindLog("/home are blocked"));
}

TEST_F(VmSupportProperTest, OtherPathsArePermitted) {
  EXPECT_TRUE(test_util::CreateFile(filter_config_, config_blocking_home_));
  EXPECT_TRUE(base::CreateSymbolicLink(paths::Get("/bin/bash"), proc_exe_));

  brillo::ClearLog();
  EXPECT_EQ(PassesFilterConfig(kTestPid), base::ok());
  EXPECT_FALSE(brillo::FindLog("failed to read"));
  EXPECT_FALSE(brillo::FindLog("failed to parse"));
}

TEST_F(VmSupportProperTest, AllowedPathsDirectoryAndExactFileMatch) {
  base::FilePath allowed_dir = paths::Get("/opt/google/cros-containers");
  base::FilePath exact_bin = paths::Get("/usr/bin/special");
  EXPECT_TRUE(test_util::CreateFile(
      filter_config_,
      base::StringPrintf("allowed_paths: \"%s\"\nallowed_paths: \"%s\"\n",
                         allowed_dir.value().c_str(),
                         exact_bin.value().c_str())));

  base::FilePath child_bin = allowed_dir.Append("bin/sommelier.elf");
  ASSERT_TRUE(base::CreateSymbolicLink(child_bin, proc_exe_));
  EXPECT_EQ(PassesFilterConfig(kTestPid), base::ok());

  ASSERT_TRUE(brillo::DeleteFile(proc_exe_));
  ASSERT_TRUE(base::CreateSymbolicLink(exact_bin, proc_exe_));
  EXPECT_EQ(PassesFilterConfig(kTestPid), base::ok());

  ASSERT_TRUE(brillo::DeleteFile(proc_exe_));
  ASSERT_TRUE(base::CreateSymbolicLink(paths::Get("/usr/bin/bash"), proc_exe_));
  EXPECT_EQ(PassesFilterConfig(kTestPid),
            base::unexpected(CrashCollectionStatus::kFilteredOut));
}

TEST_F(VmSupportProperTest, AllowedPathsEvaluatedBeforeBlockedPath) {
  base::FilePath allowed_dir = paths::Get("/opt/google/cros-containers");
  base::FilePath blocked_bin = allowed_dir.Append("bin/garcon.elf");
  base::FilePath allowed_bin = allowed_dir.Append("bin/sommelier.elf");
  EXPECT_TRUE(test_util::CreateFile(
      filter_config_,
      base::StringPrintf(
          "allowed_paths: \"%s\"\nfilters { blocked_path: \"%s\" }\n",
          allowed_dir.value().c_str(), blocked_bin.value().c_str())));

  ASSERT_TRUE(base::CreateSymbolicLink(allowed_bin, proc_exe_));
  EXPECT_EQ(PassesFilterConfig(kTestPid), base::ok());

  ASSERT_TRUE(brillo::DeleteFile(proc_exe_));
  ASSERT_TRUE(base::CreateSymbolicLink(blocked_bin, proc_exe_));
  EXPECT_EQ(PassesFilterConfig(kTestPid),
            base::unexpected(CrashCollectionStatus::kFilteredOut));
}

TEST_F(VmSupportProperTest, BaguetteModeFailsClosedOnMissingOrInvalidConfig) {
  vm_support_.SetBaguetteMode(true);

  // Legacy filter config is ignored when Baguette mode is enabled.
  EXPECT_TRUE(test_util::CreateFile(filter_config_, ""));
  ASSERT_TRUE(base::CreateSymbolicLink(
      paths::Get("/opt/google/cros-containers/bin/garcon"), proc_exe_));
  EXPECT_EQ(PassesFilterConfig(kTestPid),
            base::unexpected(CrashCollectionStatus::kFilteredOut));

  // Unparsable config fails closed.
  EXPECT_TRUE(test_util::CreateFile(baguette_filter_config_, "not valid {"));
  EXPECT_EQ(PassesFilterConfig(kTestPid),
            base::unexpected(CrashCollectionStatus::kFilteredOut));

  // Empty allowed_paths fails closed.
  EXPECT_TRUE(test_util::CreateFile(baguette_filter_config_, "filters {}"));
  EXPECT_EQ(PassesFilterConfig(kTestPid),
            base::unexpected(CrashCollectionStatus::kFilteredOut));

  // Empty-string entry in allowed_paths fails closed.
  EXPECT_TRUE(
      test_util::CreateFile(baguette_filter_config_, "allowed_paths: \"\""));
  EXPECT_EQ(PassesFilterConfig(kTestPid),
            base::unexpected(CrashCollectionStatus::kFilteredOut));

  // Valid config still fails closed if /proc/<pid>/exe cannot be read.
  ASSERT_TRUE(brillo::DeleteFile(proc_exe_));
  base::FilePath allowed_dir = paths::Get("/opt/google/cros-containers");
  EXPECT_TRUE(
      test_util::CreateFile(baguette_filter_config_,
                            base::StringPrintf("allowed_paths: \"%s\"\n",
                                               allowed_dir.value().c_str())));
  EXPECT_EQ(PassesFilterConfig(kTestPid),
            base::unexpected(CrashCollectionStatus::kFilteredOut));
}

TEST_F(VmSupportProperTest, ResolveLddtreeExecutableValidAndAllowed) {
  vm_support_.SetBaguetteMode(true);
  base::FilePath allowed_dir = paths::Get("/opt/google/cros-containers");
  base::FilePath ld_linux = allowed_dir.Append("lib/ld-linux-x86-64.so.2");
  base::FilePath target_bin = allowed_dir.Append("bin/garcon.elf");
  ASSERT_TRUE(
      test_util::CreateFile(baguette_filter_config_,
                            base::StringPrintf("allowed_paths: \"%s\"\n",
                                               allowed_dir.value().c_str())));

  // Note: --inhibit-rpath "" creates an empty argument (two adjacent NULs) that
  // must be preserved while parsing ld.so flags.
  std::string cmdline = BuildCmdline(
      {ld_linux.value(), "--library-path", allowed_dir.Append("lib").value(),
       "--inhibit-rpath", "", target_bin.value(), "--server"});
  std::string maps = "55a4b8c12000-55a4b8c13000 r--p 00000000 08:01 123 " +
                     target_bin.value() + "\n" +
                     "55a4b8c13000-55a4b8c20000 r-xp 00001000 08:01 123 " +
                     target_bin.value() + "\n";
  SetupLddtreeProcess(ld_linux, cmdline, target_bin, maps);

  std::optional<base::FilePath> resolved = ResolveExecutablePath(kTestPid);
  ASSERT_TRUE(resolved.has_value());
  EXPECT_EQ(*resolved, target_bin);
  EXPECT_EQ(PassesFilterConfig(kTestPid), base::ok());
}

TEST_F(VmSupportProperTest, ResolveLddtreeSupportsAdditionalLdOptions) {
  base::FilePath allowed_dir = paths::Get("/opt/google/cros-containers");
  base::FilePath ld_linux = allowed_dir.Append("lib/ld-linux-aarch64.so.1");
  base::FilePath target_bin = allowed_dir.Append("bin/sommelier.elf");
  std::string cmdline =
      BuildCmdline({ld_linux.value(), "--argv0", "sommelier", "--inhibit-cache",
                    "--preload", "/x.so", "--", target_bin.value()});
  std::string maps = "55a4b8c13000-55a4b8c20000 r-xp 00001000 08:01 123 " +
                     target_bin.value() + "\n";
  SetupLddtreeProcess(ld_linux, cmdline, target_bin, maps);

  std::optional<base::FilePath> resolved = ResolveExecutablePath(kTestPid);
  ASSERT_TRUE(resolved.has_value());
  EXPECT_EQ(*resolved, target_bin);
}

TEST_F(VmSupportProperTest, ResolveLddtreeUserBinaryRejectedInBaguette) {
  vm_support_.SetBaguetteMode(true);
  base::FilePath allowed_dir = paths::Get("/opt/google/cros-containers");
  base::FilePath ld_linux = allowed_dir.Append("lib/ld-linux-x86-64.so.2");
  base::FilePath user_bin = paths::Get("/home/chronos/evil");
  ASSERT_TRUE(
      test_util::CreateFile(baguette_filter_config_,
                            base::StringPrintf("allowed_paths: \"%s\"\n",
                                               allowed_dir.value().c_str())));

  std::string cmdline = BuildCmdline({ld_linux.value(), user_bin.value()});
  std::string maps = "55a4b8c13000-55a4b8c20000 r-xp 00001000 08:01 456 " +
                     user_bin.value() + "\n";
  SetupLddtreeProcess(ld_linux, cmdline, user_bin, maps);

  std::optional<base::FilePath> resolved = ResolveExecutablePath(kTestPid);
  ASSERT_TRUE(resolved.has_value());
  EXPECT_EQ(*resolved, user_bin);
  EXPECT_EQ(PassesFilterConfig(kTestPid),
            base::unexpected(CrashCollectionStatus::kFilteredOut));
}

TEST_F(VmSupportProperTest, ResolveLddtreeSpoofedCmdlineOrMissingExecMapFails) {
  vm_support_.SetBaguetteMode(true);
  base::FilePath allowed_dir = paths::Get("/opt/google/cros-containers");
  base::FilePath ld_linux = allowed_dir.Append("lib/ld-linux-x86-64.so.2");
  base::FilePath target_bin = allowed_dir.Append("bin/garcon.elf");
  base::FilePath evil_bin = paths::Get("/home/chronos/evil");
  ASSERT_TRUE(
      test_util::CreateFile(baguette_filter_config_,
                            base::StringPrintf("allowed_paths: \"%s\"\n",
                                               allowed_dir.value().c_str())));

  std::string cmdline = BuildCmdline({ld_linux.value(), target_bin.value()});
  // 1) Executable map points to a different binary than cmdline claims.
  SetupLddtreeProcess(ld_linux, cmdline, target_bin,
                      "55a4b8c13000-55a4b8c20000 r-xp 00001000 08:01 456 " +
                          evil_bin.value() + "\n");
  EXPECT_EQ(ResolveExecutablePath(kTestPid), std::nullopt);
  EXPECT_EQ(PassesFilterConfig(kTestPid),
            base::unexpected(CrashCollectionStatus::kFilteredOut));

  // 2) Mapping for target_bin exists but is read-only (not executable).
  ASSERT_TRUE(test_util::CreateFile(
      proc_maps_, "55a4b8c13000-55a4b8c20000 r--p 00001000 08:01 123 " +
                      target_bin.value() + "\n"));
  EXPECT_EQ(ResolveExecutablePath(kTestPid), std::nullopt);
  EXPECT_EQ(PassesFilterConfig(kTestPid),
            base::unexpected(CrashCollectionStatus::kFilteredOut));

  // 3) Unknown/unsupported ld.so options (--option=value, --list) fail closed.
  ASSERT_TRUE(test_util::CreateFile(
      proc_maps_, "55a4b8c13000-55a4b8c20000 r-xp 00001000 08:01 123 " +
                      target_bin.value() + "\n"));
  ASSERT_TRUE(test_util::CreateFile(
      proc_cmdline_,
      BuildCmdline({ld_linux.value(), "--unknown-flag", target_bin.value()})));
  EXPECT_EQ(ResolveExecutablePath(kTestPid), std::nullopt);
  EXPECT_EQ(PassesFilterConfig(kTestPid),
            base::unexpected(CrashCollectionStatus::kFilteredOut));

  ASSERT_TRUE(test_util::CreateFile(
      proc_cmdline_,
      BuildCmdline({ld_linux.value(), "--preload=/x.so", target_bin.value()})));
  EXPECT_EQ(ResolveExecutablePath(kTestPid), std::nullopt);
  EXPECT_EQ(PassesFilterConfig(kTestPid),
            base::unexpected(CrashCollectionStatus::kFilteredOut));

  ASSERT_TRUE(test_util::CreateFile(
      proc_cmdline_,
      BuildCmdline({ld_linux.value(), "--list", target_bin.value()})));
  EXPECT_EQ(ResolveExecutablePath(kTestPid), std::nullopt);
  EXPECT_EQ(PassesFilterConfig(kTestPid),
            base::unexpected(CrashCollectionStatus::kFilteredOut));

  // 4) 1-arg ld.so option missing its value fails closed.
  ASSERT_TRUE(test_util::CreateFile(
      proc_cmdline_, BuildCmdline({ld_linux.value(), "--library-path"})));
  EXPECT_EQ(ResolveExecutablePath(kTestPid), std::nullopt);

  // 5) Relative target path fails closed.
  ASSERT_TRUE(test_util::CreateFile(
      proc_cmdline_, BuildCmdline({ld_linux.value(), "bin/garcon.elf"})));
  EXPECT_EQ(ResolveExecutablePath(kTestPid), std::nullopt);

  // 6) ld-linux outside /opt/google/cros-containers/lib is not unwrapped.
  base::FilePath system_ld = paths::Get("/lib64/ld-linux-x86-64.so.2");
  ASSERT_TRUE(test_util::CreateFile(system_ld, ""));
  ASSERT_TRUE(brillo::DeleteFile(proc_exe_));
  ASSERT_TRUE(base::CreateSymbolicLink(system_ld, proc_exe_));
  std::optional<base::FilePath> system_resolved =
      ResolveExecutablePath(kTestPid);
  ASSERT_TRUE(system_resolved.has_value());
  EXPECT_EQ(*system_resolved, system_ld);
}

TEST_F(VmSupportProperTest, AddMetadataFallbacksAndBaguetteVmType) {
  auto make_collector = []() {
    return UserCollector(
        base::MakeRefCounted<
            base::RefCountedData<std::unique_ptr<MetricsLibraryInterface>>>(
            std::make_unique<MetricsLibraryMock>()));
  };

  // Fallback lsb-release in cros-containers/etc and Baguette /etc/os-release +
  // upload_var_vm_type.
  ASSERT_TRUE(test_util::CreateFile(
      paths::Get("/opt/google/cros-containers/etc/lsb-release"),
      "CHROMEOS_RELEASE_BOARD=tatl\n"));
  ASSERT_TRUE(test_util::CreateFile(paths::Get("/etc/os-release"),
                                    "PRETTY_NAME=\"Debian GNU/Linux 13\"\n"));

  vm_support_.SetBaguetteMode(true);
  UserCollector baguette_collector = make_collector();
  vm_support_.AddMetadata(&baguette_collector);
  EXPECT_THAT(
      baguette_collector.get_extra_metadata_for_test(),
      AllOf(HasSubstr("board=tatl\n"),
            HasSubstr("upload_var_vm_os_release=\"Debian GNU/Linux 13\"\n"),
            HasSubstr("upload_var_vm_type=baguette\n")));

  // Legacy Termina mode prefers /etc/lsb-release, reads container os-release,
  // and does not emit upload_var_vm_type.
  vm_support_.SetBaguetteMode(false);
  ASSERT_TRUE(test_util::CreateFile(paths::Get("/etc/lsb-release"),
                                    "CHROMEOS_RELEASE_BOARD=termina-board\n"));
  ASSERT_TRUE(test_util::CreateFile(
      paths::Get(
          "/mnt/stateful/lxd/storage-pools/default/containers/penguin/rootfs/"
          "etc/os-release"),
      "PRETTY_NAME=\"Termina Container\"\n"));
  UserCollector termina_collector = make_collector();
  vm_support_.AddMetadata(&termina_collector);
  EXPECT_THAT(
      termina_collector.get_extra_metadata_for_test(),
      AllOf(HasSubstr("board=termina-board\n"),
            HasSubstr("upload_var_vm_os_release=\"Termina Container\"\n"),
            Not(HasSubstr("upload_var_vm_type"))));
}
