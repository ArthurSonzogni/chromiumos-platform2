// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <cstddef>
#include <cstdint>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

#include <base/functional/bind.h>
#include <base/functional/callback.h>
#include <base/strings/string_number_conversions.h>
#include <base/strings/stringprintf.h>
#include <base/time/time.h>
#include <google-lpa/lpa/card/euicc_card.h>
#include <google-lpa/lpa/core/lpa.h>
#include <google-lpa/lpa/core/ppr_policy.h>
#include <google-lpa/lpa/data/constants.h>
#include <google-lpa/lpa/data/proto/euicc_info_1.pb.h>
#include <google-lpa/lpa/data/proto/euicc_information.pb.h>
#include <google-lpa/lpa/data/proto/notification_metadata.pb.h>
#include <google-lpa/lpa/data/proto/profile_info.pb.h>
#include <google-lpa/lpa/data/rat_der.h>

#include "hermes/euicc_event.h"
// hermes/modem.h references Logger without including hermes/logger.h.
#include "hermes/logger.h"
#include "hermes/modem.h"
#include "hermes/tools/lpa_verify/daemon.h"
#include "hermes/tools/lpa_verify/lpa_format.h"

namespace hermes::tools {
namespace {

constexpr char kTestEuiccCiPkid[] = "665A1433D67C1A2C5DB8B52C967F10A057BA5CB2";

}  // namespace

void LpaVerifyDaemon::EnqueueInitEuiccSteps() {
  steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepGetEuiccInfo1,
                                  weak_factory_.GetWeakPtr()));
  steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepSetTestMode,
                                  weak_factory_.GetWeakPtr(), config_.test_mode,
                                  "SetTestMode"));
}

void LpaVerifyDaemon::EnqueueEuiccCheckSteps() {
  steps_.push_back(
      base::BindOnce(&LpaVerifyDaemon::StepGetEid, weak_factory_.GetWeakPtr()));
  steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepGetEuiccInfo1,
                                  weak_factory_.GetWeakPtr()));
  steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepGetEuiccInformation,
                                  weak_factory_.GetWeakPtr()));
  steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepConfiguredAddresses,
                                  weak_factory_.GetWeakPtr()));
  steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepDeviceCapabilities,
                                  weak_factory_.GetWeakPtr()));
  steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepSetTestMode,
                                  weak_factory_.GetWeakPtr(), config_.test_mode,
                                  "SetTestMode"));
  steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepGetInstalledProfiles,
                                  weak_factory_.GetWeakPtr()));
  steps_.push_back(
      base::BindOnce(&LpaVerifyDaemon::StepGetRat, weak_factory_.GetWeakPtr()));
  steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepListNotifications,
                                  weak_factory_.GetWeakPtr()));
  if (config_.flush_notifications) {
    steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepSendNotifications,
                                    weak_factory_.GetWeakPtr(),
                                    "SendNotifications(euicc)"));
  }
}

void LpaVerifyDaemon::StepGetEid(base::OnceClosure done) {
  RunWithEuiccChannel(
      "GetEid", hermes::EuiccOp::UNKNOWN,
      base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self, SharedClosure end_op) {
            const base::TimeTicks t0 = base::TimeTicks::Now();
            self->lpa_->GetEid(
                self->executor_.get(), [self, t0, end_op = std::move(end_op)](
                                           std::string& eid, int err) mutable {
                  if (!self) {
                    return;
                  }
                  const int64_t ms =
                      (base::TimeTicks::Now() - t0).InMilliseconds();
                  const bool ok =
                      (err == lpa::core::Lpa::kNoError && eid.size() == 32);
                  if (ok) {
                    self->current_pass_.eid = eid;
                  }
                  self->RecordCheck(
                      "GetEid", ok, ms, "err=0 and 32-digit EID",
                      "err=" + FormatLpaError(err) + " eid=" + eid,
                      "ES10c.GetEID read over real modem");
                  end_op.Run();
                });
          },
          weak_factory_.GetWeakPtr()),
      std::move(done));
}

