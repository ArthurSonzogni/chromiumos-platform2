// Copyright 2017 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "vm_tools/maitred/service_impl.h"

#include <arpa/inet.h>
#include <netinet/in.h>

#include <fstream>
#include <string>

#include <base/files/scoped_temp_dir.h>
#include <brillo/file_utils.h>
#include <google/protobuf/text_format.h>
#include <gtest/gtest.h>

#include "base/files/file_path.h"
#include "base/files/file_util.h"

namespace vm_tools {
namespace maitred {
namespace {

constexpr char kValidAddress[] = "100.115.92.26";
constexpr char kValidNetmask[] = "255.255.255.252";
constexpr char kValidGateway[] = "100.115.92.25";
constexpr char kInvalidConfig[] = R"(ipv4_config {
address: 0
netmask: 0
gateway: 0
})";

class ServiceTest : public ::testing::Test {
 public:
  ServiceTest();
  ServiceTest(const ServiceTest&) = delete;
  ServiceTest& operator=(const ServiceTest&) = delete;

  ~ServiceTest() override = default;

 protected:
  ServiceImpl service_impl_;
};

ServiceTest::ServiceTest()
    : service_impl_(/*init=*/nullptr, /*maitred_is_pid1=*/true) {}

}  // namespace

// Tests that ConfigureNetwork will reject invalid input.
TEST_F(ServiceTest, ConfigureNetwork_InvalidInput) {
  grpc::ServerContext ctx;

  vm_tools::NetworkConfigRequest request;
  ASSERT_TRUE(
      google::protobuf::TextFormat::ParseFromString(kInvalidConfig, &request));

  vm_tools::EmptyMessage response;

  grpc::Status invalid(grpc::INVALID_ARGUMENT, "invalid argument");

  // None of the fields are set.
  grpc::Status result =
      service_impl_.ConfigureNetwork(&ctx, &request, &response);
  EXPECT_EQ(invalid.error_code(), result.error_code());

  // Only one field is valid.
  struct in_addr in;
  ASSERT_GT(inet_pton(AF_INET, kValidNetmask, &in), 0);
  request.mutable_ipv4_config()->set_netmask(in.s_addr);
  result = service_impl_.ConfigureNetwork(&ctx, &request, &response);
  EXPECT_EQ(invalid.error_code(), result.error_code());

  // Two fields are set.
  ASSERT_GT(inet_pton(AF_INET, kValidAddress, &in), 0);
  request.mutable_ipv4_config()->set_address(in.s_addr);
  result = service_impl_.ConfigureNetwork(&ctx, &request, &response);
  EXPECT_EQ(invalid.error_code(), result.error_code());

  // Two different fields are set.
  request.mutable_ipv4_config()->set_address(0);
  ASSERT_GT(inet_pton(AF_INET, kValidGateway, &in), 0);
  request.mutable_ipv4_config()->set_gateway(in.s_addr);
  result = service_impl_.ConfigureNetwork(&ctx, &request, &response);
  EXPECT_EQ(invalid.error_code(), result.error_code());
}

TEST_F(ServiceTest, SetTime_Zero) {
  grpc::ServerContext ctx;
  vm_tools::SetTimeRequest request;
  google::protobuf::Timestamp* time = request.mutable_time();
  // Clearly-invalid (near-epoch) past time.
  time->set_seconds(0x0);
  time->set_nanos(0x0deadbee);

  grpc::Status result = service_impl_.SetTime(&ctx, &request,
                                              /*response=*/nullptr);

  EXPECT_EQ(result.error_code(), grpc::INVALID_ARGUMENT);
}

TEST_F(ServiceTest, SetTime_GoodTime) {
  struct timeval current;
  ASSERT_EQ(gettimeofday(&current, nullptr), 0);

  grpc::ServerContext ctx;
  vm_tools::SetTimeRequest request;
  google::protobuf::Timestamp* time = request.mutable_time();

  time->set_seconds(current.tv_sec + 20);
  time->set_nanos(current.tv_usec * 1000);

  grpc::Status result = service_impl_.SetTime(&ctx, &request,
                                              /*response=*/nullptr);

  // Can't set time in gtest env.
  EXPECT_EQ(result.error_code(), grpc::INTERNAL);
}

