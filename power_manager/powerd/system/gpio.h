// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef POWER_MANAGER_POWERD_SYSTEM_GPIO_H_
#define POWER_MANAGER_POWERD_SYSTEM_GPIO_H_

#include <cstdint>

#include <base/files/file_path.h>

namespace power_manager::system {

// Default root path for sysfs GPIO entries.
inline constexpr char kDefaultSysfsGpioRoot[] = "/sys/class/gpio";

// Drives a GPIO line through the legacy sysfs GPIO interface.
class Gpio {
 public:
  // |gpio_number| is the GPIO number recognized by the kernel, which equals to
  // the base value of the GPIO chip plus an offset. |active_high| indicates if
  // the GPIO signal is active high or not. Tests can pass a fake
  // |sysfs_gpio_root|.
  Gpio(uint32_t gpio_number,
       bool active_high,
       const base::FilePath& sysfs_gpio_root =
           base::FilePath(kDefaultSysfsGpioRoot));
  Gpio(const Gpio&) = delete;
  Gpio& operator=(const Gpio&) = delete;

  ~Gpio() = default;

  // Asserts the GPIO signal. If |active_high_| is true, a value 1 is output to
  // the GPIO node. Otherwise, a value 0 is output. Returns true on success.
  bool Assert();

  // De-asserts the GPIO signal. If |active_high_| is true, a value 0 is output
  // to the GPIO node. Otherwise, a value 1 is output. Returns true on success.
  bool Deassert();

 private:
  // Exports the sysfs entry for the GPIO node so that the attributes for the
  // GPIO node can then be accessed through sysfs. It effectively does 'echo
  // ${gpio_number} > <sysfs_gpio_root>/export'. Returns true if the sysfs entry
  // has been successfully exported.
  bool Export();

  // Sets the value of the GPIO node to 1 if |value_high| is true, or 0
  // otherwise. Returns true if the value has been successfully set.
  bool Set(bool value_high);

  // Returns the sysfs path for the GPIO node, i.e.
  // <sysfs_gpio_root>/gpio${gpio_number}.
  base::FilePath GetSysfsGpioPath() const;

  const uint32_t gpio_number_;
  const bool active_high_;
  const base::FilePath sysfs_gpio_root_;
};

}  // namespace power_manager::system

#endif  // POWER_MANAGER_POWERD_SYSTEM_GPIO_H_
