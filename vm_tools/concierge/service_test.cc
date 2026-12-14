// Copyright 2023 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "vm_tools/concierge/service.h"

#include <fcntl.h>
#include <unistd.h>

#include <vector>

#include <base/functional/callback_helpers.h>
#include <base/memory/scoped_refptr.h>
#include <base/run_loop.h>
#include <base/task/sequenced_task_runner.h>
#include <base/task/thread_pool.h>
#include <base/test/bind.h>
#include <base/test/task_environment.h>
#include <base/types/expected.h>
#include <dbus/message.h>
#include <dbus/mock_bus.h>
#include <dbus/mock_exported_object.h>
#include <dbus/mock_object_proxy.h>
#include <dbus/object_path.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <vm_concierge/concierge_service.pb.h>

#include "dbus/vm_cicerone/dbus-constants.h"
#include "dbus/vm_concierge/dbus-constants.h"
#include "featured/feature_library.h"
#include "vm_tools/concierge/mm/fake_mm_service.h"
#include "vm_tools/concierge/thread_utils.h"

using ::testing::_;
using ::testing::Eq;
using ::testing::Invoke;
using ::testing::Return;

namespace vm_tools::concierge {

namespace {

std::unique_ptr<mm::MmService> FakeMmServiceFactory(
    const raw_ref<MetricsLibraryInterface> metrics) {
  return std::make_unique<mm::FakeMmService>(metrics);
}

dbus::Bus::Options GetDbusOptions() {
  dbus::Bus::Options options;
  options.bus_type = dbus::Bus::SYSTEM;
  return options;
}

}  // namespace

class ServiceTest : public testing::Test {
 public:
  ServiceTest() {
    EXPECT_CALL(*mock_bus_, IsConnected()).WillRepeatedly(Return(true));

    EXPECT_CALL(*mock_bus_, HasDBusThread()).WillRepeatedly(Return(true));
    EXPECT_CALL(*mock_bus_, GetDBusTaskRunner())
        .WillRepeatedly(Return(task_runner_.get()));
    EXPECT_CALL(*mock_bus_, GetExportedObject(Eq(concierge_path_)))
        .WillRepeatedly(Return(mock_concierge_obj_.get()));
    EXPECT_CALL(*mock_bus_, GetObjectProxy(_, _))
        .WillRepeatedly(Return(mock_proxy_.get()));

    EXPECT_CALL(*mock_concierge_obj_, ExportMethod(_, _, _, _))
        .WillRepeatedly(Invoke(
            [](const std::string& interface_name,
               const std::string& method_name,
               const dbus::ExportedObject::MethodCallCallback&
                   method_call_callback,
               dbus::ExportedObject::OnExportedCallback on_exported_callback) {
              std::move(on_exported_callback)
                  .Run(interface_name, method_name, /*success=*/true);
            }));

    // Force an error response here because the default-constructed one is
    // expected(nullptr), which is not handled well (see b/314684498).
    EXPECT_CALL(*mock_proxy_, CallMethodAndBlock(_, _))
        .WillRepeatedly(Invoke([]() {
          return base::unexpected(
              dbus::Error("test.error", "test error message"));
        }));
  }

  ~ServiceTest() override {
    // PlatformFeatures stores a copy of the bus globally, so we have to
    // manually shut it down.
    feature::PlatformFeatures::ShutdownForTesting();
  }

 protected:
  base::test::TaskEnvironment task_env_{
      base::test::SingleThreadTaskEnvironment::MainThreadType::IO};
  scoped_refptr<base::SequencedTaskRunner> task_runner_{
      base::ThreadPool::CreateSequencedTaskRunner({})};

