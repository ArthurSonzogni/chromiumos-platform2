// Copyright 2018 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef SHILL_ETHERNET_ETHERNET_H_
#define SHILL_ETHERNET_ETHERNET_H_

#include <linux/if.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include <base/cancelable_callback.h>
#include <base/files/file_path.h>
#include <base/memory/weak_ptr.h>
#include <base/time/time.h>
#include <chromeos/net-base/ip_address.h>
#include <chromeos/net-base/mac_address.h>
#include <chromeos/net-base/neighbor_prober.h>
#include <chromeos/net-base/socket.h>
#include <chromeos/patchpanel/dbus/client.h>

#include "shill/certificate_file.h"
#include "shill/device.h"
#include "shill/refptr_types.h"
#include "shill/store/key_value_store.h"
#include "shill/supplicant/supplicant_eap_state_handler.h"
#include "shill/supplicant/supplicant_event_delegate_interface.h"

namespace shill {

class CertificateFile;
class EapListener;
class EthernetEapProvider;
class EthernetProvider;
class StoreInterface;
class SupplicantEAPStateHandler;
class SupplicantInterfaceProxyInterface;
class SupplicantProcessProxyInterface;

class Ethernet : public Device, public SupplicantEventDelegateInterface {
 public:
  // Delay before the first gateway NUD probe after an 802.1X re-authentication,
  // giving the authenticator switch time after sending EAP-Success to reprogram
  // port VLAN membership and L2 forwarding state before the first ARP/NDP probe
  // is sent.
  static constexpr base::TimeDelta kPostEapReauthGatewayProbeInitialDelay =
      base::Seconds(1);
  // Interval between subsequent gateway NUD probes after an 802.1X
  // re-authentication. Chosen to exceed the Linux kernel's default NUD probe
  // duration (ucast_probes=3 * retrans_time_ms=1000ms = ~3s) so each kernel
  // probe cycle completes before the next NUD_PROBE request is issued.
  static constexpr base::TimeDelta kPostEapReauthGatewayProbeInterval =
      base::Seconds(5);
  // Maximum number of gateway NUD probes to send after an 802.1X
  // re-authentication to accommodate slower switch/RADIUS CoA VLAN transitions.
  static constexpr int kPostEapReauthGatewayProbeMaxAttempts = 3;

  Ethernet(Manager* manager,
           const std::string& link_name,
           std::optional<net_base::MacAddress> mac_address,
           int interface_index);
  Ethernet(const Ethernet&) = delete;
  Ethernet& operator=(const Ethernet&) = delete;

  ~Ethernet() override;

  void Start(EnabledStateChangedCallback callback) override;
  void Stop(EnabledStateChangedCallback callback) override;
  void LinkEvent(unsigned int flags, unsigned int change) override;
  bool Load(const StoreInterface* storage) override;
  bool Save(StoreInterface* storage) override;

  virtual void ConnectTo(EthernetService* service);
  virtual void DisconnectFrom(EthernetService* service);

  // Test to see if conditions are correct for EAP authentication (both
  // credentials and a remote EAP authenticator is present) and initiate
  // an authentication if possible.
  virtual void TryEapAuthentication();

  // Implementation of SupplicantEventDelegateInterface.  These methods
  // are called by SupplicantInterfaceProxy, in response to events from
  // wpa_supplicant.
  void ANQPQueryDone(const std::string& addr,
                     const std::string& result) override {}
  void BSSAdded(const RpcIdentifier& BSS,
                const KeyValueStore& properties) override;
  void BSSRemoved(const RpcIdentifier& BSS) override;
  void Certification(const KeyValueStore& properties) override;
  void EAPEvent(const std::string& status,
                const std::string& parameter) override;
  void InterworkingAPAdded(const RpcIdentifier& BSS,
                           const RpcIdentifier& cred,
                           const KeyValueStore& properties) override;
  void InterworkingSelectDone() override;
  void PropertiesChanged(const KeyValueStore& properties) override;
  void ScanDone(const bool& /*success*/) override;
  void StationAdded(const RpcIdentifier& Station,
                    const KeyValueStore& properties) override {}
  void StationRemoved(const RpcIdentifier& Station) override {}
  void PskMismatch() override {}
  void TermsAndConditions(const std::string& url) override {}

  // Inherited from Device and responds to a neighbor reachability event from
  // patchpanel. Restarts network validation if the event type contradicts the
  // current connection state (neighbor failure + kStateOnline, or neighbour
  // reachable + kStateNoConnectivity).
  void OnNeighborReachabilityEvent(
      int interface_index,
      const net_base::IPAddress& ip_address,
      patchpanel::Client::NeighborRole role,
      patchpanel::Client::NeighborStatus status) override;

  virtual bool link_up() const { return link_up_; }

  std::optional<net_base::MacAddress> permanent_mac_address() const {
    return permanent_mac_address_;
  }

 private:
  friend class EthernetTest;
  friend class EthernetServiceTest;  // For weak_ptr_factory_.

  FRIEND_TEST(EthernetProviderTest, MultipleServices);
  FRIEND_TEST(EthernetTest, RunEthtoolCmdSuccess);
  FRIEND_TEST(EthernetTest, RunEthtoolCmdFail);
  FRIEND_TEST(EthernetTest, ReportEapEventAuthStillNotDoneNoFailure);
  FRIEND_TEST(EthernetTest, ReportEapEventAuthFailure);
  FRIEND_TEST(EthernetTest, ReportEapEventAuthSuccessful);
  FRIEND_TEST(EthernetTest, ReportEapEventWithActiveCaExperiment);

