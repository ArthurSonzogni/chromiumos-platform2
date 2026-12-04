// Copyright 2022 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "vm_tools/garcon/file_chooser_dbus_service.h"

#include <map>
#include <string>
#include <utility>
#include <vector>

#include <base/functional/bind.h>
#include <base/logging.h>
#include <base/memory/ptr_util.h>
#include <dbus/dbus-protocol.h>
#include <dbus/object_path.h>

#include "vm_tools/garcon/host_notifier.h"

namespace {

const char kPortalServiceName[] = "org.freedesktop.impl.portal.desktop.cros";
const char kPortalInterfaceName[] = "org.freedesktop.impl.portal.FileChooser";
const char kPortalServicePath[] = "/org/freedesktop/portal/desktop";

constexpr char kFileChooserRequestSignature[] = "osssa{sv}";
constexpr char kSelectFileTypeOpenFile[] = "open-file";
constexpr char kSelectFileTypeOpenMultiFile[] = "open-multi-file";
constexpr char kSelectFileTypeSaveAsFile[] = "saveas-file";

void HandleSynchronousDBusMethodCall(
    base::RepeatingCallback<std::unique_ptr<dbus::Response>(dbus::MethodCall*)>
        handler,
    dbus::MethodCall* method_call,
    dbus::ExportedObject::ResponseSender response_sender) {
  auto response = handler.Run(method_call);
  if (!response) {
    response = dbus::Response::FromMethodCall(method_call);
  }

  std::move(response_sender).Run(std::move(response));
}

}  // namespace

