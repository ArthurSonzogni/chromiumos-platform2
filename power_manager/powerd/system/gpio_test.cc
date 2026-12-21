// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "power_manager/powerd/system/gpio.h"

#include <cstdint>
#include <string>

#include <base/check.h>
#include <base/files/file_path.h>
#include <base/files/file_util.h>
#include <base/files/scoped_temp_dir.h>
#include <brillo/files/file_util.h>
#include <gtest/gtest.h>

namespace power_manager::system {
namespace {

constexpr uint32_t kGpioNumber = 471;
constexpr char kGpioName[] = "gpio471";

class GpioTest : public ::testing::Test {
 public:
  void SetUp() override {
    ASSERT_TRUE(temp_dir_.CreateUniqueTempDir());
    sysfs_gpio_root_ = temp_dir_.GetPath();
    export_path_ = sysfs_gpio_root_.Append("export");
    ASSERT_TRUE(base::WriteFile(export_path_, ""));
  }

 protected:
  // Creates an already exported fake GPIO node. Real sysfs updates |value|
  // after a direction write; here it holds the value that the test expects
  // Gpio to read back.
  base::FilePath CreateFakeGpioNode(const std::string& value) {
    base::FilePath gpio_dir = sysfs_gpio_root_.Append(kGpioName);
    CHECK(base::CreateDirectory(gpio_dir));
    CHECK(base::WriteFile(gpio_dir.Append("direction"), "in"));
    CHECK(base::WriteFile(gpio_dir.Append("value"), value));
    return gpio_dir;
  }

  std::string ReadFileContents(const base::FilePath& path) const {
    std::string contents;
    CHECK(base::ReadFileToString(path, &contents));
    return contents;
  }

  base::ScopedTempDir temp_dir_;
  base::FilePath sysfs_gpio_root_;
  base::FilePath export_path_;
};

TEST_F(GpioTest, AssertActiveLow) {
  base::FilePath gpio_dir = CreateFakeGpioNode("0\n");
  Gpio gpio(kGpioNumber, /*active_high=*/false, sysfs_gpio_root_);

  EXPECT_TRUE(gpio.Assert());
  EXPECT_EQ("low", ReadFileContents(gpio_dir.Append("direction")));
  // The GPIO was already exported, so export must not be written.
  EXPECT_EQ("", ReadFileContents(export_path_));
}

TEST_F(GpioTest, DeassertActiveLow) {
  base::FilePath gpio_dir = CreateFakeGpioNode("1\n");
  Gpio gpio(kGpioNumber, /*active_high=*/false, sysfs_gpio_root_);

  EXPECT_TRUE(gpio.Deassert());
  EXPECT_EQ("high", ReadFileContents(gpio_dir.Append("direction")));
  EXPECT_EQ("", ReadFileContents(export_path_));
}

TEST_F(GpioTest, AssertActiveHigh) {
  base::FilePath gpio_dir = CreateFakeGpioNode("1\n");
  Gpio gpio(kGpioNumber, /*active_high=*/true, sysfs_gpio_root_);

  EXPECT_TRUE(gpio.Assert());
  EXPECT_EQ("high", ReadFileContents(gpio_dir.Append("direction")));
}

TEST_F(GpioTest, DeassertActiveHigh) {
  base::FilePath gpio_dir = CreateFakeGpioNode("0\n");
  Gpio gpio(kGpioNumber, /*active_high=*/true, sysfs_gpio_root_);

  EXPECT_TRUE(gpio.Deassert());
  EXPECT_EQ("low", ReadFileContents(gpio_dir.Append("direction")));
}

TEST_F(GpioTest, FailsOnAssertValueMismatch) {
  base::FilePath gpio_dir = CreateFakeGpioNode("1\n");
  Gpio gpio(kGpioNumber, /*active_high=*/false, sysfs_gpio_root_);

  EXPECT_FALSE(gpio.Assert());
  EXPECT_EQ("low", ReadFileContents(gpio_dir.Append("direction")));
}

TEST_F(GpioTest, FailsOnDeassertValueMismatch) {
  base::FilePath gpio_dir = CreateFakeGpioNode("0\n");
  Gpio gpio(kGpioNumber, /*active_high=*/false, sysfs_gpio_root_);

  EXPECT_FALSE(gpio.Deassert());
  EXPECT_EQ("high", ReadFileContents(gpio_dir.Append("direction")));
}

TEST_F(GpioTest, FailsAfterWritingExportWhenNodeDoesNotAppear) {
  Gpio gpio(kGpioNumber, /*active_high=*/false, sysfs_gpio_root_);

  // Without a kernel sysfs handler creating gpio471, Export() writes "471" to
  // export and then fails because gpio471 does not appear.
  EXPECT_FALSE(gpio.Assert());
  EXPECT_EQ("471", ReadFileContents(export_path_));
}

TEST_F(GpioTest, FailsWhenExportFileMissing) {
  ASSERT_TRUE(brillo::DeleteFile(export_path_));
  Gpio gpio(kGpioNumber, /*active_high=*/false, sysfs_gpio_root_);

  EXPECT_FALSE(gpio.Assert());
}

}  // namespace
}  // namespace power_manager::system
