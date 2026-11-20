// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <base/check.h>
#include <base/functional/bind.h>
#include <base/functional/callback.h>
#include <base/strings/stringprintf.h>
#include <base/time/time.h>
#include <chromeos/dbus/service_constants.h>
#include <google-lpa/lpa/core/lpa.h>
#include <google-lpa/lpa/data/constants.h>
#include <google-lpa/lpa/data/proto/profile_info.pb.h>

#include "hermes/hermes_common.h"
#include "hermes/tools/lpa_verify/daemon.h"
#include "hermes/tools/lpa_verify/lpa_format.h"

namespace hermes::tools {

void LpaVerifyDaemon::EnqueueToggleProfileSteps() {
  steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepToggleExistingProfile,
                                  weak_factory_.GetWeakPtr()));
}

void LpaVerifyDaemon::EnqueueResetTestProfilesSteps() {
  if (!config_.allow_destructive) {
    RecordCheck(
        "ResetTestProfiles", false, 0, "--allow_destructive=true",
        "--allow_destructive=false",
        "Safety guard: refusing ResetMemory without --allow_destructive=true");
    return;
  }
  steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepSetTestMode,
                                  weak_factory_.GetWeakPtr(), true,
                                  "SetTestMode(true for reset)"));
  steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepResetTestProfiles,
                                  weak_factory_.GetWeakPtr()));
  if (config_.flush_notifications) {
    steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepSendNotifications,
                                    weak_factory_.GetWeakPtr(),
                                    "SendNotifications(post-reset)"));
  } else {
    steps_.push_back(base::BindOnce(
        [](base::WeakPtr<LpaVerifyDaemon> self, base::OnceClosure done) {
          if (!self) {
            return;
          }
          self->RecordSkip("SendNotifications(post-reset)",
                           "--flush_notifications=false");
          std::move(done).Run();
        },
        weak_factory_.GetWeakPtr()));
  }
  steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepVerifyNoTestingProfiles,
                                  weak_factory_.GetWeakPtr()));
}

void LpaVerifyDaemon::EnqueueDeleteSingleIccidStep() {
  if (!config_.allow_destructive || config_.iccid.empty()) {
    RecordCheck("DeleteProfile", false, 0,
                "--iccid=<ICCID> and --allow_destructive=true",
                "missing guard or iccid",
                "Both --iccid and --allow_destructive=true are required");
    return;
  }
  steps_.push_back(base::BindOnce(&LpaVerifyDaemon::RunDeleteProfile,
                                  weak_factory_.GetWeakPtr(), config_.iccid));
}

