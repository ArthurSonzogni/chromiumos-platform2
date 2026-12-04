// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "vm_tools/garcon/file_chooser_dbus_service.h"

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <base/functional/bind.h>
#include <base/functional/callback.h>
#include <dbus/dbus-protocol.h>
#include <dbus/message.h>
#include <dbus/object_path.h>
#include <gtest/gtest.h>

namespace vm_tools {
namespace garcon {

namespace {

constexpr char kPortalInterfaceName[] =
    "org.freedesktop.impl.portal.FileChooser";
constexpr char kRequestHandle[] =
    "/org/freedesktop/portal/desktop/request/1_42/test_request";

void AppendBoolOption(dbus::MessageWriter* options,
                      const std::string& key,
                      bool value) {
  dbus::MessageWriter entry(nullptr);
  options->OpenDictEntry(&entry);
  entry.AppendString(key);
  entry.AppendVariantOfBool(value);
  options->CloseContainer(&entry);
}

void AppendStringOption(dbus::MessageWriter* options,
                        const std::string& key,
                        const std::string& value) {
  dbus::MessageWriter entry(nullptr);
  options->OpenDictEntry(&entry);
  entry.AppendString(key);
  entry.AppendVariantOfString(value);
  options->CloseContainer(&entry);
}

struct ParsedResponse {
  uint32_t response_code = 99;
  std::vector<std::string> uris;
  bool has_writable = false;
  bool writable = false;
};

ParsedResponse ParseResponse(dbus::Response* response) {
  ParsedResponse parsed;
  EXPECT_NE(response, nullptr);
  if (!response) {
    return parsed;
  }
  EXPECT_EQ(response->GetMessageType(), dbus::Message::MESSAGE_METHOD_RETURN);
  dbus::MessageReader reader(response);
  EXPECT_TRUE(reader.PopUint32(&parsed.response_code));
  if (!reader.HasMoreData()) {
    return parsed;
  }
  dbus::MessageReader array_reader(nullptr);
  if (!reader.PopArray(&array_reader)) {
    ADD_FAILURE() << "Failed to read results array";
    return parsed;
  }
  while (array_reader.HasMoreData()) {
    dbus::MessageReader dict_entry_reader(nullptr);
    if (!array_reader.PopDictEntry(&dict_entry_reader)) {
      ADD_FAILURE() << "Failed to read results dict entry";
      break;
    }
    std::string key;
    if (!dict_entry_reader.PopString(&key)) {
      ADD_FAILURE() << "Failed to read results dict key";
      continue;
    }
    if (key == "uris") {
      dbus::MessageReader variant_reader(nullptr);
      EXPECT_TRUE(dict_entry_reader.PopVariant(&variant_reader));
      EXPECT_TRUE(variant_reader.PopArrayOfStrings(&parsed.uris));
    } else if (key == "writable") {
      parsed.has_writable =
          dict_entry_reader.PopVariantOfBool(&parsed.writable);
    }
  }
  return parsed;
}

}  // namespace

class FileChooserDBusServiceTest : public ::testing::Test {
 protected:
  void SetUp() override {
    service_ = FileChooserDBusService::CreateForTesting(base::BindRepeating(
        &FileChooserDBusServiceTest::HandleSelectFile, base::Unretained(this)));
  }

  std::unique_ptr<dbus::MethodCall> CreateMethodCall(
      const std::string& method_name,
      const std::string& title,
      base::OnceCallback<void(dbus::MessageWriter*)> write_options = {}) {
    auto call =
        std::make_unique<dbus::MethodCall>(kPortalInterfaceName, method_name);
    call->SetSerial(1);
    dbus::MessageWriter writer(call.get());
    writer.AppendObjectPath(dbus::ObjectPath(kRequestHandle));
    writer.AppendString("org.mozilla.Thunderbird");
    writer.AppendString("x11:12345");
    writer.AppendString(title);

    dbus::MessageWriter options_writer(nullptr);
    writer.OpenArray("{sv}", &options_writer);
    if (write_options) {
      std::move(write_options).Run(&options_writer);
    }
    writer.CloseContainer(&options_writer);
    return call;
  }

  std::unique_ptr<dbus::Response> CallOpenFile(dbus::MethodCall* call) {
    return service_->OpenFile(call);
  }

  std::unique_ptr<dbus::Response> CallSaveFile(dbus::MethodCall* call) {
    return service_->SaveFile(call);
  }