void LpaVerifyDaemon::StepGetEuiccInfo1(base::OnceClosure done) {
  RunWithEuiccChannel(
      "GetEuiccInfo1", hermes::EuiccOp::GET_EUICC_INFO1,
      base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self, SharedClosure end_op) {
            const base::TimeTicks t0 = base::TimeTicks::Now();
            self->lpa_->GetEuiccInfo1(
                self->executor_.get(),
                [self, t0, end_op = std::move(end_op)](
                    lpa::proto::EuiccInfo1& info1, int err) mutable {
                  if (!self) {
                    return;
                  }
                  const int64_t ms =
                      (base::TimeTicks::Now() - t0).InMilliseconds();
                  if (err != lpa::core::Lpa::kNoError) {
                    self->RecordCheck("GetEuiccInfo1", false, ms, "err=0",
                                      "err=" + FormatLpaError(err),
                                      "ES10b.GetEUICCInfo1 failed");
                  } else {
                    self->modem_->SetCardVersion(info1.euicc_spec_version());
                    const std::string ver =
                        FormatSpecVersion(info1.euicc_spec_version());
                    bool is_test = false;
                    for (const auto& pkid : info1.pkid_for_verif()) {
                      if (pkid == kTestEuiccCiPkid) {
                        is_test = true;
                      }
                    }
                    self->current_pass_.euicc_info1_spec_version = ver;
                    self->RecordCheck(
                        "GetEuiccInfo1", true, ms,
                        "err=0 with valid euicc_spec_version",
                        base::StringPrintf(
                            "spec=%s is_test_euicc=%s pkid_verif=%d "
                            "pkid_sign=%d",
                            ver.c_str(), is_test ? "true" : "false",
                            info1.pkid_for_verif_size(),
                            info1.pkid_for_sign_size()),
                        "ES10b.GetEUICCInfo1 + Modem::SetCardVersion");
                  }
                  end_op.Run();
                });
          },
          weak_factory_.GetWeakPtr()),
      std::move(done));
}

void LpaVerifyDaemon::StepGetEuiccInformation(base::OnceClosure done) {
  // Lpa::GetEuiccInformation() only reads card_ptr_->GetCardVersion() in
  // memory without sending APDUs, so no eUICC channel bracket is needed.
  const base::TimeTicks t0 = base::TimeTicks::Now();
  SharedClosure done_cb(std::move(done));
  lpa_->GetEuiccInformation(
      executor_.get(),
      [self = weak_factory_.GetWeakPtr(), t0, done_cb = std::move(done_cb)](
          lpa::proto::EuiccInformation& info, int err) mutable {
        if (!self) {
          return;
        }
        const int64_t ms = (base::TimeTicks::Now() - t0).InMilliseconds();
        const std::string ver = FormatSpecVersion(info.euicc_spec_version());
        const std::string& info1_ver =
            self->current_pass_.euicc_info1_spec_version;
        const bool ver_matches = info1_ver.empty() || ver == info1_ver;
        const bool ok = (err == lpa::core::Lpa::kNoError && ver_matches);
        self->RecordCheck(
            "GetEuiccInformation", ok, ms,
            info1_ver.empty() ? "err=0" : ("err=0 spec=" + info1_ver),
            "err=" + FormatLpaError(err) + " spec=" + ver,
            "Lpa::GetEuiccInformation matches SetCardVersion() spec version");
        done_cb.Run();
      });
}

void LpaVerifyDaemon::StepConfiguredAddresses(base::OnceClosure done) {
  RunWithEuiccChannel(
      "GetEuiccConfiguredAddresses", hermes::EuiccOp::UNKNOWN,
      base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self, SharedClosure end_op) {
            const base::TimeTicks t0 = base::TimeTicks::Now();
            self->modem_->GetEuiccConfiguredAddresses(
                self->executor_.get(),
                [self, t0, end_op = std::move(end_op)](
                    std::string& smdp, std::string& smds, int err) mutable {
                  if (!self) {
                    return;
                  }
                  const int64_t ms =
                      (base::TimeTicks::Now() - t0).InMilliseconds();
                  self->RecordCheck("GetEuiccConfiguredAddresses",
                                    err == lpa::card::EuiccCard::kNoError, ms,
                                    "err=0",
                                    "err=" + FormatLpaError(err) + " smdp=\"" +
                                        smdp + "\" smds=\"" + smds + "\"",
                                    "ES10a.GetEuiccConfiguredAddresses");
                  end_op.Run();
                });
          },
          weak_factory_.GetWeakPtr()),
      std::move(done));
}