void LpaVerifyDaemon::RunSetProfileEnabled(
    bool enable,
    const std::string& step_name,
    const std::string& iccid,
    base::OnceCallback<void(ProfileOpOutcome)> done,
    bool expect_auto_delete) {
  CHECK(selected_slot_.has_value());
  const uint32_t slot = *selected_slot_;
  const hermes::EuiccOp op =
      enable ? hermes::EuiccOp::ENABLE : hermes::EuiccOp::DISABLE;
  auto outcome = std::make_shared<ProfileOpOutcome>(ProfileOpOutcome::kFailed);
  RunWithEuiccChannel(
      step_name, op,
      base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self, bool enable,
             bool expect_auto_delete, std::string step_name, uint32_t slot,
             hermes::EuiccOp op, std::string iccid,
             std::shared_ptr<ProfileOpOutcome> outcome, SharedClosure end_op) {
            const base::TimeTicks t0 = base::TimeTicks::Now();
            const lpa::proto::ProfileState target_state =
                enable ? lpa::proto::ENABLED : lpa::proto::DISABLED;
            const char* state_upper = enable ? "ENABLED" : "DISABLED";
            const char* state_lower = enable ? "enabled" : "disabled";
            const char* verb_cap = enable ? "Enable" : "Disable";
            const char* verb_lower = enable ? "enable" : "disable";

            auto on_op_done = [self, t0, step_name, slot, op, iccid, outcome,
                               expect_auto_delete, target_state, state_upper,
                               state_lower, verb_cap, verb_lower,
                               end_op = std::move(end_op)](int err) mutable {
              if (!self) {
                return;
              }
              if (err != lpa::core::Lpa::kNoError) {
                self->RecordCheck(
                    step_name, false,
                    (base::TimeTicks::Now() - t0).InMilliseconds(),
                    expect_auto_delete
                        ? "err=0 and ICCID auto-deleted on disable"
                        : base::StringPrintf("err=0 and profile_state==%s",
                                             state_upper),
                    FormatLpaError(err),
                    base::StringPrintf("ES10c.%sProfile failed", verb_cap));
                end_op.Run();
                return;
              }
              *outcome = ProfileOpOutcome::kMutatedUnverified;
              self->modem_->ProcessEuiccEvent(
                  hermes::EuiccEvent(
                      slot, hermes::EuiccStep::PENDING_NOTIFICATIONS, op),
                  base::BindOnce(
                      [](base::WeakPtr<LpaVerifyDaemon> s,
                         std::string step_name, base::TimeTicks t0,
                         std::string iccid,
                         std::shared_ptr<ProfileOpOutcome> outcome,
                         bool expect_auto_delete,
                         lpa::proto::ProfileState target_state,
                         const char* state_upper, const char* state_lower,
                         const char* verb_cap, const char* verb_lower,
                         SharedClosure end_op, int notif_step_err) {
                        if (!s) {
                          return;
                        }
                        if (notif_step_err != hermes::kSuccess) {
                          s->RecordCheck(
                              step_name, false,
                              (base::TimeTicks::Now() - t0).InMilliseconds(),
                              "PENDING_NOTIFICATIONS channel reacquire=0",
                              base::StringPrintf("err=%d", notif_step_err),
                              base::StringPrintf(
                                  "Channel reacquire after %s failed",
                                  verb_lower));
                          end_op.Run();
                          return;
                        }
                        auto do_readback = [s, step_name, t0, iccid, outcome,
                                            expect_auto_delete, target_state,
                                            state_upper, state_lower, verb_cap,
                                            end_op = std::move(end_op)](
                                               int notif_err,
                                               bool flushed_notifs) mutable {
                          if (!s) {
                            return;
                          }
                          s->modem_->ClearProfilesCache();
                          s->lpa_->GetInstalledProfiles(
                              s->executor_.get(),
                              [s, step_name, t0, iccid, outcome,
                               expect_auto_delete, target_state, state_upper,
                               state_lower, verb_cap, notif_err, flushed_notifs,
                               end_op = std::move(end_op)](
                                  std::vector<lpa::proto::ProfileInfo>&
                                      profiles,
                                  int err2) mutable {
                                if (!s) {
                                  return;
                                }
                                const int64_t ms = (base::TimeTicks::Now() - t0)
                                                       .InMilliseconds();
                                bool matched = false;
                                if (err2 == lpa::core::Lpa::kNoError) {
                                  if (expect_auto_delete) {
                                    bool still_present = false;
                                    for (const auto& p : profiles) {
                                      if (p.iccid() == iccid) {
                                        still_present = true;
                                      }
                                    }
                                    matched = !still_present;
                                  } else {
                                    for (const auto& p : profiles) {
                                      if (p.iccid() == iccid &&
                                          p.profile_state() == target_state) {
                                        matched = true;
                                      }
                                    }
                                  }
                                }
                                const bool notif_ok =
                                    !flushed_notifs ||
                                    notif_err == lpa::core::Lpa::kNoError;
                                const bool passed =
                                    err2 == lpa::core::Lpa::kNoError &&
                                    matched && notif_ok;
                                if (passed) {
                                  *outcome = ProfileOpOutcome::kVerified;
                                }
                                const char* result_key = expect_auto_delete
                                                             ? "removed"
                                                             : state_lower;
                                const std::string actual =
                                    err2 != lpa::core::Lpa::kNoError
                                        ? base::StringPrintf(
                                              "iccid=%s readback_err=%s "
                                              "notif_err=%s",
                                              iccid.c_str(),
                                              FormatLpaError(err2).c_str(),
                                              FormatLpaError(notif_err).c_str())
                                        : base::StringPrintf(
                                              "iccid=%s %s=%s notif=%s",
                                              iccid.c_str(), result_key,
                                              matched ? "true" : "false",
                                              flushed_notifs
                                                  ? FormatLpaError(notif_err)
                                                        .c_str()
                                                  : "skipped");
                                const std::string expected =
                                    expect_auto_delete
                                        ? "ICCID absent after PPR3 disable"
                                        : base::StringPrintf(
                                              "profile_state==%s", state_upper);
                                const std::string details_prefix =
                                    expect_auto_delete
                                        ? "Disable PPR3(deleteAfterDisabling)"
                                        : std::string(verb_cap);
                                s->RecordCheck(
                                    step_name, passed, ms, expected, actual,
                                    details_prefix +
                                        (flushed_notifs
                                             ? " + SIM refresh + notifications "
                                               "+ readback"
                                             : " + SIM refresh + readback"));
                                end_op.Run();
                              });
                        };
                        if (s->config_.flush_notifications) {
                          s->lpa_->SendNotifications(
                              s->executor_.get(),
                              [do_readback = std::move(do_readback)](
                                  int notif_err) mutable {
                                do_readback(notif_err, /*flushed_notifs=*/true);
                              });
                        } else {
                          do_readback(lpa::core::Lpa::kNoError,
                                      /*flushed_notifs=*/false);
                        }
                      },
                      self, step_name, t0, iccid, outcome, expect_auto_delete,
                      target_state, state_upper, state_lower, verb_cap,
                      verb_lower, std::move(end_op)));
            };

            if (enable) {
              self->lpa_->EnableProfile(iccid, self->executor_.get(),
                                        std::move(on_op_done));
            } else {
              self->lpa_->DisableProfile(iccid, self->executor_.get(),
                                         std::move(on_op_done));
            }
          },
          weak_factory_.GetWeakPtr(), enable, expect_auto_delete, step_name,
          slot, op, iccid, outcome),
      base::BindOnce(
          [](std::shared_ptr<ProfileOpOutcome> res,
             base::OnceCallback<void(ProfileOpOutcome)> cb) {
            std::move(cb).Run(*res);
          },
          outcome, std::move(done)));
}

