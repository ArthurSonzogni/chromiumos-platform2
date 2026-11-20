// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <base/functional/bind.h>
#include <base/functional/callback.h>
#include <base/strings/stringprintf.h>
#include <base/time/time.h>
#include <google-lpa/lpa/core/lpa.h>
#include <google-lpa/lpa/data/proto/euicc_info_1.pb.h>
#include <google-lpa/lpa/data/proto/profile_info.pb.h>

#include "hermes/tools/lpa_verify/daemon.h"
#include "hermes/tools/lpa_verify/lpa_format.h"

namespace hermes::tools {

void LpaVerifyDaemon::EnqueueStressSteps() {
  steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepStressConcurrentQueue,
                                  weak_factory_.GetWeakPtr()));
  steps_.push_back(
      base::BindOnce(&LpaVerifyDaemon::StepStressCallbackReentrancy,
                     weak_factory_.GetWeakPtr()));
  steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepStressTeardownCycles,
                                  weak_factory_.GetWeakPtr()));
  // StepStressTeardownCycles recreates lpa_, whose constructor defaults
  // test_mode_enabled_ to true. Restore --test_mode=false for subsequent steps.
  if (!config_.test_mode) {
    steps_.push_back(base::BindOnce(&LpaVerifyDaemon::StepSetTestMode,
                                    weak_factory_.GetWeakPtr(), false,
                                    "SetTestMode(post-stress restore)"));
  }
}

void LpaVerifyDaemon::StepStressConcurrentQueue(base::OnceClosure done) {
  RunWithEuiccChannel(
      "Stress: ConcurrentQueue(3x)", hermes::EuiccOp::UNKNOWN,
      base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self, SharedClosure end_op) {
            const base::TimeTicks t0 = base::TimeTicks::Now();
            struct QueueState {
              std::vector<int> completion_order;
              int err0 = -1;
              int err1 = -1;
              int err2 = -1;
              size_t eid_len = 0;
              int remaining = 3;
            };
            auto st = std::make_shared<QueueState>();
            auto check_done = [self, t0, st, end_op]() {
              if (--st->remaining != 0) {
                return;
              }
              if (!self) {
                return;
              }
              const int64_t ms = (base::TimeTicks::Now() - t0).InMilliseconds();
              const std::vector<int> expected_order = {0, 1, 2};
              const bool ok =
                  (st->completion_order == expected_order && st->err0 == 0 &&
                   st->err1 == 0 && st->err2 == 0 && st->eid_len == 32);
              std::ostringstream ord;
              for (size_t i = 0; i < st->completion_order.size(); ++i) {
                if (i > 0) {
                  ord << "->";
                }
                ord << st->completion_order[i];
              }
              self->RecordCheck(
                  "Stress: ConcurrentQueue(3x)", ok, ms,
                  "FIFO order=0->1->2 errs=0,0,0 eid_len=32",
                  base::StringPrintf("order=%s errs=%d,%d,%d eid_len=%zu",
                                     ord.str().c_str(), st->err0, st->err1,
                                     st->err2, st->eid_len),
                  "Lpa command queue & Looper synchronization under real "
                  "modem latency");
              end_op.Run();
            };

            // Fire 3 commands back-to-back without waiting so cmd_queue_ queues
            // multiple concurrent requests.
            self->lpa_->GetEid(self->executor_.get(),
                               [st, check_done](std::string& eid, int err) {
                                 st->err0 = err;
                                 st->eid_len = eid.size();
                                 st->completion_order.push_back(0);
                                 check_done();
                               });
            self->lpa_->GetEuiccInfo1(
                self->executor_.get(),
                [st, check_done](lpa::proto::EuiccInfo1& /*info*/, int err) {
                  st->err1 = err;
                  st->completion_order.push_back(1);
                  check_done();
                });
            self->lpa_->GetInstalledProfiles(
                self->executor_.get(),
                [st, check_done](std::vector<lpa::proto::ProfileInfo>& /*p*/,
                                 int err) {
                  st->err2 = err;
                  st->completion_order.push_back(2);
                  check_done();
                });
          },
          weak_factory_.GetWeakPtr()),
      std::move(done));
}

