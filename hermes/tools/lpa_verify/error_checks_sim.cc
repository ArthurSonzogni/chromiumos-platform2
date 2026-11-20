// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "hermes/tools/lpa_verify/error_checks_sim.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <base/base64.h>
#include <base/strings/stringprintf.h>
#include <base/time/time.h>
#include <chromeos/dbus/service_constants.h>
#include <google-lpa/lpa/asn1/asn1_converter.h>
#include <google-lpa/lpa/asn1/asn1_decoder.h>
#include <google-lpa/lpa/asn1/asn1_node.h>
#include <google-lpa/lpa/card/euicc_card.h>
#include <google-lpa/lpa/card/tags.h>
#include <google-lpa/lpa/core/lpa.h>
#include <google-lpa/lpa/core/ppr_policy.h>
#include <google-lpa/lpa/data/constants.h>
#include <google-lpa/lpa/data/profile_info.h>
#include <google-lpa/lpa/data/proto/profile_info.pb.h>
#include <google-lpa/lpa/smdx/smdp_client.h>
#include <google-lpa/lpa/smdx/smdp_client_factory.h>
#include <google-lpa/lpa/util/async_waiter.h>
#include <google-lpa/lpa/util/euicc_log.h>
#include <google-lpa/lpa/util/looper.h>

#include "hermes/logger.h"
#include "hermes/tools/lpa_verify/lpa_format.h"
#include "hermes/tools/lpa_verify/rsp_simulator.h"
#include "hermes/tools/lpa_verify/types.h"

namespace hermes::tools {
namespace {

constexpr int kTagBoundProfilePackage = 0xBF36;

// Thread-isolated recorder used on the error-check worker thread so check
// results are marshaled back to the main DBusDaemon thread before mutating
// LpaVerifyDaemon state.
class VectorRecorder : public ResultRecorder {
 public:
  void RecordCheck(const std::string& name,
                   bool passed,
                   int64_t elapsed_ms,
                   const std::string& expected,
                   const std::string& actual,
                   const std::string& reason) override {
    results_.push_back(
        StepResult{name, passed ? StepStatus::kPass : StepStatus::kFail,
                   elapsed_ms, expected, actual, reason});
  }

  void RecordSkip(const std::string& name, const std::string& reason) override {
    results_.push_back(StepResult{name, StepStatus::kSkip, 0, "", "", reason});
  }

  std::vector<StepResult> TakeResults() { return std::move(results_); }

