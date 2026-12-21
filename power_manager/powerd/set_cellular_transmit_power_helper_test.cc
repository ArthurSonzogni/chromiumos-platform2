// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "power_manager/powerd/set_cellular_transmit_power_helper.h"

#include <cstdint>
#include <limits>
#include <string>

#include <base/files/file_path.h>
#include <base/files/file_util.h>
#include <base/files/scoped_temp_dir.h>
#include <gtest/gtest.h>

#include "power_manager/common/fake_prefs.h"
#include "power_manager/common/power_constants.h"

namespace power_manager {
namespace {

constexpr int32_t kGpioNumber = 471;
constexpr char kGpioName[] = "gpio471";

class SetCellularTransmitPowerHelperTest : public ::testing::Test {
 protected:
  FakePrefs prefs_;
};

TEST_F(SetCellularTransmitPowerHelperTest, GetGpioUnset) {
  EXPECT_EQ(-1, GetCellularDprGpio(&prefs_));
}

TEST_F(SetCellularTransmitPowerHelperTest, GetGpioValid) {
  prefs_.SetInt64(kSetCellularTransmitPowerDprGpioPref, kGpioNumber);
  EXPECT_EQ(kGpioNumber, GetCellularDprGpio(&prefs_));

  prefs_.SetInt64(kSetCellularTransmitPowerDprGpioPref,
                  std::numeric_limits<int32_t>::max());
  EXPECT_EQ(std::numeric_limits<int32_t>::max(), GetCellularDprGpio(&prefs_));
}

TEST_F(SetCellularTransmitPowerHelperTest, GetGpioRejectsInvalidNumbers) {
  for (int64_t invalid : {int64_t{0}, int64_t{-1},
                          int64_t{std::numeric_limits<int32_t>::max()} + 1}) {
    prefs_.SetInt64(kSetCellularTransmitPowerDprGpioPref, invalid);
    EXPECT_EQ(-1, GetCellularDprGpio(&prefs_))
        << "Expected rejection for " << invalid;
  }
}

// SetCellularDprGpio() drives the DPR GPIO active low: low transmit power
// writes "low" and high transmit power writes "high".
TEST_F(SetCellularTransmitPowerHelperTest, SetGpio) {
  base::ScopedTempDir sysfs_gpio_root;
  ASSERT_TRUE(sysfs_gpio_root.CreateUniqueTempDir());
  const base::FilePath gpio_dir = sysfs_gpio_root.GetPath().Append(kGpioName);
  ASSERT_TRUE(base::CreateDirectory(gpio_dir));
  prefs_.SetInt64(kSetCellularTransmitPowerDprGpioPref, kGpioNumber);
  std::string direction;

  // The value file holds what real sysfs would report after the write.
  ASSERT_TRUE(base::WriteFile(gpio_dir.Append("value"), "0"));
  EXPECT_TRUE(SetCellularDprGpio(&prefs_, /*low_power=*/true,
                                 sysfs_gpio_root.GetPath()));
  ASSERT_TRUE(base::ReadFileToString(gpio_dir.Append("direction"), &direction));
  EXPECT_EQ("low", direction);

  ASSERT_TRUE(base::WriteFile(gpio_dir.Append("value"), "1"));
  EXPECT_TRUE(SetCellularDprGpio(&prefs_, /*low_power=*/false,
                                 sysfs_gpio_root.GetPath()));
  ASSERT_TRUE(base::ReadFileToString(gpio_dir.Append("direction"), &direction));
  EXPECT_EQ("high", direction);
}

// SetCellularDprGpio() doesn't export any GPIO if the pref is unset or disables
// GPIO-based DPR.
TEST_F(SetCellularTransmitPowerHelperTest, SetGpioDoesNotExportWhenDisabled) {
  base::ScopedTempDir sysfs_gpio_root;
  ASSERT_TRUE(sysfs_gpio_root.CreateUniqueTempDir());
  const base::FilePath export_file = sysfs_gpio_root.GetPath().Append("export");
  ASSERT_TRUE(base::WriteFile(export_file, ""));

  EXPECT_FALSE(SetCellularDprGpio(&prefs_, /*low_power=*/true,
                                  sysfs_gpio_root.GetPath()));
  prefs_.SetInt64(kSetCellularTransmitPowerDprGpioPref, 0);
  EXPECT_FALSE(SetCellularDprGpio(&prefs_, /*low_power=*/true,
                                  sysfs_gpio_root.GetPath()));

  std::string contents;
  ASSERT_TRUE(base::ReadFileToString(export_file, &contents));
  EXPECT_EQ("", contents);
}

}  // namespace
}  // namespace power_manager