void LpaVerifyDaemon::StepStressCallbackReentrancy(base::OnceClosure done) {
  RunWithEuiccChannel(
      "Stress: CallbackReentrancy", hermes::EuiccOp::UNKNOWN,
      base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self, SharedClosure end_op) {
            const base::TimeTicks t0 = base::TimeTicks::Now();
            self->lpa_->GetEid(
                self->executor_.get(), [self, t0, end_op = std::move(end_op)](
                                           std::string& eid, int err1) mutable {
                  if (!self) {
                    return;
                  }
                  if (err1 != lpa::core::Lpa::kNoError) {
                    self->RecordCheck(
                        "Stress: CallbackReentrancy", false,
                        (base::TimeTicks::Now() - t0).InMilliseconds(),
                        "err1=0 then re-entrant GetInstalledProfiles=0",
                        "err1=" + FormatLpaError(err1), "Outer GetEid failed");
                    end_op.Run();
                    return;
                  }
                  // Verify pre-callback cleanup before issuing the re-entrant
                  // Lpa call synchronously inside the user callback.
                  const bool idle_before = self->lpa_->IsLpaIdle();
                  self->lpa_->GetInstalledProfiles(
                      self->executor_.get(),
                      [self, t0, eid, idle_before, end_op = std::move(end_op)](
                          std::vector<lpa::proto::ProfileInfo>& profs,
                          int err2) mutable {
                        if (!self) {
                          return;
                        }
                        const int64_t ms =
                            (base::TimeTicks::Now() - t0).InMilliseconds();
                        const bool idle_after = self->lpa_->IsLpaIdle();
                        const bool ok =
                            (err2 == lpa::core::Lpa::kNoError &&
                             eid.size() == 32 && idle_before && idle_after);
                        self->RecordCheck(
                            "Stress: CallbackReentrancy", ok, ms,
                            "re-entrant err2=0 eid_len=32 idle_before=1 "
                            "idle_after=1",
                            base::StringPrintf(
                                "err2=%s eid_len=%zu profiles=%zu "
                                "idle_before=%d idle_after=%d",
                                FormatLpaError(err2).c_str(), eid.size(),
                                profs.size(), idle_before, idle_after),
                            "Lpa state cleanup prior to user callback");
                        end_op.Run();
                      });
                });
          },
          weak_factory_.GetWeakPtr()),
      std::move(done));
}

void LpaVerifyDaemon::RunTeardownCycle(int iter,
                                       base::TimeTicks t0,
                                       SharedClosure end_op) {
  if (iter >= 3) {
    RecordCheck("Stress: LpaTeardownCycles(3x)", true,
                (base::TimeTicks::Now() - t0).InMilliseconds(),
                "3 create->GetEid->destroy cycles cleanly succeed",
                "3/3 cycles passed with zero hang/crash",
                "Lpa::Builder initialization and ~Lpa() teardown order");
    end_op.Run();
    return;
  }
  const bool v25 = current_pass_.sgp22_v25_enabled;
  lpa_.reset();
  lpa_ = BuildLpaInstance(modem_.get(), smdp_factory_.get(), v25);
  lpa_->GetEid(executor_.get(), [self = weak_factory_.GetWeakPtr(), iter, t0,
                                 end_op = std::move(end_op)](std::string& eid,
                                                             int err) mutable {
    if (!self) {
      return;
    }
    if (err != lpa::core::Lpa::kNoError || eid.size() != 32) {
      self->RecordCheck(
          "Stress: LpaTeardownCycles(3x)", false,
          (base::TimeTicks::Now() - t0).InMilliseconds(),
          "err=0 eid_len=32 on all 3 cycles",
          base::StringPrintf("failed on cycle %d: %s eid_len=%zu", iter + 1,
                             FormatLpaError(err).c_str(), eid.size()),
          "Lpa recreate/teardown cycle failed");
      end_op.Run();
      return;
    }
    self->RunTeardownCycle(iter + 1, t0, std::move(end_op));
  });
}

void LpaVerifyDaemon::StepStressTeardownCycles(base::OnceClosure done) {
  RunWithEuiccChannel(
      "Stress: LpaTeardownCycles(3x)", hermes::EuiccOp::UNKNOWN,
      base::BindOnce(
          [](base::WeakPtr<LpaVerifyDaemon> self, SharedClosure end_op) {
            if (!self) {
              return;
            }
            self->RunTeardownCycle(0, base::TimeTicks::Now(),
                                   std::move(end_op));
          },
          weak_factory_.GetWeakPtr()),
      std::move(done));
}

}  // namespace hermes::tools
