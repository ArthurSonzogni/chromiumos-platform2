// Copyright 2022 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "init/process_killer/process_killer.h"

#include <memory>
#include <string>
#include <vector>

#include <base/files/file_util.h>
#include <base/files/scoped_temp_dir.h>
#include <base/strings/string_number_conversions.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <init/process_killer/fake_process_manager.h>
#include <init/process_killer/process.h>
#include <init/process_killer/process_manager.h>

namespace init {

ActiveProcess GetInitProcess(pid_t pid, const std::string& comm) {
  return ActiveProcess(pid, true, comm,
                       {{base::FilePath("/"), std::string("/dev/sda3")}},
                       {{base::FilePath("/sbin/chromeos_startup")}});
}

ActiveProcess GetInitProcessWithLog(pid_t pid, const std::string& comm) {
  return ActiveProcess(pid, true, comm,
                       {{base::FilePath("/"), std::string("/dev/sda3")}},
                       {{base::FilePath("/var/log/init.log")}});
}

ActiveProcess GetEncstatefulProcess(pid_t pid,
                                    const std::string& comm,
                                    bool root_ns) {
  return ActiveProcess(
      pid, root_ns, comm,
      {{base::FilePath("/var"), std::string("/dev/mapper/encstateful")}},
      {{base::FilePath("/var/log/foo")}});
}

ActiveProcess GetEncstatefulProcessNoFilesOpen(pid_t pid,
                                               const std::string& comm,
                                               bool root_ns) {
  return ActiveProcess(
      pid, root_ns, comm,
      {{base::FilePath("/var"), std::string("/dev/mapper/encstateful")}},
      {{base::FilePath("/sbin/mount-encrypted")}});
}

ActiveProcess GetCryptohomeProcess(pid_t pid,
                                   const std::string& comm,
                                   bool root_ns) {
  return ActiveProcess(pid, root_ns, comm,
                       {{base::FilePath("/home/chronos/user"),
                         std::string("/dev/mapper/dmcrypt-foo-data")}},
                       {{base::FilePath("/home/chronos/user/foo")}});
}

ActiveProcess GetUsrLocalProcess(pid_t pid,
                                 const std::string& comm,
                                 bool root_ns) {
  return ActiveProcess(pid, root_ns, comm, {{}},
                       {{base::FilePath("/usr/local/foo")}});
}

ActiveProcess GetMetadataPartitionProcess(pid_t pid,
                                          const std::string& comm,
                                          bool root_ns) {
  return ActiveProcess(
      pid, root_ns, comm,
      {{base::FilePath("/mnt/chromeos_metadata_partition"),
        std::string("/dev/mmcblk0p1")}},
      {{base::FilePath("/mnt/chromeos_metadata_partition/foo")}});
}

TEST(ProcessKiller, SessionIrrelevantProcessTest) {
  std::unique_ptr<FakeProcessManager> pm =
      std::make_unique<FakeProcessManager>();
  FakeProcessManager* fake_pm = pm.get();
  fake_pm->SetProcessListForTesting({GetInitProcess(1, "init")});

  std::unique_ptr<ProcessKiller> process_killer =
      std::make_unique<ProcessKiller>(true /*session*/, false /*shutdown*/,
                                      "" /*mount_filter*/);
  process_killer->SetProcessManagerForTesting(std::move(pm));
  process_killer->KillProcesses(true, true);

  EXPECT_EQ(fake_pm->GetProcessList(true, true).size(), 1);
}

TEST(ProcessKiller, ShutdownIrrelevantProcessTest) {
  std::unique_ptr<FakeProcessManager> pm =
      std::make_unique<FakeProcessManager>();
  FakeProcessManager* fake_pm = pm.get();
  fake_pm->SetProcessListForTesting({GetInitProcess(1, "init")});

  std::unique_ptr<ProcessKiller> process_killer =
      std::make_unique<ProcessKiller>(false /*session*/, true /*shutdown*/,
                                      "" /*mount_filter*/);
  process_killer->SetProcessManagerForTesting(std::move(pm));
  process_killer->KillProcesses(true, true);

  EXPECT_EQ(fake_pm->GetProcessList(true, true).size(), 1);
}

TEST(ProcessKiller, DontKillInitTest) {
  std::unique_ptr<FakeProcessManager> pm =
      std::make_unique<FakeProcessManager>();
  FakeProcessManager* fake_pm = pm.get();
  fake_pm->SetProcessListForTesting({GetInitProcessWithLog(1, "init")});

  std::unique_ptr<ProcessKiller> process_killer =
      std::make_unique<ProcessKiller>(false /*session*/, true /*shutdown*/,
                                      "" /*mount_filter*/);
  process_killer->SetProcessManagerForTesting(std::move(pm));
  process_killer->KillProcesses(true, false);

  EXPECT_EQ(fake_pm->GetProcessList(true, true).size(), 1);
}

TEST(ProcessKiller, SessionFileOpenTest) {
  std::unique_ptr<FakeProcessManager> pm =
      std::make_unique<FakeProcessManager>();
  FakeProcessManager* fake_pm = pm.get();
  fake_pm->SetProcessListForTesting({GetCryptohomeProcess(5, "chrome", false)});

  std::unique_ptr<ProcessKiller> process_killer =
      std::make_unique<ProcessKiller>(true /*session*/, false /*shutdown*/,
                                      "" /*mount_filter*/);
  process_killer->SetProcessManagerForTesting(std::move(pm));
  process_killer->KillProcesses(true, false);

  EXPECT_EQ(fake_pm->GetProcessList(true, true).size(), 0);
}

TEST(ProcessKiller, SessionMountOpenTest) {
  std::unique_ptr<FakeProcessManager> pm =
      std::make_unique<FakeProcessManager>();
  FakeProcessManager* fake_pm = pm.get();
  fake_pm->SetProcessListForTesting({GetCryptohomeProcess(5, "chrome", false)});

  std::unique_ptr<ProcessKiller> process_killer =
      std::make_unique<ProcessKiller>(true /*session*/, false /*shutdown*/,
                                      "" /*mount_filter*/);
  process_killer->SetProcessManagerForTesting(std::move(pm));
  process_killer->KillProcesses(false, true);

  EXPECT_EQ(fake_pm->GetProcessList(true, true).size(), 0);
}

TEST(ProcessKiller, ShutdownFileOpenTest) {
  std::unique_ptr<FakeProcessManager> pm =
      std::make_unique<FakeProcessManager>();
  FakeProcessManager* fake_pm = pm.get();
  fake_pm->SetProcessListForTesting(
      {GetEncstatefulProcess(7, "dlcservice", false)});

  std::unique_ptr<ProcessKiller> process_killer =
      std::make_unique<ProcessKiller>(false /*session*/, true /*shutdown*/,
                                      "" /*mount_filter*/);
  process_killer->SetProcessManagerForTesting(std::move(pm));
  process_killer->KillProcesses(true, false);

  EXPECT_EQ(fake_pm->GetProcessList(true, true).size(), 0);
}

TEST(ProcessKiller, ShutdownMountOpenTest) {
  std::unique_ptr<FakeProcessManager> pm =
      std::make_unique<FakeProcessManager>();
  FakeProcessManager* fake_pm = pm.get();
  fake_pm->SetProcessListForTesting(
      {GetEncstatefulProcessNoFilesOpen(7, "dlcservice", false)});

  std::unique_ptr<ProcessKiller> process_killer =
      std::make_unique<ProcessKiller>(false /*session*/, true /*shutdown*/,
                                      "" /*mount_filter*/);
  process_killer->SetProcessManagerForTesting(std::move(pm));
  process_killer->KillProcesses(false, true);

  EXPECT_EQ(fake_pm->GetProcessList(true, true).size(), 0);
}

TEST(ProcessKiller, ShutdownFileAndMountOpenTest) {
  std::unique_ptr<FakeProcessManager> pm =
      std::make_unique<FakeProcessManager>();
  FakeProcessManager* fake_pm = pm.get();
  fake_pm->SetProcessListForTesting(
      {GetEncstatefulProcess(7, "dlcservice", false)});

  std::unique_ptr<ProcessKiller> process_killer =
      std::make_unique<ProcessKiller>(false /*session*/, true /*shutdown*/,
                                      "" /*mount_filter*/);
  process_killer->SetProcessManagerForTesting(std::move(pm));
  process_killer->KillProcesses(true, true);

  EXPECT_EQ(fake_pm->GetProcessList(true, true).size(), 0);
}

TEST(ProcessKiller, ShutdownFileOnUsrLocalOpenTest) {
  std::unique_ptr<FakeProcessManager> pm =
      std::make_unique<FakeProcessManager>();
  FakeProcessManager* fake_pm = pm.get();
  fake_pm->SetProcessListForTesting(
      {GetUsrLocalProcess(7, "node_exporter", true)});

  std::unique_ptr<ProcessKiller> process_killer =
      std::make_unique<ProcessKiller>(false /*session*/, true /*shutdown*/,
                                      "" /*mount_filter*/);
  process_killer->SetProcessManagerForTesting(std::move(pm));
  process_killer->KillProcesses(true, true);

  EXPECT_EQ(fake_pm->GetProcessList(true, true).size(), 0);
}

TEST(ProcessKiller, MountFilterTest) {
  std::unique_ptr<FakeProcessManager> pm =
      std::make_unique<FakeProcessManager>();
  FakeProcessManager* fake_pm = pm.get();
  fake_pm->SetProcessListForTesting(
      {GetUsrLocalProcess(7, "dlcservice", true)});

  std::unique_ptr<ProcessKiller> process_killer =
      std::make_unique<ProcessKiller>(
          false /*session*/, false /*shutdown*/,
          "[\"/usr/local/foo\", \"/usr/local/bar\"]" /*mount_filter*/);
  process_killer->SetProcessManagerForTesting(std::move(pm));
  process_killer->KillProcesses(true, false);

  EXPECT_EQ(fake_pm->GetProcessList(true, true).size(), 0);
}

TEST(ProcessKiller, MetadataPartitionFileOpenTest) {
  std::unique_ptr<FakeProcessManager> pm =
      std::make_unique<FakeProcessManager>();
  FakeProcessManager* fake_pm = pm.get();
  fake_pm->SetProcessListForTesting(
      {GetMetadataPartitionProcess(7, "dlcservice", true)});

  std::unique_ptr<ProcessKiller> process_killer =
      std::make_unique<ProcessKiller>(false /*session*/, true /*shutdown*/,
                                      "" /*mount_filter*/);
  process_killer->SetProcessManagerForTesting(std::move(pm));
  process_killer->KillProcesses(true, true);

  EXPECT_EQ(fake_pm->GetProcessList(true, true).size(), 0);
}

TEST(ProcessKiller, DontKillSelfTest) {
  std::unique_ptr<FakeProcessManager> pm =
      std::make_unique<FakeProcessManager>();
  FakeProcessManager* fake_pm = pm.get();
  fake_pm->SetCurrentPidForTesting(42);
  fake_pm->SetProcessListForTesting(
      {GetEncstatefulProcess(7, "other", false),
       GetEncstatefulProcess(42, "clobber-state", false)});

  std::unique_ptr<ProcessKiller> process_killer =
      std::make_unique<ProcessKiller>(false /*session*/, true /*shutdown*/,
                                      "" /*mount_filter*/);
  process_killer->SetProcessManagerForTesting(std::move(pm));
  process_killer->KillProcesses(true, true);

  std::vector<ActiveProcess> remaining = fake_pm->GetProcessList(true, true);
  ASSERT_EQ(remaining.size(), 1);
  EXPECT_EQ(remaining[0].GetPid(), 42);
}

TEST(ProcessKiller, ShutdownDefaultKeyEncryptedMountTest) {
  std::unique_ptr<FakeProcessManager> pm =
      std::make_unique<FakeProcessManager>();
  FakeProcessManager* fake_pm = pm.get();
  fake_pm->SetProcessListForTesting(
      {ActiveProcess(7, false, "usb_bouncer",
                     {{base::FilePath("/mnt/stateful_partition"),
                       std::string("/dev/mapper/defaultkey_encrypted")}},
                     {})});

  std::unique_ptr<ProcessKiller> process_killer =
      std::make_unique<ProcessKiller>(false /*session*/, true /*shutdown*/,
                                      "" /*mount_filter*/);
  process_killer->SetProcessManagerForTesting(std::move(pm));
  process_killer->KillProcesses(false, true);

  EXPECT_EQ(fake_pm->GetProcessList(true, true).size(), 0);
}

TEST(ProcessKiller, ShutdownLvmUnencryptedMountTest) {
  std::unique_ptr<FakeProcessManager> pm =
      std::make_unique<FakeProcessManager>();
  FakeProcessManager* fake_pm = pm.get();
  fake_pm->SetProcessListForTesting(
      {ActiveProcess(7, false, "usb_bouncer",
                     {{base::FilePath("/mnt/stateful_partition"),
                       std::string("/dev/0123456789ABCDEF/unencrypted")}},
                     {}),
       ActiveProcess(
           8, false, "usb_bouncer_mapper",
           {{base::FilePath("/mnt/stateful_partition"),
             std::string("/dev/mapper/0123456789GHJKLM-unencrypted")}},
           {}),
       ActiveProcess(9, false, "other_daemon",
                     {{base::FilePath("/mnt/other"),
                       std::string("/dev/mapper/other-volume")}},
                     {}),
       ActiveProcess(10, false, "other_lv",
                     {{base::FilePath("/mnt/other"),
                       std::string("/dev/0123456789ABCDEF/other")}},
                     {})});

  std::unique_ptr<ProcessKiller> process_killer =
      std::make_unique<ProcessKiller>(false /*session*/, true /*shutdown*/,
                                      "" /*mount_filter*/);
  process_killer->SetProcessManagerForTesting(std::move(pm));
  process_killer->KillProcesses(false, true);

  std::vector<ActiveProcess> remaining = fake_pm->GetProcessList(true, true);
  ASSERT_EQ(remaining.size(), 2);
  EXPECT_EQ(remaining[0].GetPid(), 9);
  EXPECT_EQ(remaining[1].GetPid(), 10);
}

TEST(ProcessKiller, ShutdownPartitionAnchorTest) {
  std::unique_ptr<FakeProcessManager> pm =
      std::make_unique<FakeProcessManager>();
  FakeProcessManager* fake_pm = pm.get();
  fake_pm->SetProcessListForTesting(
      {ActiveProcess(7, false, "p1",
                     {{base::FilePath("/mnt/stateful_partition"),
                       std::string("/dev/mmcblk0p1")}},
                     {}),
       ActiveProcess(8, false, "p11",
                     {{base::FilePath("/mnt/chromeos_metadata_partition"),
                       std::string("/dev/mmcblk0p11")}},
                     {}),
       ActiveProcess(9, false, "nvme_p1",
                     {{base::FilePath("/mnt/stateful_partition"),
                       std::string("/dev/nvme0n1p1")}},
                     {}),
       ActiveProcess(10, false, "nvme_p11",
                     {{base::FilePath("/mnt/chromeos_metadata_partition"),
                       std::string("/dev/nvme0n1p11")}},
                     {}),
       ActiveProcess(11, false, "sd_p1",
                     {{base::FilePath("/mnt/stateful_partition"),
                       std::string("/dev/sda1")}},
                     {}),
       ActiveProcess(12, false, "sd_p11",
                     {{base::FilePath("/mnt/chromeos_metadata_partition"),
                       std::string("/dev/sda11")}},
                     {}),
       ActiveProcess(13, false, "efi_nvme",
                     {{base::FilePath("/efi"), std::string("/dev/nvme0n1p12")}},
                     {}),
       ActiveProcess(14, false, "efi_mmc",
                     {{base::FilePath("/efi"), std::string("/dev/mmcblk0p12")}},
                     {}),
       ActiveProcess(15, false, "efi_sd",
                     {{base::FilePath("/efi"), std::string("/dev/sda12")}}, {}),
       ActiveProcess(16, false, "rootfs_mmc",
                     {{base::FilePath("/"), std::string("/dev/mmcblk0p3")}},
                     {})});

  std::unique_ptr<ProcessKiller> process_killer =
      std::make_unique<ProcessKiller>(false /*session*/, true /*shutdown*/,
                                      "" /*mount_filter*/);
  process_killer->SetProcessManagerForTesting(std::move(pm));
  process_killer->KillProcesses(false, true);

  std::vector<ActiveProcess> remaining = fake_pm->GetProcessList(true, true);
  ASSERT_EQ(remaining.size(), 4);
  EXPECT_EQ(remaining[0].GetPid(), 13);
  EXPECT_EQ(remaining[1].GetPid(), 14);
  EXPECT_EQ(remaining[2].GetPid(), 15);
  EXPECT_EQ(remaining[3].GetPid(), 16);
}

}  // namespace init