void LpaVerifyDaemon::RunDuplicateProfileStateGuard(
    bool enable,
    const std::string& step_name,
    const std::string& iccid,
    base::OnceClosure done) {
  const hermes::EuiccOp op =
      enable ? hermes::EuiccOp::ENABLE : hermes::EuiccOp::DISABLE;
  RunWithEuiccChannel(
      step_name, op,
      base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self, bool enable,
             std::string step_name, std::string iccid, SharedClosure end_op) {
            const base::TimeTicks t0 = base::TimeTicks::Now();
            auto on_done = [self, enable, step_name, t0,
                            end_op = std::move(end_op)](int err) mutable {
              if (!self) {
                return;
              }
              const int64_t ms = (base::TimeTicks::Now() - t0).InMilliseconds();
              const int expected_err =
                  enable ? (lpa::core::Lpa::kEnableProfileError +
                            lpa::core::Lpa::kProfileAlreadyEnabled)
                         : (lpa::core::Lpa::kDisableProfileError +
                            lpa::core::Lpa::kProfileAlreadyDisabled);
              const char* expected_dbus = enable
                                              ? hermes::kErrorAlreadyEnabled
                                              : hermes::kErrorAlreadyDisabled;
              const bool ok =
                  err == expected_err && BrilloErrorCode(err) == expected_dbus;
              self->RecordCheck(
                  step_name, ok, ms,
                  base::StringPrintf("%d -> %s", expected_err, expected_dbus),
                  FormatLpaError(err),
                  enable ? "Duplicate enable guard"
                         : "Duplicate disable guard");
              end_op.Run();
            };
            if (enable) {
              self->lpa_->EnableProfile(iccid, self->executor_.get(),
                                        std::move(on_done));
            } else {
              self->lpa_->DisableProfile(iccid, self->executor_.get(),
                                         std::move(on_done));
            }
          },
          weak_factory_.GetWeakPtr(), enable, step_name, iccid),
      std::move(done));
}

