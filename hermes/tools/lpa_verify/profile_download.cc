// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include <base/functional/bind.h>
#include <base/functional/callback.h>
#include <base/strings/stringprintf.h>
#include <base/time/time.h>
#include <chromeos/dbus/service_constants.h>
#include <google-lpa/lpa/card/euicc_card.h>
#include <google-lpa/lpa/core/lpa.h>
#include <google-lpa/lpa/core/ppr_policy.h>
#include <google-lpa/lpa/data/activation_code.h>
#include <google-lpa/lpa/data/constants.h>
#include <google-lpa/lpa/data/proto/profile_info.pb.h>
#include <google-lpa/lpa/smdx/smdp_client.h>

#include "hermes/tools/lpa_verify/daemon.h"
#include "hermes/tools/lpa_verify/lpa_format.h"

namespace hermes::tools {
namespace {

constexpr char kDefaultProdRootSmds[] = "1$lpa.ds.gsma.com$";
constexpr char kDefaultTestRootSmds[] = "1$testrootsmds.example.com$";
constexpr int kEuiccErrorReasonPprNotAllowed = 15;

// Lpa::DownloadProfile unconditionally adds kDownloadProfileError (900000) to
// |err|, even on success (matching Hermes Euicc::OnProfileInstalled).
bool IsDownloadSuccess(int err) {
  return err == lpa::core::Lpa::kNoError ||
         err == lpa::core::Lpa::kDownloadProfileError;
}

}  // namespace

void LpaVerifyDaemon::EnqueueGetMetadataStep() {
  steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepGetProfileMetadata,
                                  weak_factory_.GetWeakPtr()));
}

void LpaVerifyDaemon::EnqueueSmdsStep() {
  steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepGetPendingFromSmds,
                                  weak_factory_.GetWeakPtr()));
}