void LpaVerifyDaemon::StepDeviceCapabilities(base::OnceClosure done) {
  const base::TimeTicks t0 = base::TimeTicks::Now();
  const bool v25 = current_pass_.sgp22_v25_enabled;
  const auto utran = modem_->GetUtranSupportedRelease();
  const auto eutran = modem_->GetEutranSupportedRelease();
  const auto nr_epc = modem_->GetNrEpcSupportedRelease();
  const auto nr_5gc = modem_->GetNr5gcSupportedRelease();
  const auto eutran_5gc = modem_->GetEutran5gcSupportedRelease();
  const bool mm_5g = mm_proxy_raw_ && mm_proxy_raw_->Is5gSupported();

  current_pass_.utran_rel = FormatReleaseBytes(utran);
  current_pass_.eutran_rel = FormatReleaseBytes(eutran);
  current_pass_.nr_epc_rel = FormatReleaseBytes(nr_epc);
  current_pass_.nr_5gc_rel = FormatReleaseBytes(nr_5gc);
  current_pass_.eutran_5gc_rel = FormatReleaseBytes(eutran_5gc);

  const std::vector<uint8_t> expected_lte =
      v25 ? std::vector<uint8_t>{hermes::kSgp22V253GPPRelease, 0, 0}
          : std::vector<uint8_t>{hermes::kDefault3GPPRelease, 0, 0};
  const bool lte_ok = (utran == expected_lte && eutran == expected_lte);
  const bool nr_ok =
      !v25 ? (nr_epc.empty() && nr_5gc.empty() && eutran_5gc.empty())
           : (mm_5g ? (nr_epc == expected_lte && nr_5gc == expected_lte &&
                       eutran_5gc == expected_lte)
                    : (nr_epc.empty() && nr_5gc.empty() && eutran_5gc.empty()));

  const std::string expected =
      v25 ? base::StringPrintf(
                "utran/eutran=15.0.0 5G=%s",
                mm_5g ? "15.0.0 (mm_5g=true)" : "<omitted> (mm_5g=false)")
          : "utran/eutran=11.0.0 5G=<omitted> (legacy)";
  const std::string actual = base::StringPrintf(
      "utran=%s eutran=%s nrEpc=%s nr5gc=%s eutran5gc=%s mm_5g=%s "
      "X-Admin-Protocol=%s",
      current_pass_.utran_rel.c_str(), current_pass_.eutran_rel.c_str(),
      current_pass_.nr_epc_rel.c_str(), current_pass_.nr_5gc_rel.c_str(),
      current_pass_.eutran_5gc_rel.c_str(), mm_5g ? "true" : "false",
      current_pass_.expected_admin_protocol.c_str());

  RecordCheck("DeviceCapabilities(3GPP+5G)", lte_ok && nr_ok,
              (base::TimeTicks::Now() - t0).InMilliseconds(), expected, actual,
              "Modem DeviceCapabilities gating against MM 5GNR capability");
  std::move(done).Run();
}

void LpaVerifyDaemon::StepSetTestMode(bool enabled,
                                      const std::string& step_name,
                                      base::OnceClosure done) {
  RunWithEuiccChannel(
      step_name, hermes::EuiccOp::SET_TEST_MODE,
      base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self, bool enabled,
             std::string step_name, SharedClosure end_op) {
            auto run_set_test_mode = [self, enabled,
                                      step_name](SharedClosure end_op) mutable {
              const base::TimeTicks t0 = base::TimeTicks::Now();
              self->lpa_->SetTestMode(
                  enabled, self->executor_.get(),
                  [self, t0, enabled, step_name,
                   end_op = std::move(end_op)](int err) mutable {
                    if (!self) {
                      return;
                    }
                    const int64_t ms =
                        (base::TimeTicks::Now() - t0).InMilliseconds();
                    self->RecordCheck(
                        step_name, err == lpa::core::Lpa::kNoError, ms,
                        base::StringPrintf("err=0 (test_mode=%s)",
                                           enabled ? "true" : "false"),
                        "err=" + FormatLpaError(err), "Lpa::SetTestMode");
                    end_op.Run();
                  });
            };
            const bool non_mutating_mode =
                (self->config_.mode == "euicc" ||
                 self->config_.mode == "safe" ||
                 self->config_.mode == "stress" ||
                 self->config_.mode == "error_checks" ||
                 self->config_.mode == "get_metadata" ||
                 self->config_.mode == "smds" ||
                 self->config_.mode == "toggle" ||
                 self->config_.mode == "delete");
            if (!enabled && non_mutating_mode) {
              // Lpa::SetTestMode(false) disables any ENABLED TESTING profile
              // with refresh=true, mutating profile state and triggering a
              // proactive SIM reset. Inspect profiles first in modes that must
              // not unexpectedly disable an enabled TESTING profile.
              const base::TimeTicks precheck_t0 = base::TimeTicks::Now();
              self->modem_->GetProfilesInfo(
                  self->executor_.get(),
                  [self, step_name, precheck_t0, end_op = std::move(end_op),
                   run_set_test_mode = std::move(run_set_test_mode)](
                      std::vector<lpa::proto::ProfileInfo>& profiles,
                      int err) mutable {
                    if (!self) {
                      return;
                    }
                    if (err != lpa::card::EuiccCard::kNoError) {
                      const int64_t ms = (base::TimeTicks::Now() - precheck_t0)
                                             .InMilliseconds();
                      self->RecordCheck(
                          step_name, false, ms,
                          "err=0 (pre-check GetProfilesInfo)",
                          "err=" + FormatLpaError(err),
                          "Pre-check GetProfilesInfo failed; refusing to call "
                          "SetTestMode(false) in non-mutating mode");
                      end_op.Run();
                      return;
                    }
                    for (const auto& p : profiles) {
                      if (p.has_profile_class() &&
                          p.profile_class() == lpa::proto::TESTING &&
                          p.has_profile_state() &&
                          p.profile_state() == lpa::proto::ENABLED) {
                        self->RecordSkip(
                            step_name,
                            "enabled TESTING profile present; skipping "
                            "SetTestMode(false) to preserve non-mutating "
                            "state");
                        end_op.Run();
                        return;
                      }
                    }
                    run_set_test_mode(std::move(end_op));
                  });
              return;
            }
            run_set_test_mode(std::move(end_op));
          },
          weak_factory_.GetWeakPtr(), enabled, step_name),
      std::move(done));
}