 private:
  std::vector<StepResult> results_;
};

std::unique_ptr<lpa::core::Lpa> BuildSimulatedLpa(
    lpa::card::EuiccCard* card,
    lpa::smdp::SmdpClientFactory* smdp_factory,
    lpa::util::EuiccLog* logger,
    const std::string& tls_certs_dir,
    bool sgp22_v25_enabled) {
  lpa::core::Lpa::Builder builder;
  builder.SetEuiccCard(card)
      .SetSmdpClientFactory(smdp_factory)
      .SetLogger(logger)
      .SetAutoSendNotifications(false)
      .SetSgp22V25Enabled(sgp22_v25_enabled);
  auto lpa = builder.Build();
  lpa->SetTlsCertsDir(tls_certs_dir);
  return lpa;
}

}  // namespace

std::vector<StepResult> RunSmdpAndParserErrorChecks(bool v25) {
  hermes::Logger logger;
  VectorRecorder recorder;

  // 1. SmdpClient::InitiateAuthentication: integer transactionId (non-string).
  {
    const base::TimeTicks t0 = base::TimeTicks::Now();
    int got_err = -1;
    lpa::util::AsyncWaiter waiter;
    bool completed = false;
    {
      lpa::util::Looper test_exe;
      SimulatedSmdpClient client(
          &test_exe, &logger,
          [](const std::string&, const std::string&, int* code,
             std::string* body, int* err) {
            *code = 200;
            *err = lpa::smdp::SmdpClient::kNoError;
            *body = R"({"header":{"functionExecutionStatus":)"
                    R"({"status":"Executed-Success"}},)"
                    R"("transactionId":1234,"serverSigned1":"MAA=",)"
                    R"("serverSignature1":"MAA=",)"
                    R"("euiccCiPKIdToBeUsed":"MAA=",)"
                    R"("serverCertificate":"MAA="})";
          });
      client.SetSgp22V25Enabled(v25);
      client.InitiateAuthentication(
          {1, 2, 3}, {0xBF, 0x20, 0x00}, &test_exe,
          [&](lpa::proto::InitiateAuthenticateResponse&, int err) {
            got_err = err;
            waiter.Finish();
          });
      completed = waiter.Wait();
      test_exe.Stop();
    }
    const int expected = lpa::smdp::SmdpClient::kInitiateAuthenticationError +
                         lpa::smdp::SmdpClient::kMalformedResponse;
    recorder.RecordCheck("ErrorCheck: InitAuth(int transactionId)",
                         completed && got_err == expected,
                         (base::TimeTicks::Now() - t0).InMilliseconds(),
                         FormatLpaError(expected),
                         completed ? FormatLpaError(got_err) : "timed out",
                         "ES9+ JSON non-string value type guard (ungated)");
  }

  // 2. SmdpClient::InitiateAuthentication: non-object header.
  // Structural JSON type validation in ParseResponseHeader is ungated so
  // non-object headers return kMalformedResponse safely without risking a
  // libjsoncpp Json::LogicError abort under -fno-exceptions in either mode.
  {
    const base::TimeTicks t0 = base::TimeTicks::Now();
    int got_err = -1;
    lpa::util::AsyncWaiter waiter;
    bool completed = false;
    {
      lpa::util::Looper test_exe;
      SimulatedSmdpClient client(&test_exe, &logger,
                                 [](const std::string&, const std::string&,
                                    int* code, std::string* body, int* err) {
                                   *code = 200;
                                   *err = lpa::smdp::SmdpClient::kNoError;
                                   *body = R"({"header":"not-an-object"})";
                                 });
      client.SetSgp22V25Enabled(v25);
      client.InitiateAuthentication(
          {1, 2, 3}, {0xBF, 0x20, 0x00}, &test_exe,
          [&](lpa::proto::InitiateAuthenticateResponse&, int err) {
            got_err = err;
            waiter.Finish();
          });
      completed = waiter.Wait();
      test_exe.Stop();
    }
    const int expected = lpa::smdp::SmdpClient::kInitiateAuthenticationError +
                         lpa::smdp::SmdpClient::kMalformedResponse;
    recorder.RecordCheck("ErrorCheck: InitAuth(non-object header)",
                         completed && got_err == expected,
                         (base::TimeTicks::Now() - t0).InMilliseconds(),
                         FormatLpaError(expected),
                         completed ? FormatLpaError(got_err) : "timed out",
                         "ParseResponseHeader safety against malformed JSON");
  }

  // 3. SmdpClient::InitiateAuthentication: over-length (>32-hex / 16-octet)
  // transactionId. Enforced under SGP.22 v2.5 and tolerated in legacy mode.
  {
    const base::TimeTicks t0 = base::TimeTicks::Now();
    int got_err = -1;
    lpa::util::AsyncWaiter waiter;
    bool completed = false;
    {
      lpa::util::Looper test_exe;
      SimulatedSmdpClient client(
          &test_exe, &logger,
          [](const std::string&, const std::string&, int* code,
             std::string* body, int* err) {
            *code = 200;
            *err = lpa::smdp::SmdpClient::kNoError;
            *body = R"({"header":{"functionExecutionStatus":)"
                    R"({"status":"Executed-Success"}},)"
                    R"("transactionId":)"
                    R"("0102030405060708090a0b0c0d0e0f1011",)"
                    R"("serverSigned1":"MAA=",)"
                    R"("serverSignature1":"MAA=",)"
                    R"("euiccCiPKIdToBeUsed":"MAA=",)"
                    R"("serverCertificate":"MAA="})";
          });
      client.SetSgp22V25Enabled(v25);
      client.InitiateAuthentication(
          {1, 2, 3}, {0xBF, 0x20, 0x00}, &test_exe,
          [&](lpa::proto::InitiateAuthenticateResponse&, int err) {
            got_err = err;
            waiter.Finish();
          });
      completed = waiter.Wait();
      test_exe.Stop();
    }
    const int expected =
        v25 ? (lpa::smdp::SmdpClient::kInitiateAuthenticationError +
               lpa::smdp::SmdpClient::kMalformedResponse)
            : lpa::smdp::SmdpClient::kNoError;
    recorder.RecordCheck(
        "ErrorCheck: InitAuth(>32-hex transactionId)",
        completed && got_err == expected,
        (base::TimeTicks::Now() - t0).InMilliseconds(),
        FormatLpaError(expected),
        completed ? FormatLpaError(got_err) : "timed out",
        "SGP.22 v2.5 16-octet max transactionId length enforcement");
  }

  // 4. SmdpClient::AuthenticateClient: non-string profileMetadata.
  {
    const base::TimeTicks t0 = base::TimeTicks::Now();
    int got_err = -1;
    lpa::util::AsyncWaiter waiter;
    bool completed = false;
    {
      lpa::util::Looper test_exe;
      SimulatedSmdpClient client(
          &test_exe, &logger,
          [](const std::string&, const std::string&, int* code,
             std::string* body, int* err) {
            *code = 200;
            *err = lpa::smdp::SmdpClient::kNoError;
            *body = R"({"header":{"functionExecutionStatus":)"
                    R"({"status":"Executed-Success"}},)"
                    R"("smdpSigned2":"MAA=","smdpSignature2":"MAA=",)"
                    R"("smdpCertificate":"MAA=","profileMetadata":999})";
          });
      client.SetSgp22V25Enabled(v25);
      client.AuthenticateClient(
          {1, 2, 3}, {0xBF, 0x38, 0x00}, &test_exe,
          [&](lpa::proto::AuthenticateResponse&, int err) {
            got_err = err;
            waiter.Finish();
          });
      completed = waiter.Wait();
      test_exe.Stop();
    }
    const int expected = lpa::smdp::SmdpClient::kAuthenticateClientError +
                         lpa::smdp::SmdpClient::kMalformedResponse;
    recorder.RecordCheck(
        "ErrorCheck: AuthClient(int profileMetadata)",
        completed && got_err == expected,
        (base::TimeTicks::Now() - t0).InMilliseconds(),
        FormatLpaError(expected),
        completed ? FormatLpaError(got_err) : "timed out",
        "AuthenticateClient JSON non-string value type guard (ungated)");
  }

  // 5. SmdpClient::GetBoundProfilePackage: CC Refused (8.2.7 / 3.8).
  {
    const base::TimeTicks t0 = base::TimeTicks::Now();
    int got_err = -1;
    lpa::util::AsyncWaiter waiter;
    bool completed = false;
    {
      lpa::util::Looper test_exe;
      SimulatedSmdpClient client(
          &test_exe, &logger,
          [](const std::string&, const std::string&, int* code,
             std::string* body, int* err) {
            *code = 200;
            *err = lpa::smdp::SmdpClient::kNoError;
            *body =
                R"({"header":{"functionExecutionStatus":{"status":"Failed",)"
                R"("statusCodeData":)"
                R"({"subjectCode":"8.2.7","reasonCode":"3.8"}}}})";
          });
      client.SetSgp22V25Enabled(v25);
      client.GetBoundProfilePackage({1, 2, 3}, {0xBF, 0x21, 0x00}, &test_exe,
                                    [&](std::vector<uint8_t>&, int err) {
                                      got_err = err;
                                      waiter.Finish();
                                    });
      completed = waiter.Wait();
      test_exe.Stop();
    }
    const int expected = lpa::smdp::SmdpClient::kGetBoundProfilePackageError +
                         (v25 ? lpa::smdp::SmdpClient::kConfirmationCodeRefused
                              : lpa::smdp::SmdpClient::kMalformedResponse);
    const bool ok =
        (completed && got_err == expected &&
         BrilloErrorCode(got_err) == hermes::kErrorMalformedResponse);
    recorder.RecordCheck("ErrorCheck: GetBPP(CC refused 8.2.7/3.8)", ok,
                         (base::TimeTicks::Now() - t0).InMilliseconds(),
                         base::StringPrintf("%d -> %s", expected,
                                            hermes::kErrorMalformedResponse),
                         completed ? FormatLpaError(got_err) : "timed out",
                         "ES9+ Confirmation Code refused statusCodeData");
  }

  // 6. SmdpClient::GetBoundProfilePackage: CC Missing (8.2.7 / 2.2).
  {
    const base::TimeTicks t0 = base::TimeTicks::Now();
    int got_err = -1;
    lpa::util::AsyncWaiter waiter;
    bool completed = false;
    {
      lpa::util::Looper test_exe;
      SimulatedSmdpClient client(
          &test_exe, &logger,
          [](const std::string&, const std::string&, int* code,
             std::string* body, int* err) {
            *code = 200;
            *err = lpa::smdp::SmdpClient::kNoError;
            *body =
                R"({"header":{"functionExecutionStatus":{"status":"Failed",)"
                R"("statusCodeData":)"
                R"({"subjectCode":"8.2.7","reasonCode":"2.2"}}}})";
          });
      client.SetSgp22V25Enabled(v25);
      client.GetBoundProfilePackage({1, 2, 3}, {0xBF, 0x21, 0x00}, &test_exe,
                                    [&](std::vector<uint8_t>&, int err) {
                                      got_err = err;
                                      waiter.Finish();
                                    });
      completed = waiter.Wait();
      test_exe.Stop();
    }
    const int expected = lpa::smdp::SmdpClient::kGetBoundProfilePackageError +
                         (v25 ? lpa::smdp::SmdpClient::kConfirmationCodeMissing
                              : lpa::smdp::SmdpClient::kMalformedResponse);
    const std::string expected_dbus = v25 ? hermes::kErrorNeedConfirmationCode
                                          : hermes::kErrorMalformedResponse;
    const bool ok = (completed && got_err == expected &&
                     BrilloErrorCode(got_err) == expected_dbus);
    recorder.RecordCheck(
        "ErrorCheck: GetBPP(CC missing 8.2.7/2.2)", ok,
        (base::TimeTicks::Now() - t0).InMilliseconds(),
        base::StringPrintf("%d -> %s", expected, expected_dbus.c_str()),
        completed ? FormatLpaError(got_err) : "timed out",
        "ES9+ Confirmation Code missing statusCodeData");
  }

  // 7. ProfileInfo::BuildProfile & Asn1Node::TryAsBitString strict DER checks.
  {
    const base::TimeTicks t0 = base::TimeTicks::Now();
    const std::vector<uint8_t> iccid =
        lpa::asn1::BcdStringToBytes("123456fffffffFFFFFFF");
    const std::vector<uint8_t> bad_ppr_bytes =
        lpa::asn1::Asn1Node::Builder(lpa::tags::kTagProfileInfo)
            .AddChildAsBytes(lpa::tags::kTagIccid, iccid)
            .AddChildAsBytes(lpa::tags::kTagProfilePolicyRule, {0x06, 0x60})
            .BuildBytes();
    lpa::proto::ProfileInfo bad_res;
    const bool bad_parsed = lpa::data::profile_info::BuildProfile(
        bad_ppr_bytes, &bad_res, /*strict_ppr=*/v25);

    const std::vector<uint8_t> bit32_bytes =
        lpa::asn1::Asn1Node::Builder(lpa::tags::kTagProfileInfo)
            .AddChildAsBytes(lpa::tags::kTagIccid, iccid)
            .AddChildAsBytes(lpa::tags::kTagProfilePolicyRule,
                             {0x07, 0x00, 0x00, 0x00, 0x00, 0x80})
            .BuildBytes();
    lpa::proto::ProfileInfo bit32_res;
    const bool bit32_parsed = lpa::data::profile_info::BuildProfile(
        bit32_bytes, &bit32_res, /*strict_ppr=*/v25);

    const bool ok = v25 ? (!bad_parsed && bit32_parsed &&
                           bit32_res.profile_policy_rules() ==
                               lpa::data::policy_rule::kUnknownHighPprSentinel)
                        : (bad_parsed && bit32_parsed &&
                           bit32_res.profile_policy_rules() == 0);
    recorder.RecordCheck(
        "ErrorCheck: BuildProfile(malformed 0x99 + bit32)", ok,
        (base::TimeTicks::Now() - t0).InMilliseconds(),
        v25 ? "malformed=false bit32=true(0x80000000)"
            : "legacy malformed=true bit32=true(0x0)",
        base::StringPrintf("malformed=%d bit32=%d(0x%x)", bad_parsed,
                           bit32_parsed, bit32_res.profile_policy_rules()),
        "Strict DER BIT STRING unused-bit & high-bit sentinel check");
  }

  // 8. EvaluateRatForPpr malformed & wildcard-owner edge cases.
  {
    const base::TimeTicks t0 = base::TimeTicks::Now();
    lpa::proto::ProfileInfo owner;
    owner.mutable_profile_owner()->set_mcc("325");
    owner.mutable_profile_owner()->set_mnc("764");
    owner.mutable_profile_owner()->set_gid1("\x11", 1);
    owner.mutable_profile_owner()->set_gid2("\x22", 1);

    const auto r_default = lpa::core::EvaluateRatForPpr(
        lpa::asn1::HexToBytes(
            "BF4319A017301580020560A10B30098003EEEEEE8100820082020780"),
        lpa::data::policy_rule::kDoNotDisable |
            lpa::data::policy_rule::kDoNotDelete,
        owner);
    const auto r_missing_flags = lpa::core::EvaluateRatForPpr(
        lpa::asn1::HexToBytes(
            "BF4323A021300D80020640A10730058003EEEEEE301080020640A10730058003"
            "EEEEEE820100"),
        lpa::data::policy_rule::kDoNotDisable, owner);
    const auto r_dup_flags = lpa::core::EvaluateRatForPpr(
        lpa::asn1::HexToBytes(
            "BF4318A016301480020640A10730058003EEEEEE82010082020780"),
        lpa::data::policy_rule::kDoNotDisable, owner);
    const auto r_trunc_tlv = lpa::core::EvaluateRatForPpr(
        lpa::asn1::HexToBytes(
            "BF4322A020300C80020640A102300582020780301080020640A10730058003EE"
            "EEEE820100"),
        lpa::data::policy_rule::kDoNotDisable, owner);

    lpa::proto::ProfileInfo bad_owner;
    bad_owner.mutable_profile_owner()->set_mcc("29E");
    bad_owner.mutable_profile_owner()->set_mnc("EEE");
    const auto r_wildcard_owner = lpa::core::EvaluateRatForPpr(
        lpa::asn1::HexToBytes(
            "BF4319A017301580020560A10B30098003EEEEEE8100820082020780"),
        lpa::data::policy_rule::kDoNotDelete, bad_owner);

    const bool ok =
        (r_default == lpa::core::RatEvaluationResult::kAllowedConsentRequired &&
         r_missing_flags == lpa::core::RatEvaluationResult::kMalformedRat &&
         r_dup_flags == lpa::core::RatEvaluationResult::kMalformedRat &&
         r_trunc_tlv == lpa::core::RatEvaluationResult::kMalformedRat &&
         r_wildcard_owner == lpa::core::RatEvaluationResult::kNotAllowed);
    recorder.RecordCheck(
        "ErrorCheck: EvaluateRatForPpr(5 malformed/edge cases)", ok,
        (base::TimeTicks::Now() - t0).InMilliseconds(),
        "default=ConsentReq, missingFlags/dupFlags/truncTlv=MalformedRat, "
        "wildcardOwner=NotAllowed",
        base::StringPrintf("default=%s missing=%s dup=%s trunc=%s wcOwner=%s",
                           RatResultToString(r_default).c_str(),
                           RatResultToString(r_missing_flags).c_str(),
                           RatResultToString(r_dup_flags).c_str(),
                           RatResultToString(r_trunc_tlv).c_str(),
                           RatResultToString(r_wildcard_owner).c_str()),
        "SGP.22 v2.5 Section 2.9.2 RAT/PPAR policy evaluator verification");
  }

  // 9. Untrusted-input parser hardening (deeply nested JSON & JS comments,
  // invalid Base64/padding, mixed-case/non-ASCII status, malformed DER).
  {
    const base::TimeTicks t0 = base::TimeTicks::Now();
    const int kInitMalformed =
        lpa::smdp::SmdpClient::kInitiateAuthenticationError +
        lpa::smdp::SmdpClient::kMalformedResponse;
    auto run_init_auth_body = [&](const std::string& resp_body, int* out_err) {
      lpa::util::AsyncWaiter waiter;
      lpa::util::Looper test_exe;
      SimulatedSmdpClient client(
          &test_exe, &logger,
          [&resp_body](const std::string&, const std::string&, int* code,
                       std::string* body, int* err) {
            *code = 200;
            *err = lpa::smdp::SmdpClient::kNoError;
            *body = resp_body;
          });
      client.SetSgp22V25Enabled(v25);
      client.InitiateAuthentication(
          {1, 2, 3}, {0xBF, 0x20, 0x00}, &test_exe,
          [&](lpa::proto::InitiateAuthenticateResponse&, int err) {
            *out_err = err;
            waiter.Finish();
          });
      const bool done = waiter.Wait();
      test_exe.Stop();
      return done;
    };

    std::string deep_json(64, '[');
    deep_json.append(64, ']');
    int err_deep = -1, err_comment = -1, err_b64_trail = -1, err_b64_pad = -1;
    int err_mixed_case = -1, err_non_ascii = -1;
    const bool done_all =
        run_init_auth_body(deep_json, &err_deep) &&
        run_init_auth_body(
            R"(/* comment */{"header":{"functionExecutionStatus":{"status":"Executed-Success"}},)"
            R"("transactionId":"010203","serverSigned1":"MAA=",)"
            R"("serverSignature1":"MAA=","euiccCiPKIdToBeUsed":"MAA=",)"
            R"("serverCertificate":"MAA="})",
            &err_comment) &&
        run_init_auth_body(
            R"({"header":{"functionExecutionStatus":{"status":"Executed-Success"}},)"
            R"("transactionId":"010203","serverSigned1":"vzEA%%%",)"
            R"("serverSignature1":"MAA=","euiccCiPKIdToBeUsed":"MAA=",)"
            R"("serverCertificate":"MAA="})",
            &err_b64_trail) &&
        run_init_auth_body(
            R"({"header":{"functionExecutionStatus":{"status":"Executed-Success"}},)"
            R"("transactionId":"010203","serverSigned1":"====",)"
            R"("serverSignature1":"MAA=","euiccCiPKIdToBeUsed":"MAA=",)"
            R"("serverCertificate":"MAA="})",
            &err_b64_pad) &&
        run_init_auth_body(
            R"({"header":{"functionExecutionStatus":{"status":"eXeCuTeD-wItHwArNiNg"}},)"
            R"("transactionId":"010203","serverSigned1":"MAA=",)"
            R"("serverSignature1":"MAA=","euiccCiPKIdToBeUsed":"MAA=",)"
            R"("serverCertificate":"MAA="})",
            &err_mixed_case) &&
        run_init_auth_body(
            "{\"header\":{\"functionExecutionStatus\":{\"status\":\"\xFF\xFE\"}"
            "},"
            "\"transactionId\":\"010203\",\"serverSigned1\":\"MAA=\","
            "\"serverSignature1\":\"MAA=\",\"euiccCiPKIdToBeUsed\":\"MAA=\","
            "\"serverCertificate\":\"MAA=\"}",
            &err_non_ascii);

    const std::vector<uint8_t> neg_len_der = {0x30, 0x84, 0xFF,
                                              0xFF, 0xFF, 0xFE};
    const bool der_safe =
        (lpa::asn1::DecodeFirstNodeFromBytes(neg_len_der, nullptr) == nullptr);

    const bool ok = done_all && err_deep == kInitMalformed &&
                    err_comment == kInitMalformed &&
                    err_b64_trail == kInitMalformed &&
                    err_b64_pad == kInitMalformed &&
                    err_mixed_case == lpa::smdp::SmdpClient::kNoError &&
                    err_non_ascii == kInitMalformed && der_safe;
    recorder.RecordCheck(
        "ErrorCheck: ParserHardening(JSON/Base64/Case/DER)", ok,
        (base::TimeTicks::Now() - t0).InMilliseconds(),
        "deep/comment/b64/nonAscii=Malformed, mixedCase=0, negLenDer=null",
        base::StringPrintf(
            "deep=%d comment=%d b64Trail=%d b64Pad=%d mixed=%d nonAscii=%d "
            "derSafe=%d",
            err_deep, err_comment, err_b64_trail, err_b64_pad, err_mixed_case,
            err_non_ascii, der_safe),
        "Untrusted JSON depth/comments, Base64 padding, ASCII case & DER "
        "hardening");
  }

  return recorder.TakeResults();
}

std::vector<StepResult> RunBppErrorAndCancelChecks(
    bool v25, const std::string& tls_certs_dir) {
  hermes::Logger logger;
  VectorRecorder recorder;

  // 1. Corrupt profileMetadata after AuthenticateClient (kClientAuthenticated).
  {
    const base::TimeTicks t0 = base::TimeTicks::Now();
    int smdp_cancel_calls = 0;
    int got_err = -1;
    lpa::util::AsyncWaiter waiter;
    bool completed = false;
    int card_cancels = 0;
    int last_cancel_reason = -1;
    {
      lpa::util::Looper test_exe;
      SimulatedEuiccCard sim_card(&test_exe, &logger);
      SimulatedSmdpFactory sim_smdp(
          &test_exe, &logger,
          [&](const std::string& path, const std::string&, int* code,
              std::string* body, int* err) {
            *code = 200;
            *err = lpa::smdp::SmdpClient::kNoError;
            if (path.find("initiateAuthentication") != std::string::npos) {
              *body = R"({"header":{"functionExecutionStatus":)"
                      R"({"status":"Executed-Success"}},)"
                      R"("transactionId":"010203","serverSigned1":"MAA=",)"
                      R"("serverSignature1":"MAA=",)"
                      R"("euiccCiPKIdToBeUsed":"MAA=",)"
                      R"("serverCertificate":"MAA="})";
            } else if (path.find("authenticateClient") != std::string::npos) {
              // Truncated DER SEQUENCE (0x30 0x05 -> base64 "MAU=") causes
              // BuildProfile() to fail in kClientAuthenticated state.
              *body = R"({"header":{"functionExecutionStatus":)"
                      R"({"status":"Executed-Success"}},)"
                      R"("smdpSigned2":"MAOBAA==","smdpSignature2":"MAA=",)"
                      R"("smdpCertificate":"MAA=","profileMetadata":"MAU="})";
            } else if (path.find("cancelSession") != std::string::npos) {
              smdp_cancel_calls++;
              *body = R"({"header":{"functionExecutionStatus":)"
                      R"({"status":"Executed-Success"}}})";
            }
          });
      auto lpa =
          BuildSimulatedLpa(&sim_card, &sim_smdp, &logger, tls_certs_dir, v25);
      lpa::core::Lpa::DownloadOptions opts;
      lpa->DownloadProfile("1$sim.local$BADMETA", opts, &test_exe,
                           [&](lpa::proto::ProfileInfo&, int err) {
                             got_err = err;
                             waiter.Finish();
                           });
      completed = waiter.Wait();
      test_exe.Stop();
      lpa.reset();
      card_cancels = sim_card.cancel_calls();
      last_cancel_reason = sim_card.last_cancel_reason();
    }
    const int expected_err = lpa::core::Lpa::kDownloadProfileError +
                             lpa::smdp::SmdpClient::kProfileBuild;
    const bool ok =
        completed && (v25 ? (got_err == expected_err && card_cancels == 1 &&
                             last_cancel_reason ==
                                 lpa::data::cancel_reason::kUndefinedReason &&
                             smdp_cancel_calls == 1)
                          : (got_err == expected_err && card_cancels == 0 &&
                             smdp_cancel_calls == 0));
    recorder.RecordCheck(
        "ErrorCheck: kClientAuthenticated(corrupt metadata)", ok,
        (base::TimeTicks::Now() - t0).InMilliseconds(),
        v25 ? "err=900303 cardCancel=1(reason=127) smdpCancel=1"
            : "legacy err=900303 cardCancel=0 smdpCancel=0",
        completed ? base::StringPrintf("err=%d cardCancel=%d(reason=%d) "
                                       "smdpCancel=%d",
                                       got_err, card_cancels,
                                       last_cancel_reason, smdp_cancel_calls)
                  : "timed out",
        "SGP.22 v2.5 kClientAuthenticated CancelSession gating");
  }

  // 2. LoadBoundProfilePackage ErrorReason=9 (duplicate ICCID) -> sequential
  // early-stop + inline install notification without CancelSession.
  {
    const base::TimeTicks t0 = base::TimeTicks::Now();
    int handle_notif_calls = 0;
    int got_err = -1;
    lpa::util::AsyncWaiter waiter;
    bool completed = false;
    int send_apdus_calls = 0;
    int total_apdus_sent = 0;
    int card_cancels = 0;
    {
      lpa::util::Looper test_exe;
      SimulatedEuiccCard sim_card(&test_exe, &logger);
      sim_card.set_has_install_notif(true);
      // Signed ProfileInstallationResult (0xBF37) -> ResultData (0xBF27) ->
      // finalResult (0xA2) -> errorResult (0xA1) -> bppCommandId=1,
      // errorReason=9 (installFailedDueToIccidAlreadyExistsOnEuicc).
      lpa::asn1::Asn1Node::Builder err_res(lpa::tags::kTagCtxComp1);
      err_res.AddChildAsInteger(lpa::tags::kTagCtx0, 1)
          .AddChildAsInteger(lpa::tags::kTagCtx1, 9);
      lpa::asn1::Asn1Node::Builder final_res(lpa::tags::kTagCtxComp2);
      final_res.AddChild(&err_res);
      lpa::asn1::Asn1Node::Builder res_data(
          lpa::tags::kTagProfileInstallationResultData);
      res_data.AddChild(&final_res);
      const std::vector<uint8_t> bpp_err9_bytes =
          lpa::asn1::Asn1Node::Builder(lpa::tags::kTagProfileInstallationResult)
              .AddChild(&res_data)
              .BuildBytes();
      sim_card.set_bpp_error_result_on_call(0, bpp_err9_bytes);

      // Valid minimal 4-block BPP (0xBF36 -> 0xBF23, 0xA0, 0xA1, 0xA3).
      lpa::asn1::Asn1Node::Builder init_sc(
          lpa::tags::kTagInitialiseSecureChannel);
      init_sc.AddChildAsBytes(lpa::tags::kTagCtx0, {0x01, 0x02});
      lpa::asn1::Asn1Node::Builder seq87(lpa::tags::kTagCtxComp0);
      seq87.AddChildAsBytes(lpa::tags::kTagCtx7, {0x03});
      lpa::asn1::Asn1Node::Builder seq88(lpa::tags::kTagCtxComp1);
      seq88.AddChildAsBytes(lpa::tags::kTagCtx8, {0x04});
      lpa::asn1::Asn1Node::Builder seq86(lpa::tags::kTagCtxComp3);
      seq86.AddChildAsBytes(lpa::tags::kTagCtx6, {0x05});
      const std::vector<uint8_t> valid_bpp =
          lpa::asn1::Asn1Node::Builder(kTagBoundProfilePackage)
              .AddChild(&init_sc)
              .AddChild(&seq87)
              .AddChild(&seq88)
              .AddChild(&seq86)
              .BuildBytes();
      const std::string bpp_b64 = base::Base64Encode(valid_bpp);

      const std::vector<uint8_t> iccid_bytes =
          lpa::asn1::BcdStringToBytes("123456fffffffFFFFFFF");
      const std::vector<uint8_t> meta_bytes =
          lpa::asn1::Asn1Node::Builder(lpa::tags::kTagProfileInfo)
              .AddChildAsBytes(lpa::tags::kTagIccid, iccid_bytes)
              .AddChildAsString(lpa::tags::kTagServiceProviderName, "SPN")
              .AddChildAsString(lpa::tags::kTagProfileName, "Prof")
              .AddChildAsInteger(lpa::tags::kTagProfileClass,
                                 lpa::proto::ProfileClass::OPERATIONAL)
              .BuildBytes();
      const std::string meta_b64 = base::Base64Encode(meta_bytes);
      const std::string s2_b64 = base::Base64Encode(
          std::vector<uint8_t>{0x30, 0x03, 0x01, 0x01, 0x00});

      SimulatedSmdpFactory sim_smdp(
          &test_exe, &logger,
          [&](const std::string& path, const std::string&, int* code,
              std::string* body, int* err) {
            *code = 200;
            *err = lpa::smdp::SmdpClient::kNoError;
            if (path.find("initiateAuthentication") != std::string::npos) {
              *body = R"({"header":{"functionExecutionStatus":)"
                      R"({"status":"Executed-Success"}},)"
                      R"("transactionId":"010203","serverSigned1":"MAA=",)"
                      R"("serverSignature1":"MAA=",)"
                      R"("euiccCiPKIdToBeUsed":"MAA=",)"
                      R"("serverCertificate":"MAA="})";
            } else if (path.find("authenticateClient") != std::string::npos) {
              *body = R"({"header":{"functionExecutionStatus":)"
                      R"({"status":"Executed-Success"}},)"
                      R"("smdpSigned2":")" +
                      s2_b64 +
                      R"(","smdpSignature2":"MAA=","smdpCertificate":"MAA=",)"
                      R"("profileMetadata":")" +
                      meta_b64 + R"("})";
            } else if (path.find("getBoundProfilePackage") !=
                       std::string::npos) {
              *body = R"({"header":{"functionExecutionStatus":)"
                      R"({"status":"Executed-Success"}},)"
                      R"("boundProfilePackage":")" +
                      bpp_b64 + R"("})";
            } else if (path.find("handleNotification") != std::string::npos) {
              handle_notif_calls++;
              *body = R"({"header":{"functionExecutionStatus":)"
                      R"({"status":"Executed-Success"}}})";
            }
          });
      auto lpa =
          BuildSimulatedLpa(&sim_card, &sim_smdp, &logger, tls_certs_dir, v25);
      lpa::core::Lpa::DownloadOptions opts;
      lpa->DownloadProfile("1$sim.local$BPPERR9", opts, &test_exe,
                           [&](lpa::proto::ProfileInfo&, int err) {
                             got_err = err;
                             waiter.Finish();
                           });
      completed = waiter.Wait();
      test_exe.Stop();
      lpa.reset();
      send_apdus_calls = sim_card.send_apdus_calls();
      total_apdus_sent = sim_card.total_apdus_sent();
      card_cancels = sim_card.cancel_calls();
    }
    const int expected_err =
        lpa::core::Lpa::kDownloadProfileError +
        lpa::card::EuiccCard::kLoadBoundProfilePackageError + 9;
    const bool ok =
        completed && (v25 ? (got_err == expected_err && total_apdus_sent == 1 &&
                             card_cancels == 0 && handle_notif_calls == 1 &&
                             BrilloErrorCode(got_err) == hermes::kErrorUnknown)
                          : (got_err == expected_err && send_apdus_calls == 1 &&
                             total_apdus_sent == 6 && card_cancels == 0 &&
                             handle_notif_calls == 0));
    recorder.RecordCheck(
        "ErrorCheck: LoadBPP(ErrorReason=9 early-stop+notif)", ok,
        (base::TimeTicks::Now() - t0).InMilliseconds(),
        v25 ? base::StringPrintf(
                  "err=%d(kErrorUnknown) apdus=1 cancel=0 inlineNotif=1",
                  expected_err)
            : base::StringPrintf(
                  "legacy err=%d batchCalls=1 apdus=6 cancel=0 inlineNotif=0",
                  expected_err),
        completed
            ? base::StringPrintf("err=%d(%s) batchCalls=%d apdus=%d cancel=%d "
                                 "inlineNotif=%d",
                                 got_err, BrilloErrorCode(got_err).c_str(),
                                 send_apdus_calls, total_apdus_sent,
                                 card_cancels, handle_notif_calls)
            : "timed out",
        "SGP.22 v2.5 sequential BPP early-stop, inline notif & non-collision");
  }

  // 3. Malformed BPP rejected locally on the host with zero APDUs transmitted.
  {
    const base::TimeTicks t0 = base::TimeTicks::Now();
    int got_err = -1;
    int apdu_calls = -1;
    int apdus_sent = -1;
    bool completed = false;
    {
      lpa::util::AsyncWaiter waiter;
      lpa::util::Looper test_exe;
      SimulatedEuiccCard sim_card(&test_exe, &logger);
      sim_card.SetSgp22V25Enabled(v25);
      const std::vector<uint8_t> bad_bpp = {0xBF, 0x36, 0x02, 0x01, 0x02};
      sim_card.LoadBoundProfilePackage(
          bad_bpp, &test_exe, [&](std::vector<uint8_t>& /*resp*/, int err) {
            got_err = err;
            waiter.Finish();
          });
      completed = waiter.Wait();
      test_exe.Stop();
      apdu_calls = sim_card.send_apdus_calls();
      apdus_sent = sim_card.total_apdus_sent();
    }
    const int expected_err =
        lpa::card::EuiccCard::kLoadBoundProfilePackageError +
        lpa::card::EuiccCard::kBadRequest;
    const bool ok = completed && got_err == expected_err &&
                    BrilloErrorCode(got_err) == hermes::kErrorBadRequest &&
                    apdu_calls == 0 && apdus_sent == 0;
    recorder.RecordCheck(
        "ErrorCheck: LoadBPP(malformed local reject, 0 APDUs)", ok,
        (base::TimeTicks::Now() - t0).InMilliseconds(),
        base::StringPrintf("%d -> kErrorBadRequest apduCalls=0 apdus=0",
                           expected_err),
        completed ? base::StringPrintf("%s apduCalls=%d apdus=%d",
                                       FormatLpaError(got_err).c_str(),
                                       apdu_calls, apdus_sent)
                  : "timed out",
        "Malformed BPP rejected locally before sending any APDU");
  }

  return recorder.TakeResults();
}