void LpaVerifyDaemon::EnqueueLifecycleSteps() {
  if (config_.activation_code.empty()) {
    RecordCheck("Lifecycle", false, 0, "non-empty --activation_code", "<empty>",
                "--activation_code is required");
    return;
  }
  if (config_.test_bad_matching_id) {
    steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepBadMatchingIdAbort,
                                    weak_factory_.GetWeakPtr()));
  }
  if (config_.test_non_test_mode_abort) {
    if (current_pass_.sgp22_v25_enabled) {
      steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepSetTestMode,
                                      weak_factory_.GetWeakPtr(), false,
                                      "SetTestMode(false for abort check)"));
      steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepTestProfileInProd,
                                      weak_factory_.GetWeakPtr()));
      steps_.push_back(base::BindOnce(
          &LpaVerifyDaemon::StepSetTestMode, weak_factory_.GetWeakPtr(),
          config_.test_mode, "SetTestMode(restore)"));
    } else {
      steps_.push_back(base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self, base::OnceClosure done) {
            if (self) {
              self->RecordSkip(
                  "DownloadProfile(test profile in prod)",
                  "legacy mode retains cached kAuthenticated transaction "
                  "across "
                  "channel close; skipping before DownloadProfile");
            }
            std::move(done).Run();
          },
          weak_factory_.GetWeakPtr()));
    }
  }
  steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepDownloadProfile,
                                  weak_factory_.GetWeakPtr(), "DownloadProfile",
                                  config_.confirmation_code,
                                  config_.allow_policy_rules));
  steps_.push_back(base::BindOnce(
      [](base::WeakPtr<LpaVerifyDaemon> self, base::OnceClosure done) {
        if (!self) {
          return;
        }
        if (self->installed_iccid_.empty() &&
            !self->config_.flush_notifications) {
          self->RecordSkip(
              "SendNotifications(post-install)",
              "no profile installed and --flush_notifications=false");
          std::move(done).Run();
          return;
        }
        self->StepSendNotifications("SendNotifications(post-install)",
                                    std::move(done));
      },
      weak_factory_.GetWeakPtr()));
  if (config_.test_duplicate_install) {
    steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepDuplicateInstallCheck,
                                    weak_factory_.GetWeakPtr()));
  }
  steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepSetNicknameAndVerify,
                                  weak_factory_.GetWeakPtr(),
                                  "lpa-verify-nick-1"));
  steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepSetNicknameAndVerify,
                                  weak_factory_.GetWeakPtr(),
                                  "lpa-verify-nick-2"));
  // Record any originally enabled profile before EnableProfile implicitly
  // disables it, and skip the enable/disable steps if that active profile
  // carries PPR1(doNotDisable) or PPR3(deleteAfterDisabling).
  steps_.push_back(base::BindOnce(
      [](base::WeakPtr<LpaVerifyDaemon> self, base::OnceClosure done) {
        if (!self || self->installed_iccid_.empty()) {
          std::move(done).Run();
          return;
        }
        self->RunWithEuiccChannel(
            "Lifecycle(save original enabled)",
            hermes::EuiccOp::REFRESH_INSTALLED,
            base::BindOnce(
                [](base::WeakPtr<LpaVerifyDaemon> s, SharedClosure end_op) {
                  s->modem_->ClearProfilesCache();
                  s->lpa_->GetInstalledProfiles(
                      s->executor_.get(),
                      [s, end_op = std::move(end_op)](
                          std::vector<lpa::proto::ProfileInfo>& profiles,
                          int err) mutable {
                        if (!s) {
                          return;
                        }
                        if (err != lpa::core::Lpa::kNoError) {
                          s->RecordCheck(
                              "Lifecycle(save original enabled)", false, 0,
                              "kNoError", FormatLpaError(err),
                              "failed to inspect originally enabled profile "
                              "before toggle");
                          s->lifecycle_orig_blocks_disable_ = true;
                        } else {
                          constexpr uint32_t kDisableBlocked =
                              lpa::data::policy_rule::kDoNotDisable |
                              lpa::data::policy_rule::kDeleteAfterDisabling;
                          for (const auto& p : profiles) {
                            if (p.iccid() != s->installed_iccid_ &&
                                p.profile_state() == lpa::proto::ENABLED) {
                              s->lifecycle_orig_enabled_iccid_ = p.iccid();
                              s->lifecycle_orig_blocks_disable_ =
                                  (p.profile_policy_rules() &
                                   kDisableBlocked) != 0;
                              break;
                            }
                          }
                        }
                        end_op.Run();
                      });
                },
                self),
            std::move(done));
      },
      weak_factory_.GetWeakPtr()));
  auto enqueue_toggle_guarded =
      [this](const char* name, void (LpaVerifyDaemon::*fn)(base::OnceClosure)) {
        steps_.push_back(base::BindOnce(
            [](base::WeakPtr<LpaVerifyDaemon> self, std::string step_name,
               void (LpaVerifyDaemon::*member_fn)(base::OnceClosure),
               base::OnceClosure done) {
              if (!self) {
                return;
              }
              if (self->lifecycle_orig_blocks_disable_) {
                std::string reason =
                    self->lifecycle_orig_enabled_iccid_.empty()
                        ? "failed to inspect originally enabled profile before "
                          "toggle"
                        : "originally enabled profile " +
                              self->lifecycle_orig_enabled_iccid_ +
                              " has PPR1/PPR3 restricting implicit disable";
                self->RecordSkip(step_name, reason);
                std::move(done).Run();
                return;
              }
              constexpr uint32_t kDisableBlocked =
                  lpa::data::policy_rule::kDoNotDisable |
                  lpa::data::policy_rule::kDeleteAfterDisabling;
              if (self->installed_ppr_rules_ & kDisableBlocked) {
                self->RecordSkip(step_name,
                                 "installed profile has PPR restricting "
                                 "enable/disable: " +
                                     FormatPprBits(self->installed_ppr_rules_));
                std::move(done).Run();
                return;
              }
              (self.get()->*member_fn)(std::move(done));
            },
            weak_factory_.GetWeakPtr(), std::string(name), fn));
      };
  enqueue_toggle_guarded("EnableProfile",
                         &LpaVerifyDaemon::StepEnableInstalledProfile);
  enqueue_toggle_guarded("EnableProfile(already enabled)",
                         &LpaVerifyDaemon::StepEnableAlreadyEnabled);
  enqueue_toggle_guarded("DisableProfile",
                         &LpaVerifyDaemon::StepDisableInstalledProfile);
  enqueue_toggle_guarded("DisableProfile(already disabled)",
                         &LpaVerifyDaemon::StepDisableAlreadyDisabled);
  steps_.push_back(base::BindOnce(
      [](base::WeakPtr<LpaVerifyDaemon> self, base::OnceClosure done) {
        if (!self || self->lifecycle_orig_enabled_iccid_.empty() ||
            self->lifecycle_orig_blocks_disable_) {
          std::move(done).Run();
          return;
        }
        constexpr uint32_t kDisableBlocked =
            lpa::data::policy_rule::kDoNotDisable |
            lpa::data::policy_rule::kDeleteAfterDisabling;
        if (self->installed_ppr_rules_ & kDisableBlocked) {
          std::move(done).Run();
          return;
        }
        auto needs_restore = std::make_shared<bool>(false);
        self->RunWithEuiccChannel(
            "Lifecycle(check original state)",
            hermes::EuiccOp::REFRESH_INSTALLED,
            base::BindOnce(
                [](base::WeakPtr<LpaVerifyDaemon> s,
                   std::shared_ptr<bool> should_restore, SharedClosure end_op) {
                  s->modem_->ClearProfilesCache();
                  s->lpa_->GetInstalledProfiles(
                      s->executor_.get(),
                      [s, should_restore, end_op = std::move(end_op)](
                          std::vector<lpa::proto::ProfileInfo>& profiles,
                          int err) mutable {
                        if (!s) {
                          return;
                        }
                        if (err == lpa::core::Lpa::kNoError) {
                          for (const auto& p : profiles) {
                            if (p.iccid() == s->lifecycle_orig_enabled_iccid_) {
                              *should_restore =
                                  (p.profile_state() != lpa::proto::ENABLED);
                              break;
                            }
                          }
                        }
                        end_op.Run();
                      });
                },
                self, needs_restore),
            base::BindOnce(
                [](base::WeakPtr<LpaVerifyDaemon> s,
                   std::shared_ptr<bool> should_restore, base::OnceClosure d) {
                  if (!s || !*should_restore) {
                    std::move(d).Run();
                    return;
                  }
                  s->RunSetProfileEnabled(
                      /*enable=*/true, "EnableProfile(restore original)",
                      s->lifecycle_orig_enabled_iccid_,
                      base::BindOnce(
                          [](base::OnceClosure done_cb, ProfileOpOutcome) {
                            std::move(done_cb).Run();
                          },
                          std::move(d)));
                },
                self, needs_restore, std::move(done)));
      },
      weak_factory_.GetWeakPtr()));
  steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepCleanupInstalledProfile,
                                  weak_factory_.GetWeakPtr()));
}