  std::unique_ptr<dbus::Response> CallSaveFiles(dbus::MethodCall* call) {
    return service_->SaveFiles(call);
  }

  bool HandleSelectFile(const std::string& type,
                        const std::string& title,
                        const std::string& default_path,
                        const std::string& allowed_extensions,
                        std::vector<std::string>* files) {
    ++call_count_;
    captured_type_ = type;
    captured_title_ = title;
    if (!select_file_result_) {
      return false;
    }
    *files = files_to_return_;
    return true;
  }

  std::unique_ptr<FileChooserDBusService> service_;
  int call_count_ = 0;
  bool select_file_result_ = true;
  std::string captured_type_;
  std::string captured_title_;
  std::vector<std::string> files_to_return_;
};

TEST_F(FileChooserDBusServiceTest, OpenFileMultipleTrueUsesOpenMultiFile) {
  files_to_return_ = {"file:///home/user/alpha.txt",
                      "file:///home/user/beta.txt"};
  auto call = CreateMethodCall("OpenFile", "Attach Files",
                               base::BindOnce([](dbus::MessageWriter* options) {
                                 AppendBoolOption(options, "multiple", true);
                                 AppendBoolOption(options, "directory", false);
                               }));

  auto parsed = ParseResponse(CallOpenFile(call.get()).get());
  EXPECT_EQ(call_count_, 1);
  EXPECT_EQ(captured_type_, "open-multi-file");
  EXPECT_EQ(captured_title_, "Attach Files");
  EXPECT_EQ(parsed.response_code, 0u);
  EXPECT_EQ(parsed.uris, files_to_return_);
  EXPECT_TRUE(parsed.has_writable);
  EXPECT_TRUE(parsed.writable);
}

TEST_F(FileChooserDBusServiceTest,
       OpenFileMultipleTrueAfterUnknownOptionUsesOpenMultiFile) {
  files_to_return_ = {"file:///home/user/alpha.txt",
                      "file:///home/user/beta.txt"};
  auto call =
      CreateMethodCall("OpenFile", "Choose Multiple",
                       base::BindOnce([](dbus::MessageWriter* options) {
                         AppendStringOption(options, "accept_label", "Attach");
                         AppendBoolOption(options, "multiple", true);
                       }));

  auto parsed = ParseResponse(CallOpenFile(call.get()).get());
  EXPECT_EQ(call_count_, 1);
  EXPECT_EQ(captured_type_, "open-multi-file");
  EXPECT_EQ(captured_title_, "Choose Multiple");
  EXPECT_EQ(parsed.response_code, 0u);
  EXPECT_EQ(parsed.uris, files_to_return_);
}

TEST_F(FileChooserDBusServiceTest, OpenFileMultipleFalseUsesOpenFile) {
  files_to_return_ = {"file:///home/user/beta.txt"};
  auto call = CreateMethodCall("OpenFile", "Open Single",
                               base::BindOnce([](dbus::MessageWriter* options) {
                                 AppendBoolOption(options, "multiple", false);
                                 AppendBoolOption(options, "directory", false);
                               }));

  auto parsed = ParseResponse(CallOpenFile(call.get()).get());
  EXPECT_EQ(call_count_, 1);
  EXPECT_EQ(captured_type_, "open-file");
  EXPECT_EQ(captured_title_, "Open Single");
  EXPECT_EQ(parsed.response_code, 0u);
  EXPECT_EQ(parsed.uris, files_to_return_);
}

TEST_F(FileChooserDBusServiceTest, OpenFileMissingMultipleDefaultsToOpenFile) {
  files_to_return_ = {"file:///home/user/only.txt"};
  auto call = CreateMethodCall("OpenFile", "Default Open");

  auto parsed = ParseResponse(CallOpenFile(call.get()).get());
  EXPECT_EQ(call_count_, 1);
  EXPECT_EQ(captured_type_, "open-file");
  EXPECT_EQ(captured_title_, "Default Open");
  EXPECT_EQ(parsed.response_code, 0u);
  EXPECT_EQ(parsed.uris, files_to_return_);
}

TEST_F(FileChooserDBusServiceTest,
       OpenFileMalformedMultipleTypeDefaultsToOpenFile) {
  auto call =
      CreateMethodCall("OpenFile", "Bad Multiple Type",
                       base::BindOnce([](dbus::MessageWriter* options) {
                         AppendStringOption(options, "multiple", "true");
                       }));

  auto parsed = ParseResponse(CallOpenFile(call.get()).get());
  EXPECT_EQ(call_count_, 1);
  EXPECT_EQ(captured_type_, "open-file");
  EXPECT_EQ(captured_title_, "Bad Multiple Type");
  EXPECT_EQ(parsed.response_code, 0u);
}

TEST_F(FileChooserDBusServiceTest,
       OpenFileDirectoryTrueUsesLegacySingleFileFallback) {
  auto call = CreateMethodCall("OpenFile", "Pick Folder",
                               base::BindOnce([](dbus::MessageWriter* options) {
                                 AppendBoolOption(options, "multiple", true);
                                 AppendBoolOption(options, "directory", true);
                               }));

  auto parsed = ParseResponse(CallOpenFile(call.get()).get());
  EXPECT_EQ(call_count_, 1);
  EXPECT_EQ(captured_type_, "open-file");
  EXPECT_EQ(captured_title_, "Pick Folder");
  EXPECT_EQ(parsed.response_code, 0u);
}

TEST_F(FileChooserDBusServiceTest,
       SaveFileAndSaveFilesPassTitleAndUseLegacySaveAs) {
  files_to_return_ = {"file:///home/user/out.txt"};

  auto save_call =
      CreateMethodCall("SaveFile", "Save Document",
                       base::BindOnce([](dbus::MessageWriter* options) {
                         AppendBoolOption(options, "multiple", true);
                       }));
  auto save_parsed = ParseResponse(CallSaveFile(save_call.get()).get());
  EXPECT_EQ(call_count_, 1);
  EXPECT_EQ(captured_type_, "saveas-file");
  EXPECT_EQ(captured_title_, "Save Document");
  EXPECT_EQ(save_parsed.response_code, 0u);
  EXPECT_EQ(save_parsed.uris, files_to_return_);

  auto save_files_call =
      CreateMethodCall("SaveFiles", "Save Attachments",
                       base::BindOnce([](dbus::MessageWriter* options) {
                         AppendBoolOption(options, "multiple", true);
                       }));
  auto save_files_parsed =
      ParseResponse(CallSaveFiles(save_files_call.get()).get());
  EXPECT_EQ(call_count_, 2);
  EXPECT_EQ(captured_type_, "saveas-file");
  EXPECT_EQ(captured_title_, "Save Attachments");
  EXPECT_EQ(save_files_parsed.response_code, 0u);
  EXPECT_EQ(save_files_parsed.uris, files_to_return_);
}

TEST_F(FileChooserDBusServiceTest,
       OpenFileInvalidArgsReturnsErrorWithoutCallingHost) {
  // Missing leading object path (passes string instead of object path).
  {
    auto call =
        std::make_unique<dbus::MethodCall>(kPortalInterfaceName, "OpenFile");
    call->SetSerial(1);
    dbus::MessageWriter writer(call.get());
    writer.AppendString(kRequestHandle);
    writer.AppendString("org.mozilla.Thunderbird");
    writer.AppendString("x11:12345");
    writer.AppendString("Bad Handle");
    auto response = CallOpenFile(call.get());
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->GetMessageType(), dbus::Message::MESSAGE_ERROR);
    EXPECT_EQ(response->GetErrorName(), DBUS_ERROR_INVALID_ARGS);
  }

