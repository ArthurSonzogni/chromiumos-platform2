// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "hermes/tools/lpa_verify/rsp_simulator.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <base/check.h>
#include <base/strings/string_util.h>
#include <base/synchronization/lock.h>
#include <google-lpa/lpa/data/constants.h>
#include <google-lpa/lpa/data/proto/notification_metadata.pb.h>

namespace hermes::tools {
namespace {

constexpr int kInstallNotifSeqNum = 42;
constexpr char kHttpsPrefix[] = "https://";

// Valid ProfileInstallationResult (0xBF37 -> 0xBF27 -> 0xA2 -> 0xA0
// successResult) returned when no BPP error injection is configured.
const std::vector<uint8_t>& BppSuccessResult() {
  static const std::vector<uint8_t> kSuccess = {
      0xBF, 0x37, 0x07, 0xBF, 0x27, 0x04, 0xA2, 0x02, 0xA0, 0x00,
  };
  return kSuccess;
}

std::string NormalizeSmdpAddr(std::string addr) {
  addr = base::ToLowerASCII(addr);
  if (base::StartsWith(addr, kHttpsPrefix, base::CompareCase::SENSITIVE)) {
    addr.erase(0, sizeof(kHttpsPrefix) - 1);
  }
  return addr;
}

}  // namespace

SimulatedSmdpClient::SimulatedSmdpClient(
    lpa::util::Executor* exe,
    lpa::util::EuiccLog* log,
    Handler handler,
    std::string smdp_addr,
    std::string tls_certs_dir,
    const lpa::proto::EuiccSpecVersion& card_version)
    : exe_(exe), log_(log), handler_(std::move(handler)) {
  CHECK(exe_);
  smdp_addr_ = NormalizeSmdpAddr(std::move(smdp_addr));
  tls_certs_dir_ = std::move(tls_certs_dir);
  euicc_spec_ver_ = card_version;
}

void SimulatedSmdpClient::SendHttps(
    const std::string& path,
    const std::string& request,
    std::function<void(int code, std::string& http_resp, int err)> cb) {
  int http_code = 200;
  std::string body;
  int err = kNoError;
  if (handler_) {
    handler_(path, request, &http_code, &body, &err);
  }
  cb(http_code, body, err);
}

SimulatedSmdpFactory::SimulatedSmdpFactory(lpa::util::Executor* exe,
                                           lpa::util::EuiccLog* log,
                                           SimulatedSmdpClient::Handler handler)
    : exe_(exe), log_(log), handler_(std::move(handler)) {
  CHECK(exe_);
}

std::unique_ptr<lpa::smdp::SmdpClient> SimulatedSmdpFactory::NewSmdpClient(
    std::string tls_certs_dir,
    std::string smdp_addr,
    const lpa::proto::EuiccSpecVersion& card_version) {
  return std::make_unique<SimulatedSmdpClient>(
      exe_, log_, handler_, std::move(smdp_addr), std::move(tls_certs_dir),
      card_version);
}

SimulatedEuiccCard::SimulatedEuiccCard(lpa::util::Executor* exe,
                                       lpa::util::EuiccLog* log)
    : exe_(exe), log_(log) {
  CHECK(exe_);
  spec_version_.set_major(2);
  spec_version_.set_minor(5);
  spec_version_.set_revision(0);
}

void SimulatedEuiccCard::GetEuiccChallenge(lpa::util::Executor* exe,
                                           BytesCb cb) {
  std::vector<uint8_t> ch = {1, 2, 3, 4};
  exe->Execute(
      [cb = std::move(cb), ch = std::move(ch)]() mutable { cb(ch, kNoError); });
}

void SimulatedEuiccCard::GetEuiccInfo1(lpa::util::Executor* exe, BytesCb cb) {
  // Minimal valid SGP.22 v2.5 EUICCInfo1 (0xBF20): svn [2] = 2.5.0,
  // euiccCiPKIdListForVerification [9] = {OCTET STRING 0x01},
  // euiccCiPKIdListForSigning [10] = {OCTET STRING 0x01}.
  // EuiccCard::GetEuiccInfo1 expects each 0xA9/0xAA node to contain a 0x04
  // child.
  std::vector<uint8_t> info1 = {
      0xBF, 0x20, 0x0F, 0x82, 0x03, 0x02, 0x05, 0x00, 0xA9,
      0x03, 0x04, 0x01, 0x01, 0xAA, 0x03, 0x04, 0x01, 0x01,
  };
  exe->Execute([cb = std::move(cb), info1 = std::move(info1)]() mutable {
    cb(info1, kNoError);
  });
}

void SimulatedEuiccCard::GetRat(lpa::util::Executor* exe, BytesCb cb) {
  // Minimal valid ES10b.GetRAT response (0xBF43 -> 0xA0 empty table).
  std::vector<uint8_t> rat = {0xBF, 0x43, 0x02, 0xA0, 0x00};
  exe->Execute([cb = std::move(cb), rat = std::move(rat)]() mutable {
    cb(rat, kNoError);
  });
}

void SimulatedEuiccCard::AuthenticateServer(
    const std::string& /*matching_id*/,
    const std::vector<uint8_t>& /*server_signed_1*/,
    const std::vector<uint8_t>& /*server_signature_1*/,
    const std::vector<uint8_t>& /*ci_pkid*/,
    const std::vector<uint8_t>& /*server_cert*/,
    lpa::util::Executor* exe,
    BytesCb cb) {
  std::vector<uint8_t> resp = {0xBF, 0x38, 0x00};
  exe->Execute([cb = std::move(cb), resp = std::move(resp)]() mutable {
    cb(resp, kNoError);
  });
}

void SimulatedEuiccCard::PrepareDownload(
    const std::vector<uint8_t>& /*hash_cc*/,
    const std::vector<uint8_t>& /*smdp_signed_2*/,
    const std::vector<uint8_t>& /*smdp_signature_2*/,
    const std::vector<uint8_t>& /*smdp_cert*/,
    lpa::util::Executor* exe,
    BytesCb cb) {
  std::vector<uint8_t> resp = {0xBF, 0x21, 0x00};
  exe->Execute([cb = std::move(cb), resp = std::move(resp)]() mutable {
    cb(resp, kNoError);
  });
}

void SimulatedEuiccCard::CancelSession(std::vector<uint8_t> /*tx_id*/,
                                       int cancel_reason,
                                       lpa::util::Executor* exe,
                                       BytesCb cb) {
  {
    base::AutoLock lock(lock_);
    cancel_calls_++;
    last_cancel_reason_ = cancel_reason;
  }
  std::vector<uint8_t> resp = {0xBF, 0x41, 0x00};
  exe->Execute([cb = std::move(cb), resp = std::move(resp)]() mutable {
    cb(resp, kNoError);
  });
}

void SimulatedEuiccCard::ListNotifications(int event_types,
                                           lpa::util::Executor* exe,
                                           NotificationsCb cb) {
  bool include_install = false;
  {
    base::AutoLock lock(lock_);
    include_install =
        has_install_notif_ &&
        (event_types & lpa::data::notification_events::kEventInstall) != 0;
  }
  std::vector<lpa::proto::NotificationMetadata> list;
  if (include_install) {
    lpa::proto::NotificationMetadata n;
    n.set_seq_num(kInstallNotifSeqNum);
    n.set_profile_management_operation(
        lpa::data::notification_events::kEventInstall);
    n.set_notification_address("sim.local");
    list.push_back(std::move(n));
  }
  exe->Execute([cb = std::move(cb), list = std::move(list)]() mutable {
    cb(list, kNoError);
  });
}

void SimulatedEuiccCard::RetrieveNotification(int seq_num,
                                              lpa::util::Executor* exe,
                                              NotificationCb cb) {
  bool found = false;
  {
    base::AutoLock lock(lock_);
    found = has_install_notif_ && seq_num == kInstallNotifSeqNum;
  }
  lpa::proto::NotificationMetadata n;
  if (!found) {
    exe->Execute([cb = std::move(cb), n = std::move(n)]() mutable {
      cb(n, kRetrieveNotificationError + kBadRequest);
    });
    return;
  }
  n.set_seq_num(seq_num);
  n.set_notification_address("sim.local");
  n.set_data("NOTIF");
  exe->Execute(
      [cb = std::move(cb), n = std::move(n)]() mutable { cb(n, kNoError); });
}

void SimulatedEuiccCard::RemoveNotificationFromList(int seq_num,
                                                    lpa::util::Executor* exe,
                                                    SimpleCb cb) {
  if (seq_num == kInstallNotifSeqNum) {
    base::AutoLock lock(lock_);
    has_install_notif_ = false;
  }
  exe->Execute([cb = std::move(cb)]() { cb(kNoError); });
}

void SimulatedEuiccCard::SendApdus(std::vector<lpa::card::Apdu> apdus,
                                   ApdusCb cb) {
  int call_idx = 0;
  int err_call_idx = -1;
  std::vector<uint8_t> err_result;
  {
    base::AutoLock lock(lock_);
    call_idx = send_apdus_calls_++;
    total_apdus_sent_ += static_cast<int>(apdus.size());
    err_call_idx = bpp_err_call_index_;
    err_result = bpp_err_result_;
  }
  std::vector<std::vector<uint8_t>> responses;
  responses.reserve(apdus.size());
  for (size_t i = 0; i < apdus.size(); ++i) {
    const bool inject =
        err_call_idx >= 0 &&
        (apdus.size() == 1 ? call_idx == err_call_idx
                           : (err_call_idx < static_cast<int>(apdus.size()) &&
                              i == apdus.size() - 1));
    if (inject) {
      responses.push_back(err_result);
    } else if (err_call_idx < 0) {
      const bool is_final_segment =
          apdus.size() > 1
              ? (i == apdus.size() - 1)
              : (!apdus[i].data().empty() &&
                 (apdus[i].data()[0] == 0x86 ||
                  (apdus[i].data().size() == 2 && apdus[i].data()[0] == 0xA3 &&
                   apdus[i].data()[1] == 0x00)));
      responses.push_back(is_final_segment ? BppSuccessResult()
                                           : std::vector<uint8_t>());
    } else {
      responses.emplace_back();
    }
  }
  cb(responses, kNoError);
}

}  // namespace hermes::tools