void LpaVerifyDaemon::EnqueueConfirmationCodeSteps() {
  if (config_.activation_code.empty() || config_.confirmation_code.empty()) {
    RecordCheck("ConfirmationCode", false, 0,
                "non-empty --activation_code and --confirmation_code",
                "missing flag(s)",
                "Both --activation_code and --confirmation_code are required");
    return;
  }
  // Keep empty-CC, optional wrong-CC, and valid-CC resume steps within a single
  // open ISD-R logical channel so the cached kAuthenticated transaction_ is not
  // invalidated by channel close or QRTR QmiType::kReset between steps.
  steps_.push_back(
      base::BindOnce(&LpaVerifyDaemon::StepConfirmationCodeSequence,
                     weak_factory_.GetWeakPtr()));
  steps_.push_back(base::BindOnce(
      [](base::WeakPtr<LpaVerifyDaemon> self, base::OnceClosure done) {
        if (!self) {
          return;
        }
        if (self->installed_iccid_.empty() &&
            !self->config_.flush_notifications) {
          self->RecordSkip(
              "SendNotifications(post-CC-install)",
              "no profile installed and --flush_notifications=false");
          std::move(done).Run();
          return;
        }
        self->StepSendNotifications("SendNotifications(post-CC-install)",
                                    std::move(done));
      },
      weak_factory_.GetWeakPtr()));
  steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepCleanupInstalledProfile,
                                  weak_factory_.GetWeakPtr()));
}

void LpaVerifyDaemon::EnqueuePprSteps() {
  if (config_.activation_code.empty()) {
    RecordCheck("PPR", false, 0, "non-empty --activation_code", "<empty>",
                "--activation_code is required for --mode=ppr");
    return;
  }
  steps_.push_back(
      base::BindOnce(&LpaVerifyDaemon::StepGetRat, weak_factory_.GetWeakPtr()));
  steps_.push_back(
      base::BindOnce(&LpaVerifyDaemon::StepPprAttemptWithoutConsent,
                     weak_factory_.GetWeakPtr()));
  if (config_.retry_with_allow_policy_rules) {
    steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepPprRetryWithConsent,
                                    weak_factory_.GetWeakPtr()));
  }
  steps_.push_back(base::BindOnce(
      [](base::WeakPtr<LpaVerifyDaemon> self, base::OnceClosure done) {
        if (!self) {
          return;
        }
        if (self->installed_iccid_.empty() &&
            !self->config_.flush_notifications) {
          self->RecordSkip(
              "SendNotifications(post-PPR)",
              "no profile installed and --flush_notifications=false");
          std::move(done).Run();
          return;
        }
        self->StepSendNotifications("SendNotifications(post-PPR)",
                                    std::move(done));
      },
      weak_factory_.GetWeakPtr()));
  steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepCleanupInstalledProfile,
                                  weak_factory_.GetWeakPtr()));
}

