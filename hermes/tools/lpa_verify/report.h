// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef HERMES_TOOLS_LPA_VERIFY_REPORT_H_
#define HERMES_TOOLS_LPA_VERIFY_REPORT_H_

#include <vector>

#include "hermes/tools/lpa_verify/types.h"

namespace hermes::tools {

void PrintStepResult(const StepResult& result);
void PrintPassScorecard(const PassSnapshot& pass);
void PrintFinalSummary(const std::vector<PassSnapshot>& completed_passes);

}  // namespace hermes::tools

#endif  // HERMES_TOOLS_LPA_VERIFY_REPORT_H_
