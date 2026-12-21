// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "power_manager/powerd/system/gpio.h"

#include <string>

#include <base/files/file_path.h>
#include <base/files/file_util.h>
#include <base/logging.h>
#include <base/strings/string_number_conversions.h>
#include <base/strings/string_util.h>
#include <base/strings/stringprintf.h>

namespace power_manager::system {

Gpio::Gpio(uint32_t gpio_number,
           bool active_high,
           const base::FilePath& sysfs_gpio_root)
    : gpio_number_(gpio_number),
      active_high_(active_high),
      sysfs_gpio_root_(sysfs_gpio_root) {}

bool Gpio::Assert() {
  return Set(active_high_);
}

bool Gpio::Deassert() {
  return Set(!active_high_);
}

bool Gpio::Export() {
  base::FilePath gpio_path = GetSysfsGpioPath();
  if (base::PathExists(gpio_path)) {
    return true;
  }

  base::FilePath export_file = sysfs_gpio_root_.Append("export");
  if (!base::PathExists(export_file)) {
    LOG(ERROR) << "File not found: " << export_file.value();
    return false;
  }

  std::string export_value = base::NumberToString(gpio_number_);
  if (!base::WriteFile(export_file, export_value)) {
    PLOG(ERROR) << "Could not write to " << export_file.value();
    return false;
  }

  if (!base::PathExists(gpio_path)) {
    LOG(ERROR) << "Could not export GPIO " << gpio_number_;
    return false;
  }

  return true;
}

bool Gpio::Set(bool value_high) {
  if (!Export()) {
    return false;
  }

  base::FilePath direction_file = GetSysfsGpioPath().Append("direction");
  std::string direction_value = value_high ? "high" : "low";
  if (!base::WriteFile(direction_file, direction_value)) {
    PLOG(ERROR) << "Could not write to " << direction_file.value();
    return false;
  }

  base::FilePath value_file = GetSysfsGpioPath().Append("value");
  std::string final_value;
  if (!base::ReadFileToString(value_file, &final_value)) {
    PLOG(ERROR) << "Could not read from " << value_file.value();
    return false;
  }

  base::TrimWhitespaceASCII(final_value, base::TRIM_ALL, &final_value);
  std::string expected_value = value_high ? "1" : "0";
  if (final_value != expected_value) {
    LOG(ERROR) << base::StringPrintf(
        "Could not set GPIO %u to %s (expected value %s, got %s)", gpio_number_,
        direction_value.c_str(), expected_value.c_str(), final_value.c_str());
    return false;
  }

  return true;
}

base::FilePath Gpio::GetSysfsGpioPath() const {
  return sysfs_gpio_root_.Append(base::StringPrintf("gpio%u", gpio_number_));
}

}  // namespace power_manager::system
