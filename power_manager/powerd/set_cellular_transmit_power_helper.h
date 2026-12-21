// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef POWER_MANAGER_POWERD_SET_CELLULAR_TRANSMIT_POWER_HELPER_H_
#define POWER_MANAGER_POWERD_SET_CELLULAR_TRANSMIT_POWER_HELPER_H_

#include <cstdint>

#include <base/files/file_path.h>

#include "power_manager/common/prefs.h"
#include "power_manager/powerd/system/gpio.h"

namespace power_manager {

// Returns the cellular modem dynamic power reduction (DPR) GPIO number from
// kSetCellularTransmitPowerDprGpioPref in |prefs|, or -1 if the pref is unset,
// not a number, <= 0 (GPIO-based DPR disabled) or too large.
int32_t GetCellularDprGpio(PrefsInterface* prefs);

// Sets the cellular modem DPR GPIO from |prefs|. The DPR pin on an M.2 modem
// module is an active low signal that reduces the radio transmit power: if
// |low_power| is true, it is asserted (writes "low"); otherwise it is
// deasserted (writes "high"). Tests can pass a fake |sysfs_gpio_root|. Returns
// true on success.
bool SetCellularDprGpio(PrefsInterface* prefs,
                        bool low_power,
                        const base::FilePath& sysfs_gpio_root =
                            base::FilePath(system::kDefaultSysfsGpioRoot));

}  // namespace power_manager

#endif  // POWER_MANAGER_POWERD_SET_CELLULAR_TRANSMIT_POWER_HELPER_H_
