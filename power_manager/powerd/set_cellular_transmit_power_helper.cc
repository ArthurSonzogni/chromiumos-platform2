// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "power_manager/powerd/set_cellular_transmit_power_helper.h"

#include <cstdint>
#include <limits>

#include <base/check.h>
#include <base/files/file_path.h>
#include <base/logging.h>

#include "power_manager/common/power_constants.h"
#include "power_manager/common/prefs.h"
#include "power_manager/powerd/system/gpio.h"

namespace power_manager {

int32_t GetCellularDprGpio(PrefsInterface* prefs) {
  DCHECK(prefs);

  int64_t gpio_number = 0;
  if (!prefs->GetInt64(kSetCellularTransmitPowerDprGpioPref, &gpio_number)) {
    LOG(ERROR) << "Pref " << kSetCellularTransmitPowerDprGpioPref
               << " is unset or not a number";
    return -1;
  }
  if (gpio_number <= 0 || gpio_number > std::numeric_limits<int32_t>::max()) {
    LOG(ERROR) << "Invalid cellular DPR GPIO number " << gpio_number;
    return -1;
  }
  return static_cast<int32_t>(gpio_number);
}

bool SetCellularDprGpio(PrefsInterface* prefs,
                        bool low_power,
                        const base::FilePath& sysfs_gpio_root) {
  const int32_t gpio_number = GetCellularDprGpio(prefs);
  if (gpio_number < 0) {
    return false;
  }

  system::Gpio gpio(static_cast<uint32_t>(gpio_number), /*active_high=*/false,
                    sysfs_gpio_root);
  return low_power ? gpio.Assert() : gpio.Deassert();
}

}  // namespace power_manager