void LpaVerifyDaemon::StepGetProfileMetadata(base::OnceClosure done) {
  if (config_.activation_code.empty()) {
    RecordCheck("GetProfileFromActivationCode", false, 0,
                "non-empty --activation_code", "<empty>",
                "--activation_code is required");
    std::move(done).Run();
    return;
  }
  RunWithEuiccChannel(
      "GetProfileFromActivationCode", hermes::EuiccOp::INSTALL,
      base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self, SharedClosure end_op) {
            const base::TimeTicks t0 = base::TimeTicks::Now();
            self->lpa_->GetProfileFromActivationCode(
                self->config_.activation_code, self->executor_.get(),
                [self, t0, end_op = std::move(end_op)](
                    lpa::proto::ProfileInfo& info, int err) mutable {
                  if (!self) {
                    return;
                  }
                  const int64_t ms =
                      (base::TimeTicks::Now() - t0).InMilliseconds();
                  // Lpa::GetProfileFromActivationCode unconditionally adds
                  // kGetProfileFromActivationCodeError (1000000) to |err|,
                  // even when the call succeeds with kNoError (0).
                  const bool is_meta_ok =
                      (err == lpa::core::Lpa::kNoError ||
                       err ==
                           lpa::core::Lpa::kGetProfileFromActivationCodeError);
                  const bool ok = (is_meta_ok && !info.iccid().empty());
                  self->RecordCheck(
                      "GetProfileFromActivationCode", ok, ms,
                      "err=0|1000000 with non-empty ICCID",
                      ok ? ("iccid=" + info.iccid() + " ppr=" +
                            FormatPprBits(info.profile_policy_rules()))
                         : FormatLpaError(err),
                      "Real SM-DP+ AuthenticateClient metadata fetch");
                  if (ok) {
                    PrintProfileInfo(info, "    metadata: ");
                  }
                  end_op.Run();
                });
          },
          weak_factory_.GetWeakPtr()),
      std::move(done));
}

void LpaVerifyDaemon::StepGetPendingFromSmds(base::OnceClosure done) {
  const std::string smds_ac =
      config_.smds_ac.empty()
          ? (config_.test_certs ? kDefaultTestRootSmds : kDefaultProdRootSmds)
          : config_.smds_ac;
  RunWithEuiccChannel(
      "GetPendingProfilesFromSmds", hermes::EuiccOp::REQUEST_PENDING,
      base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self, std::string smds_ac,
             SharedClosure end_op) {
            const base::TimeTicks t0 = base::TimeTicks::Now();
            self->lpa_->GetPendingProfilesFromSmds(
                smds_ac, self->executor_.get(),
                [self, t0, smds_ac, end_op = std::move(end_op)](
                    std::vector<lpa::proto::ProfileInfo>& profiles,
                    int err) mutable {
                  if (!self) {
                    return;
                  }
                  const int64_t ms =
                      (base::TimeTicks::Now() - t0).InMilliseconds();
                  // Matches Hermes OnSmdxProfilesReceived: test eUICCs often
                  // carry expired SM-DS events alongside newly minted profiles.
                  const bool ok =
                      (err == lpa::core::Lpa::kNoError || !profiles.empty());
                  // Log only the parsed SM-DS host so any secret eventId token
                  // in --smds_ac='1$<host>$<eventId>' is never printed.
                  auto parsed_smds =
                      lpa::data::ActivationCode::FromString(smds_ac);
                  const std::string smds_host =
                      (parsed_smds && !parsed_smds->smdp_addr().empty())
                          ? parsed_smds->smdp_addr()
                          : "<redacted>";
                  self->RecordCheck(
                      "GetPendingProfilesFromSmds", ok, ms,
                      "err=0 or >=1 pending profile discovered",
                      base::StringPrintf("smds_host=%s pending=%zu last_err=%s",
                                         smds_host.c_str(), profiles.size(),
                                         FormatLpaError(err).c_str()),
                      "Real ES11 SM-DS pending profile discovery");
                  for (const auto& p : profiles) {
                    PrintProfileInfo(p, "    pending: ");
                  }
                  end_op.Run();
                });
          },
          weak_factory_.GetWeakPtr(), smds_ac),
      std::move(done));
}