void LpaVerifyDaemon::StepToggleExistingProfile(base::OnceClosure done) {
  struct ToggleTarget {
    std::string iccid;
    bool initially_enabled = false;
    bool skip_or_failed = false;
  };
  auto target = std::make_shared<ToggleTarget>();

  RunWithEuiccChannel(
      "ToggleProfile(discover)", hermes::EuiccOp::REFRESH_INSTALLED,
      base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self,
             std::shared_ptr<ToggleTarget> target, SharedClosure end_op) {
            self->modem_->ClearProfilesCache();
            const base::TimeTicks t0 = base::TimeTicks::Now();
            self->lpa_->GetInstalledProfiles(
                self->executor_.get(),
                [self, t0, target, end_op = std::move(end_op)](
                    std::vector<lpa::proto::ProfileInfo>& profiles,
                    int err) mutable {
                  if (!self) {
                    return;
                  }
                  if (err != lpa::core::Lpa::kNoError) {
                    self->RecordCheck(
                        "ToggleProfile", false,
                        (base::TimeTicks::Now() - t0).InMilliseconds(), "err=0",
                        FormatLpaError(err),
                        "Failed to list installed profiles for toggle check");
                    target->skip_or_failed = true;
                    end_op.Run();
                    return;
                  }
                  // Never disable profiles with PPR1 (doNotDisable) or legacy
                  // PPR3 (deleteAfterDisabling, which auto-deletes on disable).
                  constexpr uint32_t kDisableRestrictedMask =
                      lpa::data::policy_rule::kDoNotDisable |
                      lpa::data::policy_rule::kDeleteAfterDisabling;

                  for (const auto& p : profiles) {
                    if (p.profile_state() == lpa::proto::ENABLED) {
                      if ((p.profile_policy_rules() & kDisableRestrictedMask) !=
                          0) {
                        self->RecordSkip(
                            "ToggleProfile",
                            "active profile " + p.iccid() +
                                " restricts disable (" +
                                FormatPprBits(p.profile_policy_rules()) + ")");
                        target->skip_or_failed = true;
                      } else {
                        target->iccid = p.iccid();
                        target->initially_enabled = true;
                      }
                      end_op.Run();
                      return;
                    }
                  }

                  for (const auto& p : profiles) {
                    if ((p.profile_policy_rules() & kDisableRestrictedMask) ==
                        0) {
                      target->iccid = p.iccid();
                      target->initially_enabled = false;
                      end_op.Run();
                      return;
                    }
                  }

                  self->RecordSkip(
                      "ToggleProfile",
                      profiles.empty()
                          ? "no installed profiles to toggle"
                          : "all installed profiles restrict disable "
                            "(PPR1/PPR3)");
                  target->skip_or_failed = true;
                  end_op.Run();
                });
          },
          weak_factory_.GetWeakPtr(), target),
      base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self,
             std::shared_ptr<ToggleTarget> target, base::OnceClosure done) {
            if (!self) {
              return;
            }
            if (target->skip_or_failed || target->iccid.empty()) {
              std::move(done).Run();
              return;
            }
            const std::string iccid = target->iccid;
            const bool first_enable = !target->initially_enabled;
            const std::string first_step = first_enable
                                               ? "ToggleProfile: Enable"
                                               : "ToggleProfile: Disable";
            const std::string first_dup_step =
                first_enable ? "ToggleProfile: Enable(already enabled)"
                             : "ToggleProfile: Disable(already disabled)";
            const std::string restore_step =
                first_enable ? "ToggleProfile: Restore(Disable)"
                             : "ToggleProfile: Restore(Enable)";
            const std::string restore_dup_step =
                first_enable ? "ToggleProfile: Disable(already disabled)"
                             : "ToggleProfile: Enable(already enabled)";

            self->RunSetProfileEnabled(
                first_enable, first_step, iccid,
                base::BindOnce(
                    [](base::WeakPtr<LpaVerifyDaemon> s, bool first_enable,
                       std::string iccid, std::string first_dup_step,
                       std::string restore_step, std::string restore_dup_step,
                       base::OnceClosure done, ProfileOpOutcome outcome) {
                      if (!s) {
                        return;
                      }
                      if (outcome == ProfileOpOutcome::kFailed) {
                        std::move(done).Run();
                        return;
                      }
                      base::OnceClosure run_restore = base::BindOnce(
                          [](base::WeakPtr<LpaVerifyDaemon> s2,
                             bool restore_enable, std::string iccid,
                             std::string restore_step,
                             std::string restore_dup_step,
                             base::OnceClosure done) {
                            if (!s2) {
                              return;
                            }
                            s2->RunSetProfileEnabled(
                                restore_enable, restore_step, iccid,
                                base::BindOnce(
                                    [](base::WeakPtr<LpaVerifyDaemon> s3,
                                       bool restore_enable, std::string iccid,
                                       std::string restore_dup_step,
                                       base::OnceClosure done,
                                       ProfileOpOutcome restore_outcome) {
                                      if (!s3) {
                                        return;
                                      }
                                      if (restore_outcome !=
                                          ProfileOpOutcome::kVerified) {
                                        std::move(done).Run();
                                        return;
                                      }
                                      s3->RunDuplicateProfileStateGuard(
                                          restore_enable, restore_dup_step,
                                          iccid, std::move(done));
                                    },
                                    s2, restore_enable, iccid, restore_dup_step,
                                    std::move(done)));
                          },
                          s, !first_enable, iccid, restore_step,
                          restore_dup_step, std::move(done));

                      // Always attempt Restore even if readback/notifications
                      // failed (kMutatedUnverified), but only exercise the
                      // duplicate-state guard when the new state was verified.
                      if (outcome == ProfileOpOutcome::kVerified) {
                        s->RunDuplicateProfileStateGuard(
                            first_enable, first_dup_step, iccid,
                            std::move(run_restore));
                      } else {
                        std::move(run_restore).Run();
                      }
                    },
                    self, first_enable, iccid, first_dup_step, restore_step,
                    restore_dup_step, std::move(done)));
          },
          weak_factory_.GetWeakPtr(), target, std::move(done)));
}