TEST_F(ServiceTest, GetKernelVersion) {
  grpc::ServerContext ctx;
  vm_tools::EmptyMessage empty;
  vm_tools::GetKernelVersionResponse grpc_response;
  grpc::Status result =
      service_impl_.GetKernelVersion(&ctx, &empty, &grpc_response);
  EXPECT_TRUE(result.ok());
  EXPECT_NE(std::string(), grpc_response.kernel_release());
  EXPECT_NE(std::string(), grpc_response.kernel_version());
}

TEST_F(ServiceTest, SetTimezone_ValidTimezone) {
  base::ScopedTempDir temp_dir;
  ASSERT_TRUE(temp_dir.CreateUniqueTempDir());
  auto zoneinfo_path = temp_dir.GetPath().Append("zoneinfo");
  auto localtime_path = temp_dir.GetPath().Append("localtime");
  service_impl_.set_zoneinfo_file_path_for_test(zoneinfo_path);
  service_impl_.set_localtime_file_path_for_test(localtime_path);

  auto target_timezone_path = zoneinfo_path.Append("Australia/Melbourne");
  brillo::TouchFile(target_timezone_path);

  grpc::ServerContext ctx;
  vm_tools::SetTimezoneRequest request;
  vm_tools::EmptyMessage empty;

  request.set_timezone_name("Australia/Melbourne");
  request.set_use_bind_mount(false);
  grpc::Status result = service_impl_.SetTimezone(&ctx, &request, &empty);
  EXPECT_TRUE(result.ok());

  base::FilePath result_path;
  EXPECT_TRUE(base::NormalizeFilePath(localtime_path, &result_path));
  EXPECT_EQ(result_path.value(), target_timezone_path.value());
}

TEST_F(ServiceTest, SetTimezone_FileExists) {
  base::ScopedTempDir temp_dir;
  ASSERT_TRUE(temp_dir.CreateUniqueTempDir());
  auto zoneinfo_path = temp_dir.GetPath().Append("zoneinfo");
  auto localtime_path = temp_dir.GetPath().Append("localtime");
  service_impl_.set_zoneinfo_file_path_for_test(zoneinfo_path);
  service_impl_.set_localtime_file_path_for_test(localtime_path);

  auto target_timezone_path = zoneinfo_path.Append("Australia/Melbourne");
  brillo::TouchFile(target_timezone_path);

  // localtime file already exists
  brillo::TouchFile(localtime_path);

  grpc::ServerContext ctx;
  vm_tools::SetTimezoneRequest request;
  vm_tools::EmptyMessage empty;

  request.set_timezone_name("Australia/Melbourne");
  request.set_use_bind_mount(false);
  grpc::Status result = service_impl_.SetTimezone(&ctx, &request, &empty);
  EXPECT_TRUE(result.ok());

  base::FilePath result_path;
  EXPECT_TRUE(base::NormalizeFilePath(localtime_path, &result_path));
  EXPECT_EQ(result_path.value(), target_timezone_path.value());
}

TEST_F(ServiceTest, SetTimezone_Symlink) {
  base::ScopedTempDir temp_dir;
  ASSERT_TRUE(temp_dir.CreateUniqueTempDir());
  auto zoneinfo_path = temp_dir.GetPath().Append("zoneinfo");
  auto localtime_path = temp_dir.GetPath().Append("localtime");
  auto symlink_path = temp_dir.GetPath().Append("symlink");
  service_impl_.set_zoneinfo_file_path_for_test(zoneinfo_path);
  service_impl_.set_localtime_file_path_for_test(localtime_path);

  std::error_code ec;
  base::CreateSymbolicLink(base::FilePath(symlink_path.value()),
                           base::FilePath(localtime_path.value()));

  auto target_timezone_path = zoneinfo_path.Append("UTC");
  brillo::TouchFile(target_timezone_path);

  grpc::ServerContext ctx;
  vm_tools::SetTimezoneRequest request;
  vm_tools::EmptyMessage empty;

  request.set_timezone_name("UTC");
  request.set_use_bind_mount(false);
  grpc::Status result = service_impl_.SetTimezone(&ctx, &request, &empty);
  EXPECT_TRUE(result.ok());

  base::FilePath result_path;
  EXPECT_TRUE(base::NormalizeFilePath(localtime_path, &result_path));
  EXPECT_EQ(result_path.value(), target_timezone_path.value());
}