void LpaVerifyDaemon::StepBadMatchingIdAbort(base::OnceClosure done) {
  auto ac = lpa::data::ActivationCode::FromString(config_.activation_code);
  if (!ac || ac->smdp_addr().empty()) {
    RecordSkip("DownloadProfile(bad matching ID)",
               "cannot parse SM-DP+ host from --activation_code");
    std::move(done).Run();
    return;
  }
  const std::string bad_ac =
      "1$" + ac->smdp_addr() + "$INVALID-MATCHING-ID-VERIFIER";
  RunWithEuiccChannel(
      "DownloadProfile(bad matching ID)", hermes::EuiccOp::INSTALL,
      base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self, std::string bad_ac,
             SharedClosure end_op) {
            const base::TimeTicks t0 = base::TimeTicks::Now();
            lpa::core::Lpa::DownloadOptions opts;
            self->lpa_->DownloadProfile(
                bad_ac, std::move(opts), self->executor_.get(),
                [self, t0, bad_ac, end_op = std::move(end_op)](
                    lpa::proto::ProfileInfo& /*info*/, int err) mutable {
                  if (!self) {
                    return;
                  }
                  const int64_t ms =
                      (base::TimeTicks::Now() - t0).InMilliseconds();
                  const int mid_code = (err % 100000) - (err % 1000);
                  const int inner = err % 1000;
                  const bool is_dl_ok = IsDownloadSuccess(err);
                  const bool is_auth_client_reject =
                      (mid_code ==
                           lpa::smdp::SmdpClient::kAuthenticateClientError &&
                       inner != lpa::smdp::SmdpClient::kSendHttpsError);
                  const bool idle = self->lpa_->IsLpaIdle();
                  const bool ok = (!is_dl_ok && is_auth_client_reject && idle);
                  self->RecordCheck(
                      "DownloadProfile(bad matching ID)", ok, ms,
                      "SM-DP+ AuthenticateClient error (non-HTTPS) and "
                      "IsLpaIdle()==true",
                      base::StringPrintf("ac=%s err=%s idle=%d", bad_ac.c_str(),
                                         FormatLpaError(err).c_str(), idle),
                      "Transaction reset & session recovery after real SM-DP+ "
                      "AuthenticateClient failure");
                  end_op.Run();
                });
          },
          weak_factory_.GetWeakPtr(), bad_ac),
      std::move(done));
}

void LpaVerifyDaemon::StepDuplicateInstallCheck(base::OnceClosure done) {
  if (installed_iccid_.empty()) {
    RecordSkip("DownloadProfile(duplicate ICCID)", "no profile installed yet");
    std::move(done).Run();
    return;
  }
  const std::string dup_ac = config_.duplicate_activation_code.empty()
                                 ? config_.activation_code
                                 : config_.duplicate_activation_code;
  RunWithEuiccChannel(
      "DownloadProfile(duplicate ICCID)", hermes::EuiccOp::INSTALL,
      base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self, std::string dup_ac,
             SharedClosure end_op) {
            const base::TimeTicks t0 = base::TimeTicks::Now();
            lpa::core::Lpa::DownloadOptions opts;
            opts.confirmation_code = self->config_.confirmation_code;
            opts.allow_policy_rules = self->config_.allow_policy_rules;
            self->lpa_->DownloadProfile(
                dup_ac, std::move(opts), self->executor_.get(),
                [self, t0, end_op = std::move(end_op)](
                    lpa::proto::ProfileInfo& /*info*/, int err) mutable {
                  if (!self) {
                    return;
                  }
                  const int64_t ms =
                      (base::TimeTicks::Now() - t0).InMilliseconds();
                  const int mid_code = (err % 100000) - (err % 1000);
                  const bool hit_bpp_error =
                      (mid_code ==
                       lpa::card::EuiccCard::kLoadBoundProfilePackageError);
                  const std::string dbus_code = BrilloErrorCode(err);
                  const bool non_collision_ok =
                      !hit_bpp_error ||
                      (dbus_code != hermes::kErrorTestProfileInProd &&
                       dbus_code != hermes::kErrorUnsupported);
                  const bool is_dl_ok = IsDownloadSuccess(err);
                  const bool idle = self->lpa_->IsLpaIdle();
                  const bool ok = (!is_dl_ok && non_collision_ok && idle);
                  const char* detail =
                      is_dl_ok
                          ? " [unexpectedly succeeded!]"
                          : (hit_bpp_error
                                 ? " [hit real eUICC LoadBPP errorResult!]"
                                 : " [SM-DP+ rejected reuse before LoadBPP]");
                  self->RecordCheck(
                      "DownloadProfile(duplicate ICCID)", ok, ms,
                      "non-zero error, no D-Bus code collision on BPP "
                      "ErrorReason, IsLpaIdle()==true",
                      base::StringPrintf("%s idle=%d%s",
                                         FormatLpaError(err).c_str(), idle,
                                         detail),
                      "Duplicate-ICCID LoadBoundProfilePackage ErrorReason & "
                      "D-Bus mapping non-collision");
                  end_op.Run();
                });
          },
          weak_factory_.GetWeakPtr(), dup_ac),
      std::move(done));
}