void LpaVerifyDaemon::StepSetNicknameAndVerify(const std::string& nickname,
                                               base::OnceClosure done) {
  const std::string step_name = "SetProfileNickname(" + nickname + ")";
  if (installed_iccid_.empty()) {
    RecordSkip(step_name, "no installed profile");
    std::move(done).Run();
    return;
  }
  RunWithEuiccChannel(
      step_name, hermes::EuiccOp::RENAME,
      base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self, std::string step_name,
             std::string nickname, SharedClosure end_op) {
            const base::TimeTicks t0 = base::TimeTicks::Now();
            const std::string iccid = self->installed_iccid_;
            self->lpa_->SetProfileNickname(
                iccid, nickname, self->executor_.get(),
                [self, t0, step_name, iccid, nickname,
                 end_op = std::move(end_op)](int err) mutable {
                  if (!self) {
                    return;
                  }
                  if (err != lpa::core::Lpa::kNoError) {
                    self->RecordCheck(
                        step_name, false,
                        (base::TimeTicks::Now() - t0).InMilliseconds(),
                        "err=0 and readback=\"" + nickname + "\"",
                        "SetProfileNickname err=" + FormatLpaError(err),
                        "ES10c.SetNickname failed");
                    end_op.Run();
                    return;
                  }
                  self->modem_->ClearProfilesCache();
                  self->lpa_->GetInstalledProfiles(
                      self->executor_.get(),
                      [self, t0, step_name, iccid, nickname,
                       end_op = std::move(end_op)](
                          std::vector<lpa::proto::ProfileInfo>& profiles,
                          int err2) mutable {
                        if (!self) {
                          return;
                        }
                        const int64_t ms =
                            (base::TimeTicks::Now() - t0).InMilliseconds();
                        std::string observed = "<not-found>";
                        bool matched = false;
                        if (err2 == lpa::core::Lpa::kNoError) {
                          for (const auto& p : profiles) {
                            if (p.iccid() == iccid) {
                              observed = p.profile_nickname();
                              matched = (observed == nickname);
                              break;
                            }
                          }
                        }
                        const std::string actual =
                            err2 != lpa::core::Lpa::kNoError
                                ? "readback_err=" + FormatLpaError(err2)
                                : "readback=\"" + observed + "\"";
                        self->RecordCheck(
                            step_name,
                            err2 == lpa::core::Lpa::kNoError && matched, ms,
                            "readback=\"" + nickname + "\"", actual,
                            "ES10c.SetNickname + fresh readback");
                        end_op.Run();
                      });
                });
          },
          weak_factory_.GetWeakPtr(), step_name, nickname),
      std::move(done));
}

void LpaVerifyDaemon::StepEnableInstalledProfile(base::OnceClosure done) {
  if (installed_iccid_.empty()) {
    RecordSkip("EnableProfile", "no installed profile");
    std::move(done).Run();
    return;
  }
  RunSetProfileEnabled(
      /*enable=*/true, "EnableProfile", installed_iccid_,
      base::BindOnce(
          [](base::OnceClosure cb, ProfileOpOutcome) { std::move(cb).Run(); },
          std::move(done)));
}

void LpaVerifyDaemon::StepEnableAlreadyEnabled(base::OnceClosure done) {
  if (installed_iccid_.empty()) {
    RecordSkip("EnableProfile(already enabled)", "no installed profile");
    std::move(done).Run();
    return;
  }
  RunDuplicateProfileStateGuard(/*enable=*/true,
                                "EnableProfile(already enabled)",
                                installed_iccid_, std::move(done));
}

void LpaVerifyDaemon::StepDisableInstalledProfile(base::OnceClosure done) {
  if (installed_iccid_.empty()) {
    RecordSkip("DisableProfile", "no installed profile");
    std::move(done).Run();
    return;
  }
  RunSetProfileEnabled(
      /*enable=*/false, "DisableProfile", installed_iccid_,
      base::BindOnce(
          [](base::OnceClosure cb, ProfileOpOutcome) { std::move(cb).Run(); },
          std::move(done)));
}

void LpaVerifyDaemon::StepDisableAlreadyDisabled(base::OnceClosure done) {
  if (installed_iccid_.empty()) {
    RecordSkip("DisableProfile(already disabled)", "no installed profile");
    std::move(done).Run();
    return;
  }
  RunDuplicateProfileStateGuard(/*enable=*/false,
                                "DisableProfile(already disabled)",
                                installed_iccid_, std::move(done));
}

