// Copyright 2018 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// Helper program for setting radio transmit power of a cellular modem.

#include <stdlib.h>

#include <brillo/flag_helper.h>
#include <brillo/syslog_logging.h>

#include "power_manager/common/prefs.h"
#include "power_manager/powerd/set_cellular_transmit_power_helper.h"

int main(int argc, char* argv[]) {
  DEFINE_bool(low, false, "Reduce transmit power");

  brillo::FlagHelper::Init(argc, argv, "Set cellular transmit power mode");
  brillo::InitLog(brillo::kLogToSyslog | brillo::kLogToStderrIfTty);

  // This runs as root on behalf of powerd, so only read the DPR GPIO from the
  // read-only system image, not from prefs that powerd can write.
  power_manager::Prefs prefs;
  prefs.InitReadOnly(power_manager::Prefs::GetDefaultStaticSources());
  return power_manager::SetCellularDprGpio(&prefs, FLAGS_low) ? EXIT_SUCCESS
                                                              : EXIT_FAILURE;
}