void LpaVerifyDaemon::StepTestProfileInProd(base::OnceClosure done) {
  RunWithEuiccChannel(
      "DownloadProfile(test profile in prod mode)", hermes::EuiccOp::INSTALL,
      base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self, SharedClosure end_op) {
            const base::TimeTicks t0 = base::TimeTicks::Now();
            lpa::core::Lpa::DownloadOptions opts;
            opts.enable_profile = false;
            opts.confirmation_code = self->config_.confirmation_code;
            opts.allow_policy_rules = self->config_.allow_policy_rules;
            self->lpa_->DownloadProfile(
                self->config_.activation_code, std::move(opts),
                self->executor_.get(),
                [self, t0, end_op = std::move(end_op)](
                    lpa::proto::ProfileInfo& info, int err) mutable {
                  if (!self) {
                    return;
                  }
                  const int64_t ms =
                      (base::TimeTicks::Now() - t0).InMilliseconds();
                  if (IsDownloadSuccess(err) && !info.iccid().empty()) {
                    self->installed_iccid_ = info.iccid();
                    self->installed_ppr_rules_ = info.profile_policy_rules();
                  }
                  const int expected_err =
                      lpa::core::Lpa::kDownloadProfileError +
                      lpa::core::Lpa::kNoOpForTestingProfile;
                  const bool ok =
                      err == expected_err &&
                      BrilloErrorCode(err) == hermes::kErrorTestProfileInProd;
                  self->RecordCheck(
                      "DownloadProfile(test profile in prod mode)", ok, ms,
                      base::StringPrintf("%d -> %s", expected_err,
                                         hermes::kErrorTestProfileInProd),
                      FormatLpaError(err),
                      "Test profile rejected in non-test mode (v2.5 cancels "
                      "with non-terminal kPostponed)");
                  end_op.Run();
                });
          },
          weak_factory_.GetWeakPtr()),
      std::move(done));
}

void LpaVerifyDaemon::StepDownloadProfile(const std::string& step_name,
                                          const std::string& cc,
                                          bool allow_policy_rules,
                                          base::OnceClosure done) {
  RunWithEuiccChannel(
      step_name, hermes::EuiccOp::INSTALL,
      base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self, std::string step_name,
             std::string cc, bool allow_policy_rules, SharedClosure end_op) {
            const base::TimeTicks t0 = base::TimeTicks::Now();
            lpa::core::Lpa::DownloadOptions opts;
            opts.enable_profile = false;
            opts.confirmation_code = cc;
            opts.allow_policy_rules = allow_policy_rules;
            self->lpa_->DownloadProfile(
                self->config_.activation_code, std::move(opts),
                self->executor_.get(),
                [self, t0, step_name, end_op = std::move(end_op)](
                    lpa::proto::ProfileInfo& info, int err) mutable {
                  if (!self) {
                    return;
                  }
                  const int64_t ms =
                      (base::TimeTicks::Now() - t0).InMilliseconds();
                  const bool ok =
                      (IsDownloadSuccess(err) && !info.iccid().empty());
                  if (ok) {
                    self->installed_iccid_ = info.iccid();
                    self->installed_ppr_rules_ = info.profile_policy_rules();
                  }
                  self->RecordCheck(
                      step_name, ok, ms, "err=0|900000 with installed ICCID",
                      ok ? ("iccid=" + info.iccid() + " bpp_mode=" +
                            (self->current_pass_.sgp22_v25_enabled
                                 ? "v2.5-sequential"
                                 : "legacy-batch"))
                         : FormatLpaError(err),
                      "Real SM-DP+ download + eUICC BPP install");
                  if (ok) {
                    PrintProfileInfo(info, "    installed: ");
                  }
                  end_op.Run();
                });
          },
          weak_factory_.GetWeakPtr(), step_name, cc, allow_policy_rules),
      std::move(done));
}