void LpaVerifyDaemon::RunDeleteProfile(const std::string& iccid,
                                       base::OnceClosure done) {
  struct DeleteCheckState {
    bool is_enabled = false;
    bool delete_after_disabling = false;
    bool list_succeeded = false;
    bool can_delete = false;
  };
  auto state = std::make_shared<DeleteCheckState>();
  // If the target profile is ENABLED, disable it first via RunSetProfileEnabled
  // so SIM refresh + PENDING_NOTIFICATIONS channel reacquire runs before
  // ES10c.DeleteProfile (instead of letting Lpa::DeleteProfile trigger an
  // unhandled SIM refresh mid-channel).
  RunWithEuiccChannel(
      "DeleteProfile(check state)", hermes::EuiccOp::REFRESH_INSTALLED,
      base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self, std::string iccid,
             std::shared_ptr<DeleteCheckState> state, SharedClosure end_op) {
            self->modem_->ClearProfilesCache();
            const base::TimeTicks t0 = base::TimeTicks::Now();
            self->lpa_->GetInstalledProfiles(
                self->executor_.get(),
                [self, t0, iccid, state, end_op = std::move(end_op)](
                    std::vector<lpa::proto::ProfileInfo>& profiles,
                    int err) mutable {
                  if (!self) {
                    return;
                  }
                  const int64_t ms =
                      (base::TimeTicks::Now() - t0).InMilliseconds();
                  if (err != lpa::core::Lpa::kNoError) {
                    self->RecordCheck(
                        "DeleteProfile", false, ms, "err=0",
                        FormatLpaError(err),
                        "Failed to query profile state before DeleteProfile");
                    end_op.Run();
                    return;
                  }
                  state->list_succeeded = true;
                  const lpa::proto::ProfileInfo* target = nullptr;
                  for (const auto& p : profiles) {
                    if (p.iccid() == iccid) {
                      target = &p;
                      break;
                    }
                  }
                  if (!target) {
                    self->RecordCheck("DeleteProfile", false, ms,
                                      "target ICCID installed",
                                      "iccid=" + iccid + " not found",
                                      "Target ICCID not present on eUICC");
                    end_op.Run();
                    return;
                  }
                  const uint32_t ppr = target->profile_policy_rules();
                  state->is_enabled =
                      target->profile_state() == lpa::proto::ENABLED;
                  state->delete_after_disabling =
                      (ppr & lpa::data::policy_rule::kDeleteAfterDisabling) !=
                      0;
                  if (ppr & lpa::data::policy_rule::kDoNotDelete) {
                    self->RecordCheck("DeleteProfile", false, ms,
                                      "profile without PPR2(doNotDelete)",
                                      "ppr=" + FormatPprBits(ppr),
                                      "Refusing to mutate/delete profile "
                                      "protected by PPR2(doNotDelete)");
                    end_op.Run();
                    return;
                  }
                  if (state->is_enabled &&
                      (ppr & lpa::data::policy_rule::kDoNotDisable)) {
                    self->RecordCheck(
                        "DeleteProfile", false, ms,
                        "enabled profile without PPR1",
                        "ppr=" + FormatPprBits(ppr),
                        "Refusing to disable/delete active "
                        "profile protected by PPR1(doNotDisable)");
                    end_op.Run();
                    return;
                  }
                  const bool is_operational =
                      !target->has_profile_class() ||
                      target->profile_class() == lpa::proto::OPERATIONAL;
                  if (self->config_.mode == "delete" &&
                      iccid != self->installed_iccid_ && is_operational &&
                      !self->config_.allow_operational_delete) {
                    self->RecordCheck(
                        "DeleteProfile", false, ms,
                        "--allow_operational_delete=true for OPERATIONAL "
                        "profile",
                        "iccid=" + iccid + " class=OPERATIONAL",
                        "Safety guard: pass --allow_operational_delete=true to "
                        "delete a pre-existing OPERATIONAL profile");
                    end_op.Run();
                    return;
                  }
                  state->can_delete = true;
                  end_op.Run();
                });
          },
          weak_factory_.GetWeakPtr(), iccid, state),
      base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self, std::string iccid,
             std::shared_ptr<DeleteCheckState> state, base::OnceClosure done) {
            if (!self) {
              return;
            }
            if (!state->list_succeeded || !state->can_delete) {
              std::move(done).Run();
              return;
            }
            if (state->is_enabled && state->delete_after_disabling) {
              // Disabling an enabled PPR3(deleteAfterDisabling) profile under
              // EuiccOp::DISABLE + PENDING_NOTIFICATIONS causes the eUICC to
              // auto-delete it; verify absence on fresh readback instead of
              // calling Lpa::DeleteProfile().
              self->RunSetProfileEnabled(
                  /*enable=*/false, "DeleteProfile", iccid,
                  base::BindOnce([](base::OnceClosure d,
                                    ProfileOpOutcome) { std::move(d).Run(); },
                                 std::move(done)),
                  /*expect_auto_delete=*/true);
              return;
            }
            if (state->is_enabled) {
              self->RunSetProfileEnabled(
                  /*enable=*/false, "DeleteProfile(pre-disable)", iccid,
                  base::BindOnce(
                      [](base::WeakPtr<LpaVerifyDaemon> s, std::string iccid,
                         base::OnceClosure done, ProfileOpOutcome outcome) {
                        if (!s) {
                          return;
                        }
                        if (outcome != ProfileOpOutcome::kVerified) {
                          std::move(done).Run();
                          return;
                        }
                        s->RunDeleteProfileAfterDisable(iccid, std::move(done));
                      },
                      self, iccid, std::move(done)));
              return;
            }
            self->RunDeleteProfileAfterDisable(iccid, std::move(done));
          },
          weak_factory_.GetWeakPtr(), iccid, state, std::move(done)));
}