void LpaVerifyDaemon::StepGetInstalledProfiles(base::OnceClosure done) {
  RunWithEuiccChannel(
      "GetInstalledProfiles", hermes::EuiccOp::REFRESH_INSTALLED,
      base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self, SharedClosure end_op) {
            const base::TimeTicks t0 = base::TimeTicks::Now();
            self->lpa_->GetInstalledProfiles(
                self->executor_.get(),
                [self, t0, end_op = std::move(end_op)](
                    std::vector<lpa::proto::ProfileInfo>& fresh_profiles,
                    int err) mutable {
                  if (!self) {
                    return;
                  }
                  const int64_t ms1 =
                      (base::TimeTicks::Now() - t0).InMilliseconds();
                  if (err != lpa::core::Lpa::kNoError) {
                    self->current_pass_.profiles_ok = false;
                    self->RecordCheck("GetInstalledProfiles(fresh)", false, ms1,
                                      "err=0", "err=" + FormatLpaError(err),
                                      "Fresh ES10c.GetProfilesInfo failed");
                    end_op.Run();
                    return;
                  }
                  self->current_pass_.profiles_ok = true;
                  self->current_pass_.installed_iccids.clear();
                  for (const auto& p : fresh_profiles) {
                    self->current_pass_.installed_iccids.push_back(p.iccid());
                  }
                  self->RecordCheck(
                      "GetInstalledProfiles(fresh)", true, ms1, "err=0",
                      base::StringPrintf("count=%zu", fresh_profiles.size()),
                      "Fresh ES10c.GetProfilesInfo read");
                  for (const auto& p : fresh_profiles) {
                    PrintProfileInfo(p, "    profile: ");
                  }

                  const std::vector<std::string> expected_iccids =
                      self->current_pass_.installed_iccids;
                  const base::TimeTicks t1 = base::TimeTicks::Now();
                  // Call EuiccCard::GetProfilesInfo() directly without
                  // ClearProfilesCache() to verify fresh vs cached parity.
                  self->modem_->GetProfilesInfo(
                      self->executor_.get(),
                      [self, t1, expected_iccids, end_op = std::move(end_op)](
                          std::vector<lpa::proto::ProfileInfo>& cached,
                          int err2) mutable {
                        if (!self) {
                          return;
                        }
                        const int64_t ms2 =
                            (base::TimeTicks::Now() - t1).InMilliseconds();
                        std::vector<std::string> cached_iccids;
                        cached_iccids.reserve(cached.size());
                        for (const auto& p : cached) {
                          if (!self->lpa_->test_mode_enabled() &&
                              p.has_profile_class() &&
                              p.profile_class() == lpa::proto::TESTING) {
                            continue;
                          }
                          cached_iccids.push_back(p.iccid());
                        }
                        const bool iccids_match =
                            (cached_iccids == expected_iccids);
                        const bool ok =
                            (err2 == lpa::card::EuiccCard::kNoError &&
                             iccids_match);
                        self->RecordCheck(
                            "GetInstalledProfiles(cached)", ok, ms2,
                            base::StringPrintf("err=0 count=%zu iccid_match=1",
                                               expected_iccids.size()),
                            base::StringPrintf(
                                "err=%s count=%zu iccid_match=%d",
                                FormatLpaError(err2).c_str(),
                                cached_iccids.size(), iccids_match),
                            "Fresh vs cached EuiccCard::GetProfilesInfo "
                            "parity");
                        end_op.Run();
                      });
                });
          },
          weak_factory_.GetWeakPtr()),
      std::move(done));
}