void LpaVerifyDaemon::StepConfirmationCodeSequence(base::OnceClosure done) {
  RunWithEuiccChannel(
      "ConfirmationCodeSequence", hermes::EuiccOp::INSTALL,
      base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self, SharedClosure end_op) {
            auto run_valid_cc = [self, end_op]() mutable {
              const base::TimeTicks t_valid = base::TimeTicks::Now();
              lpa::core::Lpa::DownloadOptions opts;
              opts.enable_profile = false;
              opts.confirmation_code = self->config_.confirmation_code;
              opts.allow_policy_rules = self->config_.allow_policy_rules;
              self->lpa_->DownloadProfile(
                  self->config_.activation_code, std::move(opts),
                  self->executor_.get(),
                  [self, t_valid, end_op = std::move(end_op)](
                      lpa::proto::ProfileInfo& info, int err) mutable {
                    if (!self) {
                      return;
                    }
                    const int64_t ms =
                        (base::TimeTicks::Now() - t_valid).InMilliseconds();
                    const bool ok =
                        (IsDownloadSuccess(err) && !info.iccid().empty());
                    if (ok) {
                      self->installed_iccid_ = info.iccid();
                      self->installed_ppr_rules_ = info.profile_policy_rules();
                    }
                    self->RecordCheck(
                        "DownloadProfile(valid CC)", ok, ms,
                        "err=0|900000 with installed ICCID",
                        ok ? ("iccid=" + info.iccid() + " bpp_mode=" +
                              (self->current_pass_.sgp22_v25_enabled
                                   ? "v2.5-sequential"
                                   : "legacy-batch"))
                           : FormatLpaError(err),
                        "Real SM-DP+ download + eUICC BPP install");
                    if (ok) {
                      PrintProfileInfo(info, "    installed: ");
                    }
                    end_op.Run();
                  });
            };

            auto run_wrong_or_valid = [self, run_valid_cc = std::move(
                                                 run_valid_cc)]() mutable {
              if (!self->config_.test_wrong_cc) {
                run_valid_cc();
                return;
              }
              const base::TimeTicks t_wrong = base::TimeTicks::Now();
              lpa::core::Lpa::DownloadOptions opts;
              opts.enable_profile = false;
              opts.confirmation_code = "WRONG-CC-0000";
              opts.allow_policy_rules = self->config_.allow_policy_rules;
              self->lpa_->DownloadProfile(
                  self->config_.activation_code, std::move(opts),
                  self->executor_.get(),
                  [self, t_wrong, run_valid_cc = std::move(run_valid_cc)](
                      lpa::proto::ProfileInfo& info, int err) mutable {
                    if (!self) {
                      return;
                    }
                    const int64_t ms =
                        (base::TimeTicks::Now() - t_wrong).InMilliseconds();
                    const bool v25 = self->current_pass_.sgp22_v25_enabled;
                    const bool is_dl_ok = IsDownloadSuccess(err);
                    if (is_dl_ok && !info.iccid().empty()) {
                      self->installed_iccid_ = info.iccid();
                      self->installed_ppr_rules_ = info.profile_policy_rules();
                    }
                    const int expected_v25 =
                        lpa::core::Lpa::kDownloadProfileError +
                        lpa::smdp::SmdpClient::kGetBoundProfilePackageError +
                        lpa::smdp::SmdpClient::kConfirmationCodeRefused;
                    const bool ok = v25 ? (err == expected_v25 &&
                                           BrilloErrorCode(err) ==
                                               hermes::kErrorMalformedResponse)
                                        : (!is_dl_ok);
                    self->RecordCheck(
                        "DownloadProfile(wrong CC)", ok, ms,
                        v25 ? base::StringPrintf(
                                  "%d -> %s", expected_v25,
                                  hermes::kErrorMalformedResponse)
                            : "legacy non-zero error",
                        FormatLpaError(err),
                        "Real SM-DP+ wrong confirmation code rejection");
                    run_valid_cc();
                  });
            };

            // Step 1: empty CC -> kNeedConfirmationCode (keeps kAuthenticated
            // transaction_ cached on this open ISD-R logical channel).
            const base::TimeTicks t_empty = base::TimeTicks::Now();
            lpa::core::Lpa::DownloadOptions empty_opts;
            empty_opts.enable_profile = false;
            empty_opts.confirmation_code = "";
            empty_opts.allow_policy_rules = self->config_.allow_policy_rules;
            self->lpa_->DownloadProfile(
                self->config_.activation_code, std::move(empty_opts),
                self->executor_.get(),
                [self, t_empty,
                 run_wrong_or_valid = std::move(run_wrong_or_valid)](
                    lpa::proto::ProfileInfo& info, int err) mutable {
                  if (!self) {
                    return;
                  }
                  if (IsDownloadSuccess(err) && !info.iccid().empty()) {
                    self->installed_iccid_ = info.iccid();
                    self->installed_ppr_rules_ = info.profile_policy_rules();
                  }
                  const int64_t ms =
                      (base::TimeTicks::Now() - t_empty).InMilliseconds();
                  const int inner = err % 1000;
                  const int mid_code = (err % 100000) - inner;
                  const bool ok =
                      (mid_code == 0 &&
                       inner == lpa::core::Lpa::kNeedConfirmationCode);
                  self->RecordCheck(
                      "DownloadProfile(empty CC -> kNeedConfirmationCode)", ok,
                      ms,
                      base::StringPrintf("mid=0 inner=%d",
                                         lpa::core::Lpa::kNeedConfirmationCode),
                      FormatLpaError(err), "Expected download error check");
                  run_wrong_or_valid();
                });
          },
          weak_factory_.GetWeakPtr()),
      std::move(done));
}

