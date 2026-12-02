// Copyright 2023 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "vm_tools/cicerone/crash_listener_impl.h"

#include <map>
#include <optional>
#include <string>

#include <gtest/gtest.h>

#include "vm_tools/cicerone/service.h"
#include "vm_tools/cicerone/service_testing_helper.h"

using ::testing::_;

namespace vm_tools {
namespace cicerone {

namespace {

class CrashListenerImplTest : public ::testing::Test {
 public:
  class CrashListenerMock : public CrashListenerImpl {
   public:
    explicit CrashListenerMock(
        base::WeakPtr<vm_tools::cicerone::Service> service)
        : CrashListenerImpl(service) {}
    MOCK_METHOD(std::string, GetLsbReleaseValue, (std::string), ());
  };
};

}  // namespace

TEST_F(CrashListenerImplTest, CorrectMetadataChanged) {
  ServiceTestingHelper test_framework(ServiceTestingHelper::NORMAL_MOCKS);
  test_framework.SetUpDefaultVmAndContainer();
  test_framework.ExpectNoDBusMessages();
  grpc::ServerContext ctx;
  CrashListenerMock crash_listener =
      CrashListenerMock(test_framework.get_service().GetWeakPtrForTesting());

  // Arrange
  ON_CALL(crash_listener, GetLsbReleaseValue("CHROMEOS_RELEASE_TRACK"))
      .WillByDefault(testing::Return("testimage-channel"));
  ON_CALL(crash_listener, GetLsbReleaseValue("CHROMEOS_RELEASE_DESCRIPTION"))
      .WillByDefault(testing::Return(
          "15309.0.0 (Test Build - root) developer-build volteer"));
  ON_CALL(crash_listener,
          GetLsbReleaseValue("CHROMEOS_RELEASE_CHROME_MILESTONE"))
      .WillByDefault(testing::Return("111"));
  CrashReport cr;
  google::protobuf::Map<std::string, std::string>& metadata =
      *cr.mutable_metadata();
  metadata["foo"] = "bar";
  metadata["upload_var_channel"] = "";
  metadata["upload_car_cros_milestone"] = "dev";

  // Act
  google::protobuf::Map<std::string, std::string> modified_md =
      crash_listener.ModifyCrashReport(&cr, std::nullopt).metadata();

  // Assert
  EXPECT_EQ(modified_md["upload_var_lsb-release"],
            "15309.0.0 (Test Build - root) developer-build volteer");
  EXPECT_EQ(modified_md["upload_var_cros_milestone"], "111");
  EXPECT_EQ(modified_md["upload_var_channel"], "test");
}

TEST_F(CrashListenerImplTest, SetsUploadVarVmType) {
  ServiceTestingHelper test_framework(ServiceTestingHelper::NORMAL_MOCKS);
  test_framework.SetUpDefaultVmAndContainer();
  test_framework.ExpectNoDBusMessages();
  CrashListenerMock crash_listener(
      test_framework.get_service().GetWeakPtrForTesting());

  ON_CALL(crash_listener, GetLsbReleaseValue(_))
      .WillByDefault(testing::Return("unknown"));

  CrashReport cr;
  (*cr.mutable_metadata())["upload_var_vm_type"] = "guest_fallback";

  // Authoritative host VmType overwrites fallback for BAGUETTE and TERMINA.
  CrashListenerImpl::VmInfo baguette_info{
      .pid = 100,
      .type = vm_tools::apps::VmType::BAGUETTE,
      .is_stopping = false,
  };
  auto modified_baguette =
      crash_listener.ModifyCrashReport(&cr, baguette_info).metadata();
  EXPECT_EQ(modified_baguette["upload_var_vm_type"], "baguette");

  CrashListenerImpl::VmInfo termina_info{
      .pid = 101,
      .type = vm_tools::apps::VmType::TERMINA,
      .is_stopping = false,
  };
  auto modified_termina =
      crash_listener.ModifyCrashReport(&cr, termina_info).metadata();
  EXPECT_EQ(modified_termina["upload_var_vm_type"], "termina");

  // Unknown VM info preserves guest-supplied metadata (or leaves empty).
  auto modified_unknown =
      crash_listener.ModifyCrashReport(&cr, std::nullopt).metadata();
  EXPECT_EQ(modified_unknown["upload_var_vm_type"], "guest_fallback");
}

}  // namespace cicerone
}  // namespace vm_tools
