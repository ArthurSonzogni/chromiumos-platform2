// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "hermes/tools/lpa_verify/report.h"

#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

#include <base/strings/stringprintf.h>

namespace hermes::tools {

void PrintStepResult(const StepResult& result) {
  switch (result.status) {
    case StepStatus::kPass:
      std::cout << "[PASS] " << std::left << std::setw(48) << result.name
                << " (" << std::right << std::setw(5) << result.elapsed_ms
                << " ms) " << result.actual << "\n"
                << std::flush;
      break;
    case StepStatus::kFail:
      std::cout << "[FAIL] " << std::left << std::setw(48) << result.name
                << " (" << std::right << std::setw(5) << result.elapsed_ms
                << " ms)\n"
                << "       WHY     : " << result.reason << "\n"
                << "       EXPECTED: " << result.expected << "\n"
                << "       ACTUAL  : " << result.actual << "\n"
                << std::flush;
      break;
    case StepStatus::kSkip:
      std::cout << "[SKIP] " << std::left << std::setw(48) << result.name
                << " (    0 ms) " << result.reason << "\n"
                << std::flush;
      break;
  }
}

void PrintPassScorecard(const PassSnapshot& pass) {
  std::cout << "-------------------------------------------------------------"
               "-------------------\n";
  std::cout << "Pass Summary (sgp22_v25="
            << (pass.sgp22_v25_enabled ? "true" : "false")
            << "): PASS=" << pass.PassCount() << " FAIL=" << pass.FailCount()
            << " SKIP=" << pass.SkipCount() << "\n";
}

void PrintFinalSummary(const std::vector<PassSnapshot>& completed_passes) {
  if (completed_passes.size() == 2 && !completed_passes[0].sgp22_v25_enabled &&
      completed_passes[1].sgp22_v25_enabled) {
    const PassSnapshot& legacy = completed_passes[0];
    const PassSnapshot& v25 = completed_passes[1];
    std::cout << "\n==========================================================="
                 "=====================\n";
    std::cout << "LEGACY (sgp22_v25=false) vs SGP.22 v2.5 (sgp22_v25=true) "
                 "COMPARISON\n";
    std::cout << "============================================================="
                 "===================\n";
    auto row = [](const std::string& label, const std::string& a,
                  const std::string& b) {
      std::cout << "  " << std::left << std::setw(26) << label << " | "
                << std::setw(32) << a << " | " << b << "\n";
    };
    row("Field", "Legacy (v25=false)", "SGP.22 v2.5 (v25=true)");
    row("--------------------------", "--------------------------------",
        "--------------------------------");
    row("Initial spec_version", legacy.initial_spec_version,
        v25.initial_spec_version);
    if (!legacy.eid.empty() || !v25.eid.empty()) {
      row("EID", legacy.eid, v25.eid);
    }
    if (!legacy.euicc_info1_spec_version.empty() ||
        !v25.euicc_info1_spec_version.empty()) {
      row("EUICCInfo1 spec_version", legacy.euicc_info1_spec_version,
          v25.euicc_info1_spec_version);
    }
    if (!legacy.utran_rel.empty() || !v25.utran_rel.empty()) {
      row("UTRAN / EUTRAN release",
          legacy.utran_rel + " / " + legacy.eutran_rel,
          v25.utran_rel + " / " + v25.eutran_rel);
      row("5G NR (EPC/5GC/EUTRAN5GC)",
          legacy.nr_epc_rel + "/" + legacy.nr_5gc_rel + "/" +
              legacy.eutran_5gc_rel,
          v25.nr_epc_rel + "/" + v25.nr_5gc_rel + "/" + v25.eutran_5gc_rel);
    }
    row("X-Admin-Protocol header", legacy.expected_admin_protocol,
        v25.expected_admin_protocol);
    if (legacy.profiles_ok || v25.profiles_ok) {
      row("Installed profiles",
          legacy.profiles_ok ? std::to_string(legacy.installed_iccids.size())
                             : "<failed>",
          v25.profiles_ok ? std::to_string(v25.installed_iccids.size())
                          : "<failed>");
      if (legacy.profiles_ok && v25.profiles_ok) {
        row("Profile ICCID parity",
            legacy.installed_iccids == v25.installed_iccids ? "IDENTICAL"
                                                            : "DIFFERS!",
            "");
      }
    }
    if (legacy.rat_ok || v25.rat_ok) {
      auto format_rat = [](const PassSnapshot& p) {
        return p.rat_ok
                   ? base::StringPrintf("%s (%zu rules, %zu B)",
                                        p.rat_der_valid ? "valid" : "invalid",
                                        p.rat_rule_count, p.rat_raw_bytes)
                   : std::string("<failed>");
      };
      row("ES10b.GetRAT valid/rules", format_rat(legacy), format_rat(v25));
    }
    row("Scorecard (PASS/FAIL/SKIP)",
        base::StringPrintf("%d/%d/%d", legacy.PassCount(), legacy.FailCount(),
                           legacy.SkipCount()),
        base::StringPrintf("%d/%d/%d", v25.PassCount(), v25.FailCount(),
                           v25.SkipCount()));
  }

  int total_pass = 0;
  int total_fail = 0;
  int total_skip = 0;
  for (const auto& p : completed_passes) {
    total_pass += p.PassCount();
    total_fail += p.FailCount();
    total_skip += p.SkipCount();
  }

  std::cout << "\n============================================================="
               "===================\n";
  std::cout << "OVERALL RESULT: " << (total_fail == 0 ? "PASS" : "FAIL") << " ("
            << total_pass << " passed, " << total_fail << " failed, "
            << total_skip << " skipped across " << completed_passes.size()
            << " pass" << (completed_passes.size() == 1 ? "" : "es") << ")\n";
  if (total_fail > 0) {
    std::cout << "-----------------------------------------------------------"
                 "---------------------\n";
    std::cout << "FAILURES DETAIL:\n";
    int idx = 1;
    for (const auto& p : completed_passes) {
      for (const auto& s : p.steps) {
        if (s.status != StepStatus::kFail) {
          continue;
        }
        std::cout << "  " << idx++
                  << ". [sgp22_v25=" << (p.sgp22_v25_enabled ? "true" : "false")
                  << "] " << s.name << "\n"
                  << "     WHY     : " << s.reason << "\n"
                  << "     EXPECTED: " << s.expected << "\n"
                  << "     ACTUAL  : " << s.actual << "\n";
      }
    }
  }
  std::cout << "==============================================================="
               "=================\n"
            << std::flush;
}

}  // namespace hermes::tools