void LpaVerifyDaemon::StepPprAttemptWithoutConsent(base::OnceClosure done) {
  RunWithEuiccChannel(
      "DownloadProfile(PPR allow_policy_rules=false)", hermes::EuiccOp::INSTALL,
      base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self, SharedClosure end_op) {
            const base::TimeTicks t0 = base::TimeTicks::Now();
            lpa::core::Lpa::DownloadOptions opts;
            opts.enable_profile = false;
            opts.confirmation_code = self->config_.confirmation_code;
            opts.allow_policy_rules = false;
            self->lpa_->DownloadProfile(
                self->config_.activation_code, std::move(opts),
                self->executor_.get(),
                [self, t0, end_op = std::move(end_op)](
                    lpa::proto::ProfileInfo& info, int err) mutable {
                  if (!self) {
                    return;
                  }
                  const int64_t ms =
                      (base::TimeTicks::Now() - t0).InMilliseconds();
                  const bool v25 = self->current_pass_.sgp22_v25_enabled;
                  const bool is_dl_ok = IsDownloadSuccess(err);
                  const int expected_ppr_not_supported =
                      lpa::core::Lpa::kDownloadProfileError +
                      lpa::core::Lpa::kPprNotSupported;
                  const int expected_bpp_ppr15 =
                      lpa::core::Lpa::kDownloadProfileError +
                      lpa::card::EuiccCard::kLoadBoundProfilePackageError +
                      kEuiccErrorReasonPprNotAllowed;
                  if (is_dl_ok) {
                    if (!info.iccid().empty()) {
                      self->installed_iccid_ = info.iccid();
                      self->installed_ppr_rules_ = info.profile_policy_rules();
                    }
                    const uint32_t ppr = info.profile_policy_rules();
                    const bool has_non_update_ppr =
                        (ppr & ~lpa::data::policy_rule::kPprUpdateControl) != 0;
                    const bool rat_allows_no_consent =
                        !self->last_rat_bytes_.empty() &&
                        lpa::core::EvaluateRatForPpr(self->last_rat_bytes_, ppr,
                                                     info) ==
                            lpa::core::RatEvaluationResult::kAllowedNoConsent;
                    const bool ok = v25 && !info.iccid().empty() &&
                                    has_non_update_ppr && rat_allows_no_consent;
                    self->RecordCheck(
                        "DownloadProfile(PPR allow_policy_rules=false)", ok, ms,
                        v25 ? "installed with non-empty ICCID, non-trivial "
                              "PPR, and RAT kAllowedNoConsent, or "
                              "kPprNotSupported(10)"
                            : "legacy MUST reject any PPR with "
                              "kPprNotSupported(10)",
                        "installed iccid=" + info.iccid() +
                            " ppr=" + FormatPprBits(ppr) + " rat_no_consent=" +
                            (rat_allows_no_consent ? "true" : "false"),
                        "PPR download with allow_policy_rules=false");
                    if (!info.iccid().empty()) {
                      PrintProfileInfo(info, "    installed: ");
                    }
                  } else if (err == expected_ppr_not_supported) {
                    self->ppr_rejected_without_consent_ = true;
                    self->RecordCheck(
                        "DownloadProfile(PPR allow_policy_rules=false)",
                        BrilloErrorCode(err) == hermes::kErrorUnsupported, ms,
                        base::StringPrintf("%d -> %s",
                                           expected_ppr_not_supported,
                                           hermes::kErrorUnsupported),
                        FormatLpaError(err),
                        "PPR rejected as expected (v2.5 consent-required "
                        "uses non-terminal kPostponed)");
                  } else if (v25 && self->config_.accept_euicc_ppr_error &&
                             err == expected_bpp_ppr15) {
                    self->RecordCheck(
                        "DownloadProfile(PPR allow_policy_rules=false)", true,
                        ms,
                        "LPA passed PPR check and physical eUICC returned "
                        "LoadBPP ErrorReason=15 (pprNotAllowed)",
                        FormatLpaError(err),
                        "Standalone pprUpdateControl(0) passed LPA validation "
                        "and reached eUICC LoadBoundProfilePackage");
                  } else {
                    self->RecordCheck(
                        "DownloadProfile(PPR allow_policy_rules=false)", false,
                        ms, "err=0|900000 or kPprNotSupported(900010)",
                        FormatLpaError(err),
                        "Unexpected error during PPR download");
                  }
                  end_op.Run();
                });
          },
          weak_factory_.GetWeakPtr()),
      std::move(done));
}

void LpaVerifyDaemon::StepPprRetryWithConsent(base::OnceClosure done) {
  if (!current_pass_.sgp22_v25_enabled) {
    RecordSkip("DownloadProfile(PPR retry allow_policy_rules=true)",
               "legacy mode sends terminal CancelSession(kPprNotAllowed) on "
               "initial PPR rejection");
    std::move(done).Run();
    return;
  }
  if (!installed_iccid_.empty()) {
    RecordSkip(
        "DownloadProfile(PPR retry allow_policy_rules=true)",
        "already installed on initial attempt iccid=" + installed_iccid_);
    std::move(done).Run();
    return;
  }
  if (!ppr_rejected_without_consent_) {
    RecordSkip("DownloadProfile(PPR retry allow_policy_rules=true)",
               "initial attempt did not reject with kPprNotSupported");
    std::move(done).Run();
    return;
  }
  StepDownloadProfile("DownloadProfile(PPR retry allow_policy_rules=true)",
                      config_.confirmation_code, /*allow_policy_rules=*/true,
                      std::move(done));
}

}  // namespace hermes::tools