  // Note that the returned string contains PII in the form of the MAC address
  // in raw hex format.
  std::string DeviceStorageSuffix() const override;

  void DropConnection() override;

  // Return a pointer to the EthernetProvider for Ethernet devices.
  EthernetProvider* GetProvider();

  // Return a pointer to the EAP provider for Ethernet devices.
  EthernetEapProvider* GetEapProvider();

  // Return a reference to the shared service that contains EAP credentials
  // for Ethernet.
  ServiceConstRefPtr GetEapService();

  // Invoked by |eap_listener_| when an EAP authenticator is detected.
  void OnEapDetected();

  // Start and stop a supplicant instance on this link.
  bool StartSupplicant();
  void StopSupplicant();

  // Start the EAP authentication process.
  bool StartEapAuthentication();

  // Update our EAP authentication status and restart or re-verify the
  // connection as needed.
  void UpdateEapAuthenticationStatus(bool is_eap_authenticated);

  // Starts the post-EAP-reauthentication gateway reachability check
  // (b/581820172). When an already-authenticated 802.1X link completes
  // re-authentication (e.g., on user login switching from a device certificate
  // to a user certificate), the authenticator switch may transparently move the
  // port to a different VLAN without dropping carrier link. Probing the
  // current gateway via kernel NUD and restarting the network if the gateway
  // becomes unreachable recovers IP connectivity on the new VLAN.
  void StartPostEapReauthGatewayCheck();

  // Callback tasks run as a result of event delegate methods.
  void CertificationTask(const std::string& subject, uint32_t depth);
  void EAPEventTask(const std::string& status, const std::string& parameter);
  void SupplicantStateChangedTask(const std::string& state);

  // Callback task run as a result of TryEapAuthentication().
  void TryEapAuthenticationTask();

  SupplicantProcessProxyInterface* supplicant_process_proxy() const;

  // Accessors for the UsbEthernetMacAddressSource property.
  std::string GetUsbEthernetMacAddressSource(Error* error);

  void RegisterService(EthernetServiceRefPtr service);
  void DeregisterService(EthernetServiceRefPtr service);

  void SetupWakeOnLan();
  // Disable Offload features i the network device.
  // Returns true on success, false on failure
  bool DisableOffloadFeatures();

  void SetUsbEthernetMacAddressSource(const std::string& source,
                                      ResultCallback callback) override;

  // Returns the MAC address on success. Otherwise returns std::nullopt.
  virtual std::optional<net_base::MacAddress> ReadMacAddressFromFile(
      const base::FilePath& file_path);

  // Callback for when netlink sends response on SetInterfaceMac.
  // It runs |callback| with on success or failure. Updates Ethernet MAC address
  // if |error == 0|;
  void OnSetInterfaceMacResponse(const std::string& mac_address_source,
                                 net_base::MacAddress new_mac_address,
                                 ResultCallback callback,
                                 int32_t error);
  // Sets new MAC address and reconnects to the |service_| to renew IP address
  // if needed.
  void set_mac_address(net_base::MacAddress mac_address) override;

  // Returns device bus type on success. Otherwise, returns empty string.
  std::string GetDeviceBusType() const;

  void UpdateLinkSpeed();

  // Runs ethtool command and returns true when command is successfully
  // run otherwise returns false. Note that |ifr_data| field of
  // |interface_command| should already be set when passed in.
  // |ifr_name| is always set to the name of the interface associated
  // with that Device.
  bool RunEthtoolCmd(ifreq* interface_command);

  // Gets driver name from ETHTOOL and notifies driver name of an ethernet
  // connection to metrics.
  void NotifyEthernetDriverName();

  EthernetServiceRefPtr service_;
  bool link_up_;

  std::string usb_ethernet_mac_address_source_;

  std::string bus_type_;

  // Track whether we have completed EAP authentication successfully.
  bool is_eap_authenticated_;

  // Probes gateway L2 reachability following an EAP re-authentication on an
  // already-authenticated connection. Started in StartPostEapReauthGatewayCheck
  // and stopped when the probe window expires, when a gateway NUD failure
  // triggers a connection restart, when the service disconnects, or when the
  // EAP authentication state changes.
  std::unique_ptr<net_base::NeighborProber> eap_reauth_gateway_prober_;

  // Track whether an EAP authenticator has been detected on this link.
  bool is_eap_detected_;
  std::unique_ptr<EapListener> eap_listener_;

  // Track the progress of EAP authentication.
  SupplicantEAPStateHandler eap_state_handler_;

  // Proxy instances used to talk to wpa_supplicant.
  std::unique_ptr<SupplicantInterfaceProxyInterface>
      supplicant_interface_proxy_;
  RpcIdentifier supplicant_interface_path_;
  RpcIdentifier supplicant_network_path_;

  // Certificate file instance to generate public key data for remote
  // authentication.
  CertificateFile certificate_file_;

  // Make sure TryEapAuthenticationTask is only queued for execution once
  // at a time.
  base::CancelableOnceClosure try_eap_authentication_callback_;

  std::unique_ptr<net_base::SocketFactory> socket_factory_ =
      std::make_unique<net_base::SocketFactory>();

  std::optional<net_base::MacAddress> permanent_mac_address_;

  base::WeakPtrFactory<Ethernet> weak_ptr_factory_;
};

}  // namespace shill

#endif  // SHILL_ETHERNET_ETHERNET_H_
