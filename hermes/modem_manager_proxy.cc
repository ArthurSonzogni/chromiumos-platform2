// Copyright 2021 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "hermes/modem_manager_proxy.h"

#include <optional>
#include <utility>

#include <ModemManager/ModemManager.h>

namespace {

constexpr auto kInhibitTimeout = base::Minutes(1);

}

namespace hermes {

ModemManagerProxy::ModemManagerProxy(const scoped_refptr<dbus::Bus>& bus,
                                     bool sgp22_v25_enabled)
    : bus_(bus),
      object_manager_proxy_(
          std::make_unique<org::freedesktop::DBus::ObjectManagerProxy>(
              bus,
              modemmanager::kModemManager1ServiceName,
              dbus::ObjectPath(modemmanager::kModemManager1ServicePath))),
      mm_proxy_(std::make_unique<org::freedesktop::ModemManager1Proxy>(
          bus, modemmanager::kModemManager1ServiceName)),
      modem_appeared_(false),
      sgp22_v25_enabled_(sgp22_v25_enabled),
      weak_factory_(this) {
  VLOG(2) << __func__ << ": sgp22_v25_enabled=" << sgp22_v25_enabled_;
  auto on_interface_added = base::BindRepeating(
      &ModemManagerProxy::OnInterfaceAdded, weak_factory_.GetWeakPtr());
  auto on_interface_removed = base::BindRepeating(
      &ModemManagerProxy::OnInterfaceRemoved, weak_factory_.GetWeakPtr());
  auto on_dbus_signal_connected =
      base::BindRepeating([](const std::string& interface,
                             const std::string& signal, bool success) {
        if (!success) {
          LOG(ERROR) << "Failed to connect to signal " << interface << "."
                     << signal;
        }
      });
  object_manager_proxy_->RegisterInterfacesAddedSignalHandler(
      std::move(on_interface_added), on_dbus_signal_connected);
  object_manager_proxy_->RegisterInterfacesRemovedSignalHandler(
      std::move(on_interface_removed), on_dbus_signal_connected);
}

ModemManagerProxy::ModemManagerProxy() : weak_factory_(this) {}

void ModemManagerProxy::RegisterModemAppearedCallback(base::OnceClosure cb) {
  VLOG(2) << __func__;
  on_modem_appeared_cb_ = std::move(cb);
}

void ModemManagerProxy::WaitForModem(base::OnceClosure cb) {
  VLOG(2) << __func__;
  if (modem_proxy_) {
    std::move(cb).Run();
    return;
  }
  auto on_service_available =
      base::BindOnce(&ModemManagerProxy::WaitForModemStepGetObjects,
                     weak_factory_.GetWeakPtr(), std::move(cb));
  object_manager_proxy_->GetObjectProxy()->WaitForServiceToBeAvailable(
      std::move((on_service_available)));
}

void ModemManagerProxy::WaitForModemStepGetObjects(base::OnceClosure cb, bool) {
  VLOG(2) << __func__;
  auto error_cb = base::BindOnce([](brillo::Error* err) {
    LOG(ERROR) << "Could not get MM managed objects: " << err->GetDomain()
               << ": " << err->GetCode() << ": " << err->GetMessage();
  });
  object_manager_proxy_->GetManagedObjectsAsync(
      base::BindOnce(&ModemManagerProxy::WaitForModemStepLast,
                     weak_factory_.GetWeakPtr(), std::move(cb)),
      std::move(error_cb));
}

void ModemManagerProxy::WaitForModemStepLast(
    base::OnceClosure cb,
    const DBusObjectsWithProperties& dbus_objects_with_properties) {
  VLOG(2) << __func__;
  for (const auto& object_properties_pair : dbus_objects_with_properties) {
    VLOG(2) << __func__ << ": " << object_properties_pair.first.value();
    if (!object_properties_pair.second.contains(
            modemmanager::kModemManager1ModemInterface)) {
      continue;
    }
    LOG(INFO) << __func__ << ": Found " << object_properties_pair.first.value();
    RegisterModemAppearedCallback(std::move(cb));
    OnNewModemDetected(dbus::ObjectPath{object_properties_pair.first.value()});
    return;
  }
  LOG(INFO) << __func__ << ": Waiting for modem...";
  RegisterModemAppearedCallback(std::move(cb));
}

void ModemManagerProxy::OnInterfaceAdded(
    const dbus::ObjectPath& object_path,
    const DBusInterfaceToProperties& properties) {
  brillo::ErrorPtr error;
  VLOG(2) << __func__ << ": " << object_path.value();
  if (!properties.contains(modemmanager::kModemManager1ModemInterface)) {
    VLOG(2) << __func__ << "Interfaces added, but not modem interface.";
    return;
  }
  OnNewModemDetected(object_path);
}

void ModemManagerProxy::OnInterfaceRemoved(
    const dbus::ObjectPath& object_path,
    const std::vector<std::string>& iface) {
  brillo::ErrorPtr error;
  VLOG(2) << __func__ << ": " << object_path.value();
  if (!std::ranges::contains(iface,
                             modemmanager::kModemManager1ModemInterface)) {
    VLOG(2) << __func__ << "Interfaces removed, but not modem interface.";
    return;
  }
  if (!modem_proxy_) {
    VLOG(2) << "Not tracking any modem. Ignoring removal of modem interface on "
            << object_path.value();
    return;
  }
  if (modem_proxy_->GetObjectPath() != object_path) {
    return;
  }
  LOG(INFO) << "Clearing modem proxy for "
            << modem_proxy_->GetObjectPath().value();
  modem_proxy_.reset();
  inhibit_timeout_cb_.Cancel();
  if (pending_inhibit_cb_) {
    std::move(pending_inhibit_cb_).Run(kModemManagerError);
  }
}

void ModemManagerProxy::OnNewModemDetected(dbus::ObjectPath object_path) {
  LOG(INFO) << __func__ << ": New modem detected at " << object_path.value();
  // TODO(b/229183415): Listen for dbus name owner changes instead of
  // kFirstModemAfterRestart
  const char kFirstModemAfterMMRestart[] =
      "/org/freedesktop/ModemManager1/Modem/0";
  if (modem_proxy_ && object_path.value() != kFirstModemAfterMMRestart) {
    LOG(INFO) << "Already tracking " << modem_proxy_->GetObjectPath().value()
              << ". Ignoring " << object_path.value();
    return;
  }
  if (modem_proxy_) {
    modem_proxy_.reset();
    inhibit_timeout_cb_.Cancel();
    if (pending_inhibit_cb_) {
      auto weak_this = weak_factory_.GetWeakPtr();
      std::move(pending_inhibit_cb_).Run(kModemManagerError);
      if (!weak_this) {
        return;
      }
    }
  }
  modem_appeared_ = true;
  modem_proxy_ = std::make_unique<org::freedesktop::ModemManager1::ModemProxy>(
      bus_, modemmanager::kModemManager1ServiceName, object_path);
  modem_proxy_->InitializeProperties(base::BindRepeating(
      &ModemManagerProxy::OnPropertiesChanged, weak_factory_.GetWeakPtr()));
}

void ModemManagerProxy::OnPropertiesChanged(
    org::freedesktop::ModemManager1::ModemProxyInterface* modem_proxy_interface,
    const std::string& prop) {
  VLOG(3) << __func__ << " : " << prop << " changed.";

  if (sgp22_v25_enabled_ && prop == MM_MODEM_PROPERTY_CURRENTCAPABILITIES) {
    UpdateCachedCapabilities();
  }

  // wait for all properties that we will be read by ModemMbim.
  if (!modem_proxy_->GetProperties()->ports.is_valid() ||
      !modem_proxy_->GetProperties()->state.is_valid()) {
    return;
  }

  if (prop == MM_MODEM_PROPERTY_STATE && pending_inhibit_cb_ &&
      IsModemSafeToInhibit()) {
    inhibit_timeout_cb_.Cancel();
    InhibitDeviceInternal(/*inhibit=*/true, /*allow_wait=*/false,
                          std::move(pending_inhibit_cb_));
    return;
  }

  // Ignore on_modem_appeared_cb if a property update on an existing
  // modem_proxy_ triggered this call.
  if (!modem_appeared_) {
    return;
  }
  modem_appeared_ = false;
  std::string mbim_port;
  for (const auto& [port, port_type] : modem_proxy_->ports()) {
    if (port_type == MM_MODEM_PORT_TYPE_MBIM) {
      mbim_port = port;
      break;
    }
  }
  if (cached_mbim_port_.has_value() && cached_mbim_port_ != mbim_port) {
    LOG(ERROR) << "Unexpected modem appeared at " << mbim_port;
    return;
  }
  cached_mbim_port_ = mbim_port;
  if (!on_modem_appeared_cb_.is_null()) {
    std::move(on_modem_appeared_cb_).Run();
  }
}

void ModemManagerProxy::UpdateCachedCapabilities() {
  if (!modem_proxy_) {
    return;
  }
  if (modem_proxy_->GetProperties()->current_capabilities.is_valid()) {
    cached_is_5g_supported_ =
        (modem_proxy_->current_capabilities() & MM_MODEM_CAPABILITY_5GNR) != 0;
  }
}

std::string ModemManagerProxy::GetMbimPort() const {
  if (!cached_mbim_port_.has_value()) {
    LOG(ERROR) << __func__ << ": Primary port has never been read.";
    return "";
  }
  return cached_mbim_port_.value();
}

bool ModemManagerProxy::Is5gSupported() const {
  return sgp22_v25_enabled_ && cached_is_5g_supported_.value_or(false);
}

void ModemManagerProxy::Uninhibit() {
  uninhibit_cb_.Cancel();
  if (inhibited_uid_.has_value()) {
    InhibitDevice(false, base::BindOnce([](int err) {
                    VLOG(2) << "Uninhibit completed with err: " << err;
                  }));
  }
}

void ModemManagerProxy::ScheduleUninhibit(base::TimeDelta timeout) {
  LOG(INFO) << "Uninhibiting in " << timeout.InSeconds() << " seconds.";
  uninhibit_cb_.Cancel();

  uninhibit_cb_.Reset(base::BindOnce(&ModemManagerProxy::Uninhibit,
                                     weak_factory_.GetWeakPtr()));
  base::SequencedTaskRunner::GetCurrentDefault()->PostDelayedTask(
      FROM_HERE, uninhibit_cb_.callback(), timeout);
}

void ModemManagerProxy::WaitForModemAndInhibit(ResultCallback cb) {
  // wait for modem if another daemon has inhibited MM. If Hermes has inhibited
  // MM, then we needn't wait for the modem.
  if (inhibited_uid_.has_value()) {
    LOG(INFO) << inhibited_uid_.value() << " is already inhibited.";
    OnInhibitSuccess(/*inhibit*/ true, inhibited_uid_.value(), std::move(cb));
    return;
  }
  WaitForModem(base::BindOnce(&ModemManagerProxy::InhibitDevice,
                              weak_factory_.GetWeakPtr(), true, std::move(cb)));
}

void ModemManagerProxy::InhibitDevice(bool inhibit, ResultCallback cb) {
  InhibitDeviceInternal(inhibit, /*allow_wait=*/true, std::move(cb));
}

void ModemManagerProxy::InhibitDeviceInternal(bool inhibit,
                                              bool allow_wait,
                                              ResultCallback cb) {
  LOG(INFO) << __func__ << ": inhibit = " << inhibit;
  if (!inhibit && !inhibited_uid_.has_value()) {
    LOG(ERROR) << "No inhibited device found.";
    std::move(cb).Run(kModemManagerError);
    return;
  }

  if (inhibit && (!modem_proxy_ || modem_proxy_->device().empty())) {
    LOG(ERROR) << __func__ << ": Device identifier unavailable.";
    std::move(cb).Run(kModemManagerError);
    return;
  }

  if (inhibit && pending_inhibit_cb_) {
    LOG(ERROR) << __func__ << ": Inhibit already pending.";
    std::move(cb).Run(kModemManagerError);
    return;
  }

  if (inhibit && allow_wait && !IsModemSafeToInhibit()) {
    LOG(INFO) << "Waiting for modem to become safe to inhibit";
    pending_inhibit_cb_ = std::move(cb);
    inhibit_timeout_cb_.Reset(base::BindOnce(&ModemManagerProxy::InhibitTimeout,
                                             weak_factory_.GetWeakPtr()));
    base::SequencedTaskRunner::GetCurrentDefault()->PostDelayedTask(
        FROM_HERE, inhibit_timeout_cb_.callback(), kInhibitTimeout);
    return;
  }

  if (inhibit && sgp22_v25_enabled_) {
    // Cache 5G capability before inhibiting, since inhibiting removes the
    // ModemManager1.Modem object from D-Bus and resets modem_proxy_.
    UpdateCachedCapabilities();
    if (!cached_is_5g_supported_.has_value()) {
      auto* props = modem_proxy_->GetProperties();
      if (props->current_capabilities.GetAndBlock()) {
        UpdateCachedCapabilities();
      }
    }
  }

  auto uid = inhibit ? modem_proxy_->device() : inhibited_uid_.value();
  constexpr int kInhibitTimeoutMilliseconds = 15000;
  brillo::ErrorPtr error;
  // This is a synchronous call to avoid a race condition where another inhibit
  // call comes in and we use a stale value of inhibited_uid_.
  mm_proxy_->InhibitDevice(uid, inhibit, &error, kInhibitTimeoutMilliseconds);
  if (error) {
    LOG(ERROR) << error->GetMessage();
    std::move(cb).Run(kModemManagerError);
  } else {
    OnInhibitSuccess(inhibit, uid, std::move(cb));
  }
}

void ModemManagerProxy::InhibitTimeout() {
  if (!pending_inhibit_cb_) {
    return;
  }
  ResultCallback cb = std::move(pending_inhibit_cb_);
  if (!IsModemSafeToInhibit()) {
    std::move(cb).Run(kModemManagerError);
    return;
  }
  InhibitDeviceInternal(/*inhibit=*/true, /*allow_wait=*/false, std::move(cb));
}

void ModemManagerProxy::OnInhibitSuccess(bool inhibit,
                                         std::basic_string<char> uid,
                                         ResultCallback cb) {
  VLOG(2) << __func__;
  inhibited_uid_ =
      inhibit ? std::optional<std::basic_string<char>>{uid} : std::nullopt;

  // uninhibit automatically if we exceed the max duration allowed for a
  // Hermes operation.
  uninhibit_cb_.Cancel();
  if (inhibit) {
    ScheduleUninhibit(kHermesTimeout);
    std::move(cb).Run(kSuccess);
    return;
  }

  std::move(cb).Run(kSuccess);
}

bool ModemManagerProxy::IsModemSafeToInhibit() {
  if (!modem_proxy_) {
    return false;
  }

  // modem_proxy_ seems to miss property updates at times. If property updates
  // were working perfectly, one could check modem_proxy_->state() instead of
  // reading the state from MM.
  brillo::ErrorPtr error;
  auto resp = brillo::dbus_utils::CallMethodAndBlock(
      modem_proxy_->GetObjectProxy(), dbus::kDBusPropertiesInterface,
      dbus::kDBusPropertiesGet, &error,
      std::string(modemmanager::kModemManager1ModemInterface),
      std::string(MM_MODEM_PROPERTY_STATE));
  if (!resp) {
    return false;
  }
  std::int32_t state;
  dbus::MessageReader reader(resp.get());
  if (!reader.PopVariantOfInt32(&state)) {
    LOG(WARNING) << "Error popping Int32 entry from D-Bus message";
    return false;
  }

  if (state == MM_MODEM_STATE_ENABLING || state == MM_MODEM_STATE_DISABLING ||
      state == MM_MODEM_STATE_INITIALIZING ||
      state == MM_MODEM_STATE_CONNECTING ||
      state == MM_MODEM_STATE_DISCONNECTING) {
    LOG(INFO) << "Modem in a transitional state, state = " << state;
    return false;
  }
  return true;
}

}  // namespace hermes