namespace vm_tools {
namespace garcon {

FileChooserDBusService::FileChooserDBusService(
    SelectFileCallback select_file_callback)
    : select_file_callback_(std::move(select_file_callback)) {}

// static
std::unique_ptr<FileChooserDBusService> FileChooserDBusService::Create(
    vm_tools::garcon::HostNotifier* host_notifier) {
  auto service =
      base::WrapUnique(new FileChooserDBusService(base::BindRepeating(
          &HostNotifier::SelectFile, base::Unretained(host_notifier))));

  if (!service->Init()) {
    return nullptr;
  }

  return service;
}

// static
std::unique_ptr<FileChooserDBusService>
FileChooserDBusService::CreateForTesting(
    SelectFileCallback select_file_callback) {
  return base::WrapUnique(
      new FileChooserDBusService(std::move(select_file_callback)));
}

bool FileChooserDBusService::Init() {
  bus_ = new dbus::Bus(dbus::Bus::Options());

  if (!bus_->Connect()) {
    LOG(ERROR) << "Failed to connect to session bus";
    return false;
  }

  exported_object_ =
      bus_->GetExportedObject(dbus::ObjectPath(kPortalServicePath));
  if (!exported_object_) {
    LOG(ERROR) << "Failed to export " << kPortalServicePath << " object";
    return false;
  }

  if (!RegisterMethods()) {
    LOG(ERROR) << "Failed to export methods";
    return false;
  }

  if (!bus_->RequestOwnershipAndBlock(kPortalServiceName,
                                      dbus::Bus::REQUIRE_PRIMARY)) {
    LOG(ERROR) << "Unable to take ownership of " << kPortalServiceName;
    return false;
  }

  return true;
}

bool FileChooserDBusService::RegisterMethods() {
  using ServiceMethod = std::unique_ptr<dbus::Response> (
      FileChooserDBusService::*)(dbus::MethodCall*);
  const std::map<const char*, ServiceMethod> kServiceMethods = {
      {"OpenFile", &FileChooserDBusService::OpenFile},
      {"SaveFile", &FileChooserDBusService::SaveFile},
      {"SaveFiles", &FileChooserDBusService::SaveFiles},
  };

  for (const auto& iter : kServiceMethods) {
    const bool ret = exported_object_->ExportMethodAndBlock(
        kPortalInterfaceName, iter.first,
        base::BindRepeating(
            &HandleSynchronousDBusMethodCall,
            base::BindRepeating(iter.second, base::Unretained(this))));
    if (!ret) {
      LOG(ERROR) << "Failed to export method " << iter.first;
      return false;
    }
  }

  return true;
}

std::unique_ptr<dbus::Response> FileChooserDBusService::OpenFile(
    dbus::MethodCall* method_call) {
  return SelectFile(method_call, kSelectFileTypeOpenFile);
}

std::unique_ptr<dbus::Response> FileChooserDBusService::SaveFile(
    dbus::MethodCall* method_call) {
  return SelectFile(method_call, kSelectFileTypeSaveAsFile);
}

std::unique_ptr<dbus::Response> FileChooserDBusService::SaveFiles(
    dbus::MethodCall* method_call) {
  return SelectFile(method_call, kSelectFileTypeSaveAsFile);
}

std::unique_ptr<dbus::Response> FileChooserDBusService::SelectFile(
    dbus::MethodCall* method_call, const std::string& type) {
  if (method_call->GetSignature() != kFileChooserRequestSignature) {
    LOG(ERROR) << "Unexpected FileChooser D-Bus signature: "
               << method_call->GetSignature();
    return dbus::ErrorResponse::FromMethodCall(
        method_call, DBUS_ERROR_INVALID_ARGS, "Invalid FileChooser arguments");
  }

  dbus::MessageReader reader(method_call);
  dbus::ObjectPath handle;
  std::string app_id;
  std::string parent_window;
  std::string title;
  dbus::MessageReader options_reader(nullptr);
  if (!reader.PopObjectPath(&handle) || !reader.PopString(&app_id) ||
      !reader.PopString(&parent_window) || !reader.PopString(&title) ||
      !reader.PopArray(&options_reader) || reader.HasMoreData()) {
    LOG(ERROR) << "Failed to parse FileChooser D-Bus request arguments";
    return dbus::ErrorResponse::FromMethodCall(
        method_call, DBUS_ERROR_INVALID_ARGS, "Invalid FileChooser arguments");
  }

  bool multiple = false;
  bool directory = false;
  while (options_reader.HasMoreData()) {
    dbus::MessageReader dict_entry_reader(nullptr);
    if (!options_reader.PopDictEntry(&dict_entry_reader)) {
      LOG(ERROR) << "Failed to parse FileChooser options entry";
      return dbus::ErrorResponse::FromMethodCall(
          method_call, DBUS_ERROR_INVALID_ARGS, "Invalid FileChooser options");
    }
    std::string key;
    if (!dict_entry_reader.PopString(&key)) {
      LOG(ERROR) << "Failed to parse FileChooser option key";
      return dbus::ErrorResponse::FromMethodCall(
          method_call, DBUS_ERROR_INVALID_ARGS, "Invalid FileChooser options");
    }
    if (key == "multiple") {
      bool value = false;
      if (dict_entry_reader.PopVariantOfBool(&value)) {
        multiple = value;
      }
    } else if (key == "directory") {
      bool value = false;
      if (dict_entry_reader.PopVariantOfBool(&value)) {
        directory = value;
      }
    }
  }

  const std::string effective_type =
      (type == kSelectFileTypeOpenFile && multiple && !directory)
          ? kSelectFileTypeOpenMultiFile
          : type;

  std::string default_path;
  std::string allowed_extensions;
  std::vector<std::string> files;

  std::unique_ptr<dbus::Response> dbus_response(
      dbus::Response::FromMethodCall(method_call));
  dbus::MessageWriter writer(dbus_response.get());

  if (!select_file_callback_.Run(effective_type, title, default_path,
                                 allowed_extensions, &files)) {
    writer.AppendUint32(1);  // error
    return dbus_response;
  }

  writer.AppendUint32(0);  // success

  dbus::MessageWriter array_writer(nullptr);
  dbus::MessageWriter dict_entry_writer(nullptr);
  dbus::MessageWriter array_of_strings_writer(nullptr);

  writer.OpenArray("{sv}", &array_writer);

  array_writer.OpenDictEntry(&dict_entry_writer);
  dict_entry_writer.AppendString("uris");
  dict_entry_writer.OpenVariant("as", &array_of_strings_writer);
  array_of_strings_writer.AppendArrayOfStrings(files);
  dict_entry_writer.CloseContainer(&array_of_strings_writer);
  array_writer.CloseContainer(&dict_entry_writer);

  array_writer.OpenDictEntry(&dict_entry_writer);
  dict_entry_writer.AppendString("writable");
  dict_entry_writer.AppendVariantOfBool(true);
  array_writer.CloseContainer(&dict_entry_writer);

  writer.CloseContainer(&array_writer);
  return dbus_response;
}

}  // namespace garcon
}  // namespace vm_tools