  dbus::ObjectPath concierge_path_{kVmConciergeServicePath};
  scoped_refptr<dbus::MockBus> mock_bus_ =
      base::MakeRefCounted<testing::NiceMock<dbus::MockBus>>(GetDbusOptions());
  scoped_refptr<dbus::MockExportedObject> mock_concierge_obj_ =
      base::MakeRefCounted<testing::NiceMock<dbus::MockExportedObject>>(
          mock_bus_.get(), concierge_path_);
  scoped_refptr<dbus::MockObjectProxy> mock_proxy_ =
      base::MakeRefCounted<testing::NiceMock<dbus::MockObjectProxy>>(
          mock_bus_.get(),
          "fake.service.name",
          dbus::ObjectPath("/fake/object/path"));
};

TEST_F(ServiceTest, InitializationSuccess) {
  EXPECT_CALL(*mock_bus_, RequestOwnership(Eq(kVmConciergeInterface), _, _))
      .WillOnce(
          Invoke([](const std::string& service_name,
                    dbus::Bus::ServiceOwnershipOptions options,
                    dbus::Bus::OnOwnershipCallback on_ownership_callback) {
            std::move(on_ownership_callback)
                .Run(service_name, /*success=*/true);
          }));

  base::RunLoop loop;
  Service::CreateAndHost(
      mock_bus_.get(), -1, base::BindOnce(&FakeMmServiceFactory),
      base::BindLambdaForTesting([&](std::unique_ptr<Service> service) {
        EXPECT_TRUE(service);
        loop.Quit();
      }));
  loop.Run();
}

TEST_F(ServiceTest, InitializationFailureToOwnInterface) {
  EXPECT_CALL(*mock_bus_, RequestOwnership(Eq(kVmConciergeInterface), _, _))
      .WillOnce(
          Invoke([](const std::string& service_name,
                    dbus::Bus::ServiceOwnershipOptions options,
                    dbus::Bus::OnOwnershipCallback on_ownership_callback) {
            std::move(on_ownership_callback)
                .Run(service_name, /*success=*/false);
          }));

  base::RunLoop loop;
  Service::CreateAndHost(
      mock_bus_.get(), -1, base::BindOnce(&FakeMmServiceFactory),
      base::BindLambdaForTesting([&](std::unique_ptr<Service> service) {
        EXPECT_FALSE(service);
        loop.Quit();
      }));
  loop.Run();
}

TEST_F(ServiceTest, CreateDiskImageRejectsCustomMkfsOpts) {
  EXPECT_CALL(*mock_bus_, RequestOwnership(Eq(kVmConciergeInterface), _, _))
      .WillOnce(
          Invoke([](const std::string& service_name,
                    dbus::Bus::ServiceOwnershipOptions options,
                    dbus::Bus::OnOwnershipCallback on_ownership_callback) {
            std::move(on_ownership_callback)
                .Run(service_name, /*success=*/true);
          }));

  base::RunLoop loop;
  Service::CreateAndHost(
      mock_bus_.get(), -1, base::BindOnce(&FakeMmServiceFactory),
      base::BindLambdaForTesting([&](std::unique_ptr<Service> service) {
        ASSERT_TRUE(service);

        CreateDiskImageRequest request;
        request.set_cryptohome_id("0123456789abcdef0123456789abcdef01234567");
        request.set_vm_name("test_vm");
        request.set_image_type(DISK_IMAGE_RAW);
        request.set_filesystem_type(FilesystemType::EXT4);
        request.add_mkfs_opts("-Ocasefold");

        CreateDiskImageResponse response =
            service->CreateDiskImageInternal(request, base::ScopedFD());
        EXPECT_EQ(response.status(), DISK_STATUS_FAILED);
        EXPECT_EQ(response.failure_reason(),
                  "Custom mkfs_opts and tune2fs_opts are not supported");

        loop.Quit();
      }));
  loop.Run();
}

TEST_F(ServiceTest, CreateDiskImageRejectsCustomTune2fsOpts) {
  EXPECT_CALL(*mock_bus_, RequestOwnership(Eq(kVmConciergeInterface), _, _))
      .WillOnce(
          Invoke([](const std::string& service_name,
                    dbus::Bus::ServiceOwnershipOptions options,
                    dbus::Bus::OnOwnershipCallback on_ownership_callback) {
            std::move(on_ownership_callback)
                .Run(service_name, /*success=*/true);
          }));

  base::RunLoop loop;
  Service::CreateAndHost(
      mock_bus_.get(), -1, base::BindOnce(&FakeMmServiceFactory),
      base::BindLambdaForTesting([&](std::unique_ptr<Service> service) {
        ASSERT_TRUE(service);

        CreateDiskImageRequest request;
        request.set_cryptohome_id("0123456789abcdef0123456789abcdef01234567");
        request.set_vm_name("test_vm");
        request.set_image_type(DISK_IMAGE_RAW);
        request.set_filesystem_type(FilesystemType::EXT4);
        request.add_tune2fs_opts("-Ocasefold");

        CreateDiskImageResponse response =
            service->CreateDiskImageInternal(request, base::ScopedFD());
        EXPECT_EQ(response.status(), DISK_STATUS_FAILED);
        EXPECT_EQ(response.failure_reason(),
                  "Custom mkfs_opts and tune2fs_opts are not supported");

        loop.Quit();
      }));
  loop.Run();
}

// Verifies vm_cicerone D-Bus notifications: NotifyCiceroneOfVmStarted waits for
// completion, and stop notifications skip ARCVM while still notifying Termina.
TEST_F(ServiceTest, CiceroneNotifications) {
  std::vector<std::string> cicerone_calls;
  EXPECT_CALL(*mock_proxy_, CallMethodAndBlock(_, _))
      .WillRepeatedly(Invoke([&](dbus::MethodCall* call, int) {
        if (call->GetInterface() == cicerone::kVmCiceroneInterface) {
          cicerone_calls.push_back(call->GetMember());
        }
        return base::unexpected(dbus::Error("test.error", "test error"));
      }));
  EXPECT_CALL(*mock_bus_, RequestOwnership(Eq(kVmConciergeInterface), _, _))
      .WillOnce([](const std::string& name, auto, auto cb) {
        std::move(cb).Run(name, /*success=*/true);
      });

  base::RunLoop loop;
  Service::CreateAndHost(
      mock_bus_.get(), -1, base::BindOnce(&FakeMmServiceFactory),
      base::BindLambdaForTesting([&](std::unique_ptr<Service> service) {
        ASSERT_TRUE(service);
        const VmId vm_id("owner", "test_vm");

        // NotifyCiceroneOfVmStarted must complete before returning.
        service->NotifyCiceroneOfVmStarted(vm_id, /*cid=*/33, /*pid=*/1234,
                                           /*vm_token=*/"",
                                           apps::VmType::TERMINA);
        EXPECT_THAT(cicerone_calls,
                    testing::ElementsAre(cicerone::kNotifyVmStartedMethod));
        cicerone_calls.clear();

        // Stopping ARCVM must not call vm_cicerone.
        VmBaseImpl::Info info{.cid = 32, .type = apps::VmType::ARCVM};
        service->NotifyVmStopping(vm_id, info);
        service->NotifyVmStopped(vm_id, info, VM_EXITED);
        PostTaskAndWait(task_runner_, base::DoNothing());
        EXPECT_TRUE(cicerone_calls.empty());

        // Stopping Termina must still send both notifications.
        info.type = apps::VmType::TERMINA;
        service->NotifyVmStopping(vm_id, info);
        service->NotifyVmStopped(vm_id, info, VM_EXITED);
        PostTaskAndWait(task_runner_, base::DoNothing());
        EXPECT_THAT(cicerone_calls,
                    testing::ElementsAre(cicerone::kNotifyVmStoppingMethod,
                                         cicerone::kNotifyVmStoppedMethod));
        loop.Quit();
      }));
  loop.Run();
}

TEST(ServiceInternalTest, TestCreateImageSpecFromFds) {
  google::protobuf::RepeatedField<int> fds;
  fds.Add(StartVmRequest_FdType_KERNEL);
  fds.Add(StartVmRequest_FdType_ROOTFS);
  int kernel_pipe[2], rootfs_pipe[2];
  ASSERT_EQ(0, pipe(kernel_pipe));
  ASSERT_EQ(0, pipe(rootfs_pipe));
  std::vector<base::ScopedFD> file_handles;
  file_handles.push_back(base::ScopedFD(kernel_pipe[0]));
  file_handles.push_back(base::ScopedFD(rootfs_pipe[0]));
  base::ScopedFD deleter1(kernel_pipe[1]);
  base::ScopedFD deleter2(rootfs_pipe[1]);

  base::expected<VMImageSpec, std::string> image_spec =
      internal::CreateImageSpecFromFds(fds, file_handles);
  ASSERT_EQ(7, write(kernel_pipe[1], "kernel", 7));
  ASSERT_EQ(7, write(rootfs_pipe[1], "rootfs", 7));
  char buf[7];
  ASSERT_TRUE(image_spec.has_value());
  ASSERT_TRUE(image_spec->kernel.is_valid());
  ASSERT_TRUE(image_spec->rootfs.is_valid());
  EXPECT_NE(fcntl(image_spec->kernel.get(), F_GETFD) & FD_CLOEXEC, 0);
  EXPECT_NE(fcntl(image_spec->rootfs.get(), F_GETFD) & FD_CLOEXEC, 0);
  ASSERT_EQ(7, read(image_spec->kernel.get(), buf, 7));
  EXPECT_STREQ(buf, "kernel");
  ASSERT_EQ(7, read(image_spec->rootfs.get(), buf, 7));
  EXPECT_STREQ(buf, "rootfs");
}

TEST(ServiceInternalTest, TestCreateImageSpecFromFds_InvalidFd) {
  google::protobuf::RepeatedField<int> fds;
  fds.Add(StartVmRequest_FdType_KERNEL);
  std::vector<base::ScopedFD> file_handles;
  file_handles.push_back(base::ScopedFD(-1));

  base::expected<VMImageSpec, std::string> image_spec =
      internal::CreateImageSpecFromFds(fds, file_handles);
  EXPECT_FALSE(image_spec.has_value());
  EXPECT_FALSE(image_spec.error().empty());
}

TEST(ServiceInternalTest, TestCreateImageSpecFromFds_SizeMismatch) {
  google::protobuf::RepeatedField<int> fds;
  fds.Add(StartVmRequest_FdType_KERNEL);
  std::vector<base::ScopedFD> file_handles;

  base::expected<VMImageSpec, std::string> image_spec =
      internal::CreateImageSpecFromFds(fds, file_handles);
  EXPECT_FALSE(image_spec.has_value());
  EXPECT_FALSE(image_spec.error().empty());
}

TEST_F(ServiceTest, MountAndUnmountBackupPreconditions) {
  EXPECT_CALL(*mock_bus_, RequestOwnership(Eq(kVmConciergeInterface), _, _))
      .WillOnce([](const std::string& name, auto, auto cb) {
        std::move(cb).Run(name, /*success=*/true);
      });

  base::RunLoop loop;
  Service::CreateAndHost(
      mock_bus_.get(), -1, base::BindOnce(&FakeMmServiceFactory),
      base::BindLambdaForTesting([&](std::unique_ptr<Service> service) {
        ASSERT_TRUE(service);

        MountBackupRequest mount_req;
        MountBackupResponse mount_resp =
            service->MountBackupInternal(mount_req, base::ScopedFD());
        EXPECT_FALSE(mount_resp.success());
        EXPECT_EQ(mount_resp.failure_reason(), "Empty or malformed owner ID");

        mount_req.set_owner_id("0123456789abcdef0123456789abcdef01234567");
        mount_req.set_vm_name("termina");
        mount_resp = service->MountBackupInternal(mount_req, base::ScopedFD());
        EXPECT_FALSE(mount_resp.success());
        EXPECT_EQ(mount_resp.failure_reason(), "VM termina is not running");

        UnmountBackupRequest unmount_req;
        unmount_req.set_owner_id("0123456789abcdef0123456789abcdef01234567");
        unmount_req.set_vm_name("termina");
        SuccessFailureResponse unmount_resp =
            service->UnmountBackupInternal(unmount_req);
        EXPECT_FALSE(unmount_resp.success());
        EXPECT_EQ(unmount_resp.failure_reason(), "VM termina is not running");

        loop.Quit();
      }));
  loop.Run();
}

}  // namespace vm_tools::concierge