void LpaVerifyDaemon::RunDeleteProfileAfterDisable(const std::string& iccid,
                                                   base::OnceClosure done) {
  RunWithEuiccChannel(
      "DeleteProfile", hermes::EuiccOp::UNINSTALL,
      base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self, std::string iccid,
             SharedClosure end_op) {
            const base::TimeTicks t0 = base::TimeTicks::Now();
            self->lpa_->DeleteProfile(
                iccid, self->executor_.get(),
                [self, t0, iccid, end_op = std::move(end_op)](int err) mutable {
                  if (!self) {
                    return;
                  }
                  if (err != lpa::core::Lpa::kNoError) {
                    self->RecordCheck(
                        "DeleteProfile", false,
                        (base::TimeTicks::Now() - t0).InMilliseconds(),
                        "err=0 and ICCID removed", FormatLpaError(err),
                        "ES10c.DeleteProfile failed");
                    end_op.Run();
                    return;
                  }
                  auto do_readback = [self, t0, iccid,
                                      end_op = std::move(end_op)](
                                         int notif_err,
                                         bool flushed_notifs) mutable {
                    if (!self) {
                      return;
                    }
                    self->modem_->ClearProfilesCache();
                    self->lpa_->GetInstalledProfiles(
                        self->executor_.get(),
                        [self, t0, iccid, notif_err, flushed_notifs,
                         end_op = std::move(end_op)](
                            std::vector<lpa::proto::ProfileInfo>& profiles,
                            int err2) mutable {
                          if (!self) {
                            return;
                          }
                          const int64_t ms =
                              (base::TimeTicks::Now() - t0).InMilliseconds();
                          bool still_present = false;
                          if (err2 == lpa::core::Lpa::kNoError) {
                            for (const auto& p : profiles) {
                              if (p.iccid() == iccid) {
                                still_present = true;
                              }
                            }
                          }
                          const bool notif_ok =
                              !flushed_notifs ||
                              notif_err == lpa::core::Lpa::kNoError;
                          const std::string actual =
                              err2 != lpa::core::Lpa::kNoError
                                  ? base::StringPrintf(
                                        "iccid=%s readback_err=%s notif_err=%s",
                                        iccid.c_str(),
                                        FormatLpaError(err2).c_str(),
                                        FormatLpaError(notif_err).c_str())
                                  : base::StringPrintf(
                                        "iccid=%s removed=%s notif=%s",
                                        iccid.c_str(),
                                        still_present ? "false" : "true",
                                        flushed_notifs
                                            ? FormatLpaError(notif_err).c_str()
                                            : "skipped");
                          self->RecordCheck(
                              "DeleteProfile",
                              err2 == lpa::core::Lpa::kNoError &&
                                  !still_present && notif_ok,
                              ms, "ICCID absent after delete", actual,
                              flushed_notifs
                                  ? "Delete + notification flush + readback"
                                  : "Delete + readback");
                          end_op.Run();
                        });
                  };
                  if (self->config_.flush_notifications) {
                    self->lpa_->SendNotifications(
                        self->executor_.get(),
                        [do_readback =
                             std::move(do_readback)](int notif_err) mutable {
                          do_readback(notif_err, /*flushed_notifs=*/true);
                        });
                  } else {
                    do_readback(lpa::core::Lpa::kNoError,
                                /*flushed_notifs=*/false);
                  }
                });
          },
          weak_factory_.GetWeakPtr(), iccid),
      std::move(done));
}

void LpaVerifyDaemon::StepCleanupInstalledProfile(base::OnceClosure done) {
  if (installed_iccid_.empty()) {
    RecordSkip("DeleteProfile", "no profile to delete");
    std::move(done).Run();
    return;
  }
  if (!config_.cleanup_after_install) {
    RecordSkip("DeleteProfile",
               "--cleanup_after_install=false; kept iccid=" + installed_iccid_);
    std::move(done).Run();
    return;
  }
  if (!config_.allow_destructive) {
    RecordSkip("DeleteProfile",
               "--allow_destructive=false; kept iccid=" + installed_iccid_ +
                   " (delete later via --mode=delete --iccid=" +
                   installed_iccid_ + " --allow_destructive=true)");
    std::move(done).Run();
    return;
  }
  if (installed_ppr_rules_ & lpa::data::policy_rule::kDoNotDelete) {
    RecordSkip("DeleteProfile", "installed profile has PPR2(doNotDelete): " +
                                    FormatPprBits(installed_ppr_rules_));
    std::move(done).Run();
    return;
  }
  RunDeleteProfile(installed_iccid_, std::move(done));
}

