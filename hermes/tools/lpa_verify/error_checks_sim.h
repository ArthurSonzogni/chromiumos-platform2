// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef HERMES_TOOLS_LPA_VERIFY_ERROR_CHECKS_SIM_H_
#define HERMES_TOOLS_LPA_VERIFY_ERROR_CHECKS_SIM_H_

#include <string>
#include <vector>

#include "hermes/tools/lpa_verify/types.h"

namespace hermes::tools {

// Pure in-process SM-DP+ JSON/Base64/statusCodeData, ProfileInfo, RAT, and
// untrusted-input hardening checks backed by SimulatedSmdpClient.
std::vector<StepResult> RunSmdpAndParserErrorChecks(bool v25);

// Pure in-process BPP errorResult, malformed BPP zero-APDU rejection, and
// kClientAuthenticated CancelSession checks backed by SimulatedEuiccCard.
std::vector<StepResult> RunBppErrorAndCancelChecks(
    bool v25, const std::string& tls_certs_dir);

// Pure in-process Hermes LpaErrorToBrillo D-Bus error code non-collision
// checks.
void RunLpaErrorToBrilloChecks(ResultRecorder* recorder);

}  // namespace hermes::tools

#endif  // HERMES_TOOLS_LPA_VERIFY_ERROR_CHECKS_SIM_H_