TEST_F(ServiceTest, SetTimezone_MissingTimezone) {
  base::ScopedTempDir temp_dir;
  ASSERT_TRUE(temp_dir.CreateUniqueTempDir());
  auto zoneinfo_path = temp_dir.GetPath().Append("zoneinfo");
  auto localtime_path = temp_dir.GetPath().Append("localtime");
  service_impl_.set_zoneinfo_file_path_for_test(zoneinfo_path);
  service_impl_.set_localtime_file_path_for_test(localtime_path);

  grpc::ServerContext ctx;
  vm_tools::SetTimezoneRequest request;
  vm_tools::EmptyMessage empty;

  request.set_timezone_name("Australia/Melbourne");
  request.set_use_bind_mount(false);
  grpc::Status result = service_impl_.SetTimezone(&ctx, &request, &empty);
  EXPECT_FALSE(result.ok());
  EXPECT_EQ(result.error_message(), "zone info file does not exist");

  base::FilePath result_path;
}

TEST_F(ServiceTest, SetTimezone_EmptyString) {
  base::ScopedTempDir temp_dir;
  ASSERT_TRUE(temp_dir.CreateUniqueTempDir());
  auto zoneinfo_path = temp_dir.GetPath().Append("zoneinfo");
  auto localtime_path = temp_dir.GetPath().Append("localtime");
  service_impl_.set_zoneinfo_file_path_for_test(zoneinfo_path);
  service_impl_.set_localtime_file_path_for_test(localtime_path);

  grpc::ServerContext ctx;
  vm_tools::SetTimezoneRequest request;
  vm_tools::EmptyMessage empty;

  request.set_timezone_name("");
  request.set_use_bind_mount(false);
  grpc::Status result = service_impl_.SetTimezone(&ctx, &request, &empty);
  EXPECT_FALSE(result.ok());
  EXPECT_EQ(result.error_message(), "timezone cannot be empty");

  base::FilePath result_path;
}

TEST_F(ServiceTest, ConfigureContainerGuest_BaguetteCrashReporterCheck) {
  base::ScopedTempDir temp_dir;
  ASSERT_TRUE(temp_dir.CreateUniqueTempDir());
  base::FilePath core_pattern_path = temp_dir.GetPath().Append("core_pattern");
  base::FilePath token_path = temp_dir.GetPath().Append("container_token");
  service_impl_.set_core_pattern_path_for_test(core_pattern_path);
  service_impl_.set_container_token_path_for_test(token_path);

  grpc::ServerContext ctx;
  vm_tools::ConfigureContainerGuestRequest request;
  vm_tools::EmptyMessage response;
  std::string written_token;

  // Missing core_pattern requires initialization, and ConfigureContainerGuest
  // remains non-fatal and still writes the token when init_ is null.
  EXPECT_TRUE(service_impl_.NeedsBaguetteCrashReporterInit());
  request.set_container_token("token-missing-pattern");
  request.set_enable_baguette_crash_reporter(true);
  EXPECT_TRUE(
      service_impl_.ConfigureContainerGuest(&ctx, &request, &response).ok());
  ASSERT_TRUE(base::ReadFileToString(token_path, &written_token));
  EXPECT_EQ(written_token, "token-missing-pattern");

  // Default core_pattern requires initialization; when disabled, token write
  // succeeds without touching crash_reporter or modifying core_pattern.
  ASSERT_TRUE(base::WriteFile(core_pattern_path, "core\n"));
  EXPECT_TRUE(service_impl_.NeedsBaguetteCrashReporterInit());
  request.set_container_token("token-disabled");
  request.set_enable_baguette_crash_reporter(false);
  EXPECT_TRUE(
      service_impl_.ConfigureContainerGuest(&ctx, &request, &response).ok());
  ASSERT_TRUE(base::ReadFileToString(token_path, &written_token));
  EXPECT_EQ(written_token, "token-disabled");
  std::string core_pattern;
  ASSERT_TRUE(base::ReadFileToString(core_pattern_path, &core_pattern));
  EXPECT_EQ(core_pattern, "core\n");

  // core_pattern without --baguette still requires initialization.
  ASSERT_TRUE(base::WriteFile(
      core_pattern_path,
      "|/opt/google/cros-containers/bin/crash_reporter --user=%P:%s:%u:%g:%f"));
  EXPECT_TRUE(service_impl_.NeedsBaguetteCrashReporterInit());

  // Partial flag token matching "--baguette" is rejected.
  ASSERT_TRUE(base::WriteFile(
      core_pattern_path,
      "|/opt/google/cros-containers/bin/crash_reporter --baguette-extra "
      "--user=%P:%s:%u:%g:%f\n"));
  EXPECT_TRUE(service_impl_.NeedsBaguetteCrashReporterInit());

  // Wrong crash_reporter binary with --baguette is rejected.
  ASSERT_TRUE(base::WriteFile(
      core_pattern_path,
      "|/sbin/crash_reporter --baguette --user=%P:%s:%u:%g:%f\n"));
  EXPECT_TRUE(service_impl_.NeedsBaguetteCrashReporterInit());

  // Flag order is independent as long as the binary and --baguette are present.
  ASSERT_TRUE(base::WriteFile(
      core_pattern_path,
      "|/opt/google/cros-containers/bin/crash_reporter --early --baguette "
      "--user=%P:%s:%u:%g:%f\n"));
  EXPECT_FALSE(service_impl_.NeedsBaguetteCrashReporterInit());

  // Already initialized with --baguette skips spawning and writes the token.
  ASSERT_TRUE(base::WriteFile(
      core_pattern_path,
      "|/opt/google/cros-containers/bin/crash_reporter --baguette "
      "--user=%P:%s:%u:%g:%f"));
  EXPECT_FALSE(service_impl_.NeedsBaguetteCrashReporterInit());

  request.set_container_token("test-token");
  request.set_enable_baguette_crash_reporter(true);
  EXPECT_TRUE(
      service_impl_.ConfigureContainerGuest(&ctx, &request, &response).ok());

  ASSERT_TRUE(base::ReadFileToString(token_path, &written_token));
  EXPECT_EQ(written_token, "test-token");
}