  // Missing options dictionary.
  {
    auto call =
        std::make_unique<dbus::MethodCall>(kPortalInterfaceName, "OpenFile");
    call->SetSerial(2);
    dbus::MessageWriter writer(call.get());
    writer.AppendObjectPath(dbus::ObjectPath(kRequestHandle));
    writer.AppendString("org.mozilla.Thunderbird");
    writer.AppendString("x11:12345");
    writer.AppendString("Missing Options");
    auto response = CallOpenFile(call.get());
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->GetMessageType(), dbus::Message::MESSAGE_ERROR);
    EXPECT_EQ(response->GetErrorName(), DBUS_ERROR_INVALID_ARGS);
  }

  // Trailing unexpected argument after options dictionary.
  {
    auto call = CreateMethodCall("OpenFile", "Trailing Arg");
    dbus::MessageWriter writer(call.get());
    writer.AppendString("unexpected");
    auto response = CallOpenFile(call.get());
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->GetMessageType(), dbus::Message::MESSAGE_ERROR);
    EXPECT_EQ(response->GetErrorName(), DBUS_ERROR_INVALID_ARGS);
  }

  // Empty non-dict array (osssas).
  {
    auto call =
        std::make_unique<dbus::MethodCall>(kPortalInterfaceName, "OpenFile");
    call->SetSerial(4);
    dbus::MessageWriter writer(call.get());
    writer.AppendObjectPath(dbus::ObjectPath(kRequestHandle));
    writer.AppendString("org.mozilla.Thunderbird");
    writer.AppendString("x11:12345");
    writer.AppendString("Empty Non-Dict Array");
    writer.AppendArrayOfStrings({});
    auto response = CallOpenFile(call.get());
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->GetMessageType(), dbus::Message::MESSAGE_ERROR);
    EXPECT_EQ(response->GetErrorName(), DBUS_ERROR_INVALID_ARGS);
  }

  // Non-empty non-dict array (osssas).
  {
    auto call =
        std::make_unique<dbus::MethodCall>(kPortalInterfaceName, "OpenFile");
    call->SetSerial(5);
    dbus::MessageWriter writer(call.get());
    writer.AppendObjectPath(dbus::ObjectPath(kRequestHandle));
    writer.AppendString("org.mozilla.Thunderbird");
    writer.AppendString("x11:12345");
    writer.AppendString("Non-Dict Array");
    writer.AppendArrayOfStrings({"multiple"});
    auto response = CallOpenFile(call.get());
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->GetMessageType(), dbus::Message::MESSAGE_ERROR);
    EXPECT_EQ(response->GetErrorName(), DBUS_ERROR_INVALID_ARGS);
  }

  // Non-variant dictionary (osssa{ss}).
  {
    auto call =
        std::make_unique<dbus::MethodCall>(kPortalInterfaceName, "OpenFile");
    call->SetSerial(6);
    dbus::MessageWriter writer(call.get());
    writer.AppendObjectPath(dbus::ObjectPath(kRequestHandle));
    writer.AppendString("org.mozilla.Thunderbird");
    writer.AppendString("x11:12345");
    writer.AppendString("Non-Variant Dict");
    dbus::MessageWriter options(nullptr);
    writer.OpenArray("{ss}", &options);
    dbus::MessageWriter entry(nullptr);
    options.OpenDictEntry(&entry);
    entry.AppendString("multiple");
    entry.AppendString("true");
    options.CloseContainer(&entry);
    writer.CloseContainer(&options);
    auto response = CallOpenFile(call.get());
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->GetMessageType(), dbus::Message::MESSAGE_ERROR);
    EXPECT_EQ(response->GetErrorName(), DBUS_ERROR_INVALID_ARGS);
  }

  // Non-string dictionary key (osssa{iv}).
  {
    auto call =
        std::make_unique<dbus::MethodCall>(kPortalInterfaceName, "OpenFile");
    call->SetSerial(7);
    dbus::MessageWriter writer(call.get());
    writer.AppendObjectPath(dbus::ObjectPath(kRequestHandle));
    writer.AppendString("org.mozilla.Thunderbird");
    writer.AppendString("x11:12345");
    writer.AppendString("Non-String Key");
    dbus::MessageWriter options(nullptr);
    writer.OpenArray("{iv}", &options);
    dbus::MessageWriter entry(nullptr);
    options.OpenDictEntry(&entry);
    entry.AppendInt32(1);
    entry.AppendVariantOfBool(true);
    options.CloseContainer(&entry);
    writer.CloseContainer(&options);
    auto response = CallOpenFile(call.get());
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->GetMessageType(), dbus::Message::MESSAGE_ERROR);
    EXPECT_EQ(response->GetErrorName(), DBUS_ERROR_INVALID_ARGS);
  }

  EXPECT_EQ(call_count_, 0);
}

TEST_F(FileChooserDBusServiceTest, SelectFileFailureReturnsErrorCode) {
  select_file_result_ = false;
  auto call = CreateMethodCall("OpenFile", "Host Failure");

  auto parsed = ParseResponse(CallOpenFile(call.get()).get());
  EXPECT_EQ(call_count_, 1);
  EXPECT_EQ(captured_type_, "open-file");
  EXPECT_EQ(captured_title_, "Host Failure");
  EXPECT_EQ(parsed.response_code, 1u);
  EXPECT_TRUE(parsed.uris.empty());
  EXPECT_FALSE(parsed.has_writable);
}

}  // namespace garcon
}  // namespace vm_tools