void LpaVerifyDaemon::StepGetRat(base::OnceClosure done) {
  RunWithEuiccChannel(
      "EuiccCard::GetRat(0xBF43)", hermes::EuiccOp::UNKNOWN,
      base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self, SharedClosure end_op) {
            const base::TimeTicks t0 = base::TimeTicks::Now();
            self->modem_->GetRat(
                self->executor_.get(),
                [self, t0, end_op = std::move(end_op)](
                    std::vector<uint8_t>& rat_bytes, int err) mutable {
                  if (!self) {
                    return;
                  }
                  const int64_t ms =
                      (base::TimeTicks::Now() - t0).InMilliseconds();
                  if (err != lpa::card::EuiccCard::kNoError) {
                    self->current_pass_.rat_ok = false;
                    self->RecordCheck("EuiccCard::GetRat(0xBF43)", false, ms,
                                      "err=0 with valid 0xBF43 DER",
                                      "err=" + FormatLpaError(err),
                                      "ES10b.GetRAT command failed on eUICC");
                  } else {
                    const bool valid_der =
                        lpa::data::ValidateGetRatResponseDer(rat_bytes);
                    lpa::proto::ProfileInfo probe_profile;
                    probe_profile.mutable_profile_owner()->set_mcc("001");
                    probe_profile.mutable_profile_owner()->set_mnc("01");
                    const bool valid_ppars =
                        valid_der &&
                        lpa::core::EvaluateRatForPpr(
                            rat_bytes, lpa::data::policy_rule::kDoNotDisable,
                            probe_profile) !=
                            lpa::core::RatEvaluationResult::kMalformedRat;
                    self->current_pass_.rat_ok = true;
                    self->current_pass_.rat_der_valid = valid_ppars;
                    self->current_pass_.rat_raw_bytes = rat_bytes.size();
                    self->last_rat_bytes_ = rat_bytes;
                    self->RecordCheck(
                        "EuiccCard::GetRat(0xBF43)", valid_ppars, ms,
                        "err=0 with valid 0xBF43 DER and PPAR semantics",
                        base::StringPrintf("bytes=%zu valid_der=%s "
                                           "valid_ppars=%s hex=%s",
                                           rat_bytes.size(),
                                           valid_der ? "true" : "false",
                                           valid_ppars ? "true" : "false",
                                           base::HexEncode(rat_bytes).c_str()),
                        "Real eUICC ES10b.GetRAT DER and PPAR validation");
                    self->current_pass_.rat_rule_count =
                        DecodeAndPrintRat(rat_bytes);
                  }
                  end_op.Run();
                });
          },
          weak_factory_.GetWeakPtr()),
      std::move(done));
}

void LpaVerifyDaemon::StepListNotifications(base::OnceClosure done) {
  RunWithEuiccChannel(
      "ListNotifications", hermes::EuiccOp::UNKNOWN,
      base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self, SharedClosure end_op) {
            const base::TimeTicks t0 = base::TimeTicks::Now();
            self->modem_->ListNotifications(
                lpa::data::notification_events::kAllEvents,
                self->executor_.get(),
                [self, t0, end_op = std::move(end_op)](
                    std::vector<lpa::proto::NotificationMetadata>& notifs,
                    int err) mutable {
                  if (!self) {
                    return;
                  }
                  const int64_t ms =
                      (base::TimeTicks::Now() - t0).InMilliseconds();
                  self->RecordCheck(
                      "ListNotifications",
                      err == lpa::card::EuiccCard::kNoError, ms, "err=0",
                      base::StringPrintf("err=%s pending=%zu",
                                         FormatLpaError(err).c_str(),
                                         notifs.size()),
                      "ES10b.ListNotification");
                  for (const auto& n : notifs) {
                    std::cout << "    notif: seq=" << n.seq_num() << " events="
                              << FormatNotificationEvents(
                                     n.profile_management_operation())
                              << " addr=" << n.notification_address() << "\n";
                  }
                  end_op.Run();
                });
          },
          weak_factory_.GetWeakPtr()),
      std::move(done));
}

}  // namespace hermes::tools