void LpaVerifyDaemon::StepResetTestProfiles(base::OnceClosure done) {
  RunWithEuiccChannel(
      "ResetMemory(test profiles)", hermes::EuiccOp::RESET_MEMORY,
      base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self, SharedClosure end_op) {
            auto run_reset = [self, end_op = std::move(end_op)](
                                 bool expect_sim_refresh) mutable {
              const base::TimeTicks t0 = base::TimeTicks::Now();
              self->lpa_->ResetMemory(
                  lpa::data::reset_options::kDeleteFieldLoadedTestProfiles,
                  /*reset_uicc=*/false, self->executor_.get(),
                  [self, t0, expect_sim_refresh,
                   end_op = std::move(end_op)](int err) mutable {
                    if (!self) {
                      return;
                    }
                    const int64_t ms =
                        (base::TimeTicks::Now() - t0).InMilliseconds();
                    if (err != lpa::core::Lpa::kNoError) {
                      self->RecordCheck(
                          "ResetMemory(test profiles)", false, ms, "err=0",
                          FormatLpaError(err),
                          "ES10c.eUICCMemoryReset (test profiles)");
                      end_op.Run();
                      return;
                    }
                    if (!expect_sim_refresh) {
                      self->RecordCheck(
                          "ResetMemory(test profiles)", true, ms, "err=0",
                          "reset=0 (no enabled TESTING profile; no SIM "
                          "refresh)",
                          "ES10c.eUICCMemoryReset (test profiles)");
                      end_op.Run();
                      return;
                    }
                    // Deleting an enabled TESTING profile triggers a proactive
                    // UICC refresh; run PENDING_NOTIFICATIONS to wait for card
                    // readiness and reacquire the ISD-R channel before closing.
                    self->modem_->ProcessEuiccEvent(
                        hermes::EuiccEvent(
                            *self->selected_slot_,
                            hermes::EuiccStep::PENDING_NOTIFICATIONS,
                            hermes::EuiccOp::RESET_MEMORY),
                        base::BindOnce(
                            [](base::WeakPtr<LpaVerifyDaemon> s,
                               int64_t reset_ms, SharedClosure finish_op,
                               int notif_step_err) {
                              if (!s) {
                                return;
                              }
                              s->RecordCheck(
                                  "ResetMemory(test profiles)",
                                  notif_step_err == hermes::kSuccess, reset_ms,
                                  "err=0 and PENDING_NOTIFICATIONS=0",
                                  base::StringPrintf("reset=0 reacquire=%d",
                                                     notif_step_err),
                                  "ES10c.eUICCMemoryReset + SIM refresh "
                                  "recovery");
                              finish_op.Run();
                            },
                            self, ms, std::move(end_op)));
                  });
            };
            // Inspect profiles before ResetMemory so we only wait for a
            // proactive SIM refresh (PENDING_NOTIFICATIONS) when an ENABLED
            // TESTING profile is present; resetting only disabled profiles does
            // not emit an MBIM SUBSCRIBER_READY_STATUS indication.
            self->modem_->ClearProfilesCache();
            self->modem_->GetProfilesInfo(
                self->executor_.get(),
                [self, run_reset = std::move(run_reset)](
                    std::vector<lpa::proto::ProfileInfo>& profiles,
                    int err) mutable {
                  if (!self) {
                    return;
                  }
                  bool has_enabled_testing =
                      (err != lpa::card::EuiccCard::kNoError);
                  if (err == lpa::card::EuiccCard::kNoError) {
                    for (const auto& p : profiles) {
                      if (p.has_profile_class() &&
                          p.profile_class() == lpa::proto::TESTING &&
                          p.has_profile_state() &&
                          p.profile_state() == lpa::proto::ENABLED) {
                        has_enabled_testing = true;
                        break;
                      }
                    }
                  }
                  run_reset(has_enabled_testing);
                });
          },
          weak_factory_.GetWeakPtr()),
      std::move(done));
}

void LpaVerifyDaemon::StepVerifyNoTestingProfiles(base::OnceClosure done) {
  RunWithEuiccChannel(
      "ResetMemory(verify 0 testing profiles)",
      hermes::EuiccOp::REFRESH_INSTALLED,
      base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self, SharedClosure end_op) {
            self->modem_->ClearProfilesCache();
            const base::TimeTicks t0 = base::TimeTicks::Now();
            self->lpa_->GetInstalledProfiles(
                self->executor_.get(),
                [self, t0, end_op = std::move(end_op)](
                    std::vector<lpa::proto::ProfileInfo>& profiles,
                    int err) mutable {
                  if (!self) {
                    return;
                  }
                  const int64_t ms =
                      (base::TimeTicks::Now() - t0).InMilliseconds();
                  size_t testing_count = 0;
                  if (err == lpa::core::Lpa::kNoError) {
                    for (const auto& p : profiles) {
                      PrintProfileInfo(p, "  [post-reset] ");
                      if (p.has_profile_class() &&
                          p.profile_class() == lpa::proto::TESTING) {
                        testing_count++;
                      }
                    }
                    std::cout << std::flush;
                  }
                  const bool ok =
                      err == lpa::core::Lpa::kNoError && testing_count == 0;
                  self->RecordCheck(
                      "ResetMemory(verify 0 testing profiles)", ok, ms,
                      "err=0 testing_profiles=0",
                      err == lpa::core::Lpa::kNoError
                          ? base::StringPrintf("total=%zu testing=%zu",
                                               profiles.size(), testing_count)
                          : FormatLpaError(err),
                      "Post-reset readback confirming zero TESTING profiles");
                  end_op.Run();
                });
          },
          weak_factory_.GetWeakPtr()),
      std::move(done));
}

}  // namespace hermes::tools