TEST_F(ServiceTest, BackupTargetPathValidation) {
  EXPECT_TRUE(ServiceImpl::IsValidBackupTargetPath("/mnt/backup"));
  EXPECT_FALSE(ServiceImpl::IsValidBackupTargetPath(""));
  EXPECT_FALSE(ServiceImpl::IsValidBackupTargetPath("/etc"));
  EXPECT_FALSE(ServiceImpl::IsValidBackupTargetPath("/mnt/backup/../etc"));
  EXPECT_FALSE(ServiceImpl::IsValidBackupTargetPath("/mnt/backup/extra"));
}

TEST_F(ServiceTest, DiscoverLxdContainerRootfsNames) {
  base::ScopedTempDir temp_dir;
  ASSERT_TRUE(temp_dir.CreateUniqueTempDir());
  const base::FilePath raw_mount = temp_dir.GetPath();

  // No lxd directory -> empty (non-LXD image fallback).
  EXPECT_TRUE(ServiceImpl::DiscoverLxdContainerRootfsNames(raw_mount).empty());

  const base::FilePath containers =
      raw_mount.Append("lxd/storage-pools/default/containers");
  ASSERT_TRUE(base::CreateDirectory(containers.Append("penguin/rootfs")));
  ASSERT_TRUE(base::CreateDirectory(containers.Append("dev/rootfs")));
  // Container directory without a rootfs directory is skipped.
  ASSERT_TRUE(base::CreateDirectory(containers.Append("broken")));
  // Symlinked container directory must not be followed.
  ASSERT_TRUE(base::CreateSymbolicLink(containers.Append("penguin"),
                                       containers.Append("symlinked")));
  // Container whose rootfs is a symlink must not be followed.
  ASSERT_TRUE(base::CreateDirectory(containers.Append("symlink_rootfs")));
  ASSERT_TRUE(
      base::CreateSymbolicLink(containers.Append("penguin/rootfs"),
                               containers.Append("symlink_rootfs/rootfs")));

  std::vector<std::string> found =
      ServiceImpl::DiscoverLxdContainerRootfsNames(raw_mount);
  EXPECT_EQ(found, (std::vector<std::string>{"dev", "penguin"}));
}

}  // namespace maitred
}  // namespace vm_tools
