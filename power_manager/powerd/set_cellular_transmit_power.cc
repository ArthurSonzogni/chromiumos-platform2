// Copyright 2018 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// Helper program for setting radio transmit power of a cellular modem.

#include <stdlib.h>

#include <base/logging.h>
#include <brillo/flag_helper.h>
#include <brillo/syslog_logging.h>

#include "power_manager/powerd/system/gpio.h"

int main(int argc, char* argv[]) {
  // The dynamic power reduction (DPR) pin on a M.2 modem module is an active
  // low signal that controls the reduction of radio transmit power. It's
  // typically mapped to a GPIO on the AP, which can be controlled over sysfs.
  DEFINE_int32(gpio, -1,
               "GPIO number for the modem dynamic power reduction pin");
  DEFINE_bool(low, false, "Reduce transmit power");

  brillo::FlagHelper::Init(argc, argv, "Set cellular transmit power mode");
  brillo::InitLog(brillo::kLogToSyslog | brillo::kLogToStderrIfTty);

  if (FLAGS_gpio < 0) {
    LOG(ERROR) << "Invalid GPIO number: " << FLAGS_gpio;
    return EXIT_FAILURE;
  }

  power_manager::system::Gpio gpio(FLAGS_gpio, false /* active_high */);
  bool ok = FLAGS_low ? gpio.Assert() : gpio.Deassert();
  return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}