void RunLpaErrorToBrilloChecks(ResultRecorder* recorder) {
  const base::TimeTicks t0 = base::TimeTicks::Now();
  struct Case {
    const char* label;
    int lpa_err;
    const char* expected_dbus;
  };
  const std::vector<Case> cases = {
      {"Lpa::kNoOpForTestingProfile (900009)",
       lpa::core::Lpa::kDownloadProfileError +
           lpa::core::Lpa::kNoOpForTestingProfile,
       hermes::kErrorTestProfileInProd},
      {"LoadBPP eUICC ErrorReason=9 (NOT TestProfileInProd)",
       lpa::core::Lpa::kDownloadProfileError +
           lpa::card::EuiccCard::kLoadBoundProfilePackageError + 9,
       hermes::kErrorUnknown},
      {"Lpa::kPprNotSupported (900010)",
       lpa::core::Lpa::kDownloadProfileError + lpa::core::Lpa::kPprNotSupported,
       hermes::kErrorUnsupported},
      {"LoadBPP eUICC ErrorReason=10 (NOT Unsupported)",
       lpa::core::Lpa::kDownloadProfileError +
           lpa::card::EuiccCard::kLoadBoundProfilePackageError + 10,
       hermes::kErrorUnknown},
      {"Smdp::kConfirmationCodeRefused (953304)",
       lpa::core::Lpa::kDownloadProfileError +
           lpa::smdp::SmdpClient::kGetBoundProfilePackageError +
           lpa::smdp::SmdpClient::kConfirmationCodeRefused,
       hermes::kErrorMalformedResponse},
      {"Smdp::kConfirmationCodeMissing (953305)",
       lpa::core::Lpa::kDownloadProfileError +
           lpa::smdp::SmdpClient::kGetBoundProfilePackageError +
           lpa::smdp::SmdpClient::kConfirmationCodeMissing,
       hermes::kErrorNeedConfirmationCode},
      {"EuiccCard::GetRat malformed",
       lpa::core::Lpa::kDownloadProfileError +
           lpa::card::EuiccCard::kGetRatError +
           lpa::card::EuiccCard::kMalformedResponse,
       hermes::kErrorMalformedResponse},
  };
  std::vector<std::string> mismatches;
  for (const auto& c : cases) {
    const std::string got = BrilloErrorCode(c.lpa_err);
    if (got != c.expected_dbus) {
      mismatches.push_back(base::StringPrintf("%s: expected=%s got=%s", c.label,
                                              c.expected_dbus, got.c_str()));
    }
  }
  std::ostringstream actual;
  if (mismatches.empty()) {
    actual << cases.size() << "/" << cases.size() << " mappings exact";
  } else {
    for (size_t i = 0; i < mismatches.size(); ++i) {
      if (i > 0) {
        actual << "; ";
      }
      actual << mismatches[i];
    }
  }
  recorder->RecordCheck(
      "ErrorCheck: LpaErrorToBrillo(7 mappings)", mismatches.empty(),
      (base::TimeTicks::Now() - t0).InMilliseconds(),
      base::StringPrintf("%zu/%zu exact D-Bus codes", cases.size(),
                         cases.size()),
      actual.str(),
      "Hermes D-Bus error mapping & raw eUICC ErrorReason non-collision");
}

}  // namespace hermes::tools
