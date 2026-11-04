// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

use std::sync::{Arc, Mutex};
use std::time::Duration;

use dbus::blocking::Connection;
use dbus::message::MatchRule;
use protobuf::{EnumOrUnknown, Message};
use system_api::UserDataAuth::*;

use crate::printer::Printer;
use crate::proto_print::ProtoDebugPrint;

pub const USER_DATA_AUTH_SERVICE_NAME: &str = "org.chromium.UserDataAuth";
pub const USER_DATA_AUTH_SERVICE_PATH: &str = "/org/chromium/UserDataAuth";

pub const INTERFACE_USER_DATA_AUTH: &str = "org.chromium.UserDataAuthInterface";
pub const INTERFACE_PKCS11: &str = "org.chromium.CryptohomePkcs11Interface";
pub const INTERFACE_MISC: &str = "org.chromium.CryptohomeMiscInterface";

// Five minutes is enough to wait for any TPM operations, sync() calls, etc.
const DEFAULT_DBUS_TIMEOUT_MS: u64 = 300_000;

/// Formats a D-Bus error in the same way as `BrilloErrorToString(brillo::Error* err)`:
/// `(domain, code, message)` ->
/// `(dbus, <error_name>, Error calling D-Bus method: <interface>.<method>: <error_message>)`.
pub fn dbus_error_to_brillo_string(interface: &str, method: &str, err: &dbus::Error) -> String {
    if let Some(code) = err.name() {
        let msg = err.message().unwrap_or("");
        format!(
            "(dbus, {}, Error calling D-Bus method: {}.{}: {})",
            code, interface, method, msg
        )
    } else {
        format!(
            "(dbus, org.freedesktop.DBus.Error.Failed, Failed to call D-Bus method: {}.{})",
            interface, method
        )
    }
}

trait ProtoTransport {
    fn call_proto_bytes(
        &self,
        interface: &str,
        method: &str,
        req_bytes: &[u8],
    ) -> Result<Vec<u8>, String>;
}

pub struct DbusClient {
    conn: Connection,
}

impl ProtoTransport for DbusClient {
    fn call_proto_bytes(
        &self,
        interface: &str,
        method: &str,
        req_bytes: &[u8],
    ) -> Result<Vec<u8>, String> {
        let timeout = Duration::from_millis(DEFAULT_DBUS_TIMEOUT_MS);
        let proxy = self.conn.with_proxy(
            USER_DATA_AUTH_SERVICE_NAME,
            USER_DATA_AUTH_SERVICE_PATH,
            timeout,
        );
        let (resp_bytes,): (Vec<u8>,) = proxy
            .method_call(interface, method, (req_bytes.to_vec(),))
            .map_err(|e| dbus_error_to_brillo_string(interface, method, &e))?;
        Ok(resp_bytes)
    }
}

impl DbusClient {
    pub fn connect_system() -> Result<Self, dbus::Error> {
        Connection::new_system().map(|conn| Self { conn })
    }

    pub fn call_proto_method<Req: Message, Resp: Message>(
        &self,
        interface: &str,
        method: &str,
        req: &Req,
    ) -> Result<Resp, String> {
        TransportCall::call_proto_method(self, interface, method, req)
    }

    pub fn call_proto_method_async_ignore<Req: Message>(
        &self,
        interface: &str,
        method: &str,
        req: &Req,
    ) {
        let req_bytes = req.write_to_bytes().unwrap_or_default();
        if let Ok(msg) = dbus::Message::new_method_call(
            USER_DATA_AUTH_SERVICE_NAME,
            USER_DATA_AUTH_SERVICE_PATH,
            interface,
            method,
        ) {
            let msg = msg.append1(req_bytes);
            let _ = self.conn.channel().send(msg);
            self.conn.channel().flush();
        }
    }

    pub fn connection(&self) -> &Connection {
        &self.conn
    }
}

pub trait ReplyWithError: Message {
    fn error_code(&self) -> EnumOrUnknown<CryptohomeErrorCode>;

    fn error_value(&self) -> Option<i32> {
        let err = self.error_code();
        if err != EnumOrUnknown::new(CryptohomeErrorCode::CRYPTOHOME_ERROR_NOT_SET) {
            Some(err.value())
        } else {
            None
        }
    }
}

macro_rules! impl_reply_with_error {
    ($($t:ty),* $(,)?) => {
        $(
            impl ReplyWithError for $t {
                fn error_code(&self) -> EnumOrUnknown<CryptohomeErrorCode> {
                    self.error
                }
            }
        )*
    };
}

impl_reply_with_error!(
    AddAuthFactorReply,
    AuthenticateAuthFactorReply,
    CreatePersistentUserReply,
    ExtendAuthSessionReply,
    GetAccountDiskUsageReply,
    GetAuthSessionStatusReply,
    GetLoginStatusReply,
    GetRsuDeviceIdReply,
    GetVaultPropertiesReply,
    ListAuthFactorsReply,
    LockFactorUntilRebootReply,
    LockToSingleUserMountUntilRebootReply,
    MigrateLegacyFingerprintsReply,
    NeedsDircryptoMigrationReply,
    PrepareAuthFactorReply,
    PrepareEphemeralVaultReply,
    PrepareGuestVaultReply,
    PreparePersistentVaultReply,
    PrepareVaultForMigrationReply,
    RelabelAuthFactorReply,
    RemoveAuthFactorReply,
    RemoveReply,
    ReplaceAuthFactorReply,
    ResetApplicationContainerReply,
    StartAuthSessionReply,
    StartMigrateToDircryptoReply,
    TerminateAuthFactorReply,
    UnmountReply,
    UpdateAuthFactorReply,
);

struct TransportCall<'a>(Option<&'a dyn ProtoTransport>);

impl<'a> TransportCall<'a> {
    fn from_client(client: Option<&'a DbusClient>) -> Self {
        Self(client.map(|c| c as &dyn ProtoTransport))
    }

    fn call_proto_method<Req: Message, Resp: Message>(
        transport: &dyn ProtoTransport,
        interface: &str,
        method: &str,
        req: &Req,
    ) -> Result<Resp, String> {
        let req_bytes = req.write_to_bytes().unwrap_or_default();
        let resp_bytes = transport.call_proto_bytes(interface, method, &req_bytes)?;
        Resp::parse_from_bytes(&resp_bytes).map_err(|e| format!("(protobuf, parse_error, {})", e))
    }

    fn get_system_salt(&self) -> Vec<u8> {
        let Some(transport) = self.0 else {
            return Vec::new();
        };
        let req = GetSystemSaltRequest::new();
        match Self::call_proto_method::<_, GetSystemSaltReply>(
            transport,
            INTERFACE_MISC,
            "GetSystemSalt",
            &req,
        ) {
            Ok(reply) => reply.salt,
            Err(_) => Vec::new(),
        }
    }

    fn call_proto_named<Req: Message, Resp: Message>(
        &self,
        printer: &Printer,
        interface: &str,
        method: &str,
        display_name: &str,
        req: &Req,
    ) -> Option<Resp> {
        let Some(transport) = self.0 else {
            printer.print_human_output(&format!("{} call failed: (null).\n", display_name));
            return None;
        };
        match Self::call_proto_method(transport, interface, method, req) {
            Ok(reply) => Some(reply),
            Err(e) => {
                printer.print_human_output(&format!("{} call failed: {}.\n", display_name, e));
                None
            }
        }
    }

    fn call_proto<Req: Message, Resp: Message>(
        &self,
        printer: &Printer,
        interface: &str,
        method: &str,
        req: &Req,
    ) -> Option<Resp> {
        self.call_proto_named(printer, interface, method, method, req)
    }

    fn call_and_check_reply<Req, Resp>(
        &self,
        printer: &Printer,
        interface: &str,
        method: &str,
        req: &Req,
        error_msg: &str,
    ) -> Result<Resp, i32>
    where
        Req: Message,
        Resp: ReplyWithError + ProtoDebugPrint,
    {
        let Some(reply) = self.call_proto::<Req, Resp>(printer, interface, method, req) else {
            return Err(1);
        };
        printer.print_reply_protobuf(&reply);
        if let Some(code) = reply.error_value() {
            printer.print_human_output(error_msg);
            return Err(code);
        }
        Ok(reply)
    }

    fn call_and_check_reply_print_on_success<Req, Resp>(
        &self,
        printer: &Printer,
        interface: &str,
        method: &str,
        req: &Req,
        error_msg: &str,
    ) -> Result<Resp, i32>
    where
        Req: Message,
        Resp: ReplyWithError + ProtoDebugPrint,
    {
        let Some(reply) = self.call_proto::<Req, Resp>(printer, interface, method, req) else {
            return Err(1);
        };
        if let Some(code) = reply.error_value() {
            printer.print_human_output(error_msg);
            return Err(code);
        }
        printer.print_reply_protobuf(&reply);
        Ok(reply)
    }

    fn call_and_check_status_reply<Req, Resp>(
        &self,
        printer: &Printer,
        interface: &str,
        method: &str,
        req: &Req,
    ) -> Result<Resp, i32>
    where
        Req: Message,
        Resp: ReplyWithError + ProtoDebugPrint,
    {
        let Some(reply) = self.call_proto::<Req, Resp>(printer, interface, method, req) else {
            return Err(1);
        };
        printer.print_reply_protobuf(&reply);
        if let Some(code) = reply.error_value() {
            printer.print_human_output(&format!("{} call failed: status {}\n", method, code));
            return Err(code);
        }
        Ok(reply)
    }

    fn call_user_data_auth_simple<Req, Resp>(
        &self,
        printer: &Printer,
        method: &str,
        req: &Req,
        error_msg: &str,
        success_msg: Option<&str>,
    ) -> i32
    where
        Req: Message,
        Resp: ReplyWithError + ProtoDebugPrint,
    {
        match self.call_and_check_reply::<Req, Resp>(
            printer,
            INTERFACE_USER_DATA_AUTH,
            method,
            req,
            error_msg,
        ) {
            Ok(_) => {
                if let Some(msg) = success_msg {
                    printer.print_human_output(msg);
                }
                0
            }
            Err(code) => code,
        }
    }
}

pub fn get_system_salt_dbus(client: Option<&DbusClient>) -> Vec<u8> {
    TransportCall::from_client(client).get_system_salt()
}

pub fn call_dbus_proto_named<Req: Message, Resp: Message>(
    client: Option<&DbusClient>,
    printer: &Printer,
    interface: &str,
    method: &str,
    display_name: &str,
    req: &Req,
) -> Option<Resp> {
    TransportCall::from_client(client).call_proto_named(
        printer,
        interface,
        method,
        display_name,
        req,
    )
}

pub fn call_dbus_proto<Req: Message, Resp: Message>(
    client: Option<&DbusClient>,
    printer: &Printer,
    interface: &str,
    method: &str,
    req: &Req,
) -> Option<Resp> {
    TransportCall::from_client(client).call_proto(printer, interface, method, req)
}

pub fn call_and_check_reply<Req, Resp>(
    client: Option<&DbusClient>,
    printer: &Printer,
    interface: &str,
    method: &str,
    req: &Req,
    error_msg: &str,
) -> Result<Resp, i32>
where
    Req: Message,
    Resp: ReplyWithError + ProtoDebugPrint,
{
    TransportCall::from_client(client)
        .call_and_check_reply(printer, interface, method, req, error_msg)
}

pub fn call_and_check_reply_print_on_success<Req, Resp>(
    client: Option<&DbusClient>,
    printer: &Printer,
    interface: &str,
    method: &str,
    req: &Req,
    error_msg: &str,
) -> Result<Resp, i32>
where
    Req: Message,
    Resp: ReplyWithError + ProtoDebugPrint,
{
    TransportCall::from_client(client)
        .call_and_check_reply_print_on_success(printer, interface, method, req, error_msg)
}

pub fn call_and_check_status_reply<Req, Resp>(
    client: Option<&DbusClient>,
    printer: &Printer,
    interface: &str,
    method: &str,
    req: &Req,
) -> Result<Resp, i32>
where
    Req: Message,
    Resp: ReplyWithError + ProtoDebugPrint,
{
    TransportCall::from_client(client).call_and_check_status_reply(printer, interface, method, req)
}

pub fn call_user_data_auth_simple<Req, Resp>(
    client: Option<&DbusClient>,
    printer: &Printer,
    method: &str,
    req: &Req,
    error_msg: &str,
    success_msg: Option<&str>,
) -> i32
where
    Req: Message,
    Resp: ReplyWithError + ProtoDebugPrint,
{
    TransportCall::from_client(client).call_user_data_auth_simple::<Req, Resp>(
        printer,
        method,
        req,
        error_msg,
        success_msg,
    )
}

pub struct SignalWatcher<'a, M> {
    client: &'a DbusClient,
    token: dbus::channel::Token,
    signals: Arc<Mutex<Vec<M>>>,
}

impl<'a, M: Message> SignalWatcher<'a, M> {
    pub fn new(
        client: &'a DbusClient,
        interface: &'static str,
        signal_name: &'static str,
    ) -> Option<Self> {
        let signals: Arc<Mutex<Vec<M>>> = Arc::new(Mutex::new(Vec::new()));
        let signals_clone = signals.clone();
        let rule = MatchRule::new_signal(interface, signal_name);
        let token = client
            .connection()
            .add_match(rule, move |raw_bytes: (Vec<u8>,), _conn, _msg| {
                if let Ok(parsed) = M::parse_from_bytes(&raw_bytes.0) {
                    signals_clone.lock().unwrap().push(parsed);
                }
                true
            })
            .ok()?;
        Some(Self {
            client,
            token,
            signals,
        })
    }

    pub fn drain(&self) -> Vec<M> {
        self.signals.lock().unwrap().drain(..).collect()
    }

    pub fn wait_for<P>(&self, mut predicate: P) -> M
    where
        P: FnMut(&M) -> bool,
        M: Clone,
    {
        loop {
            if let Some(found) = self
                .signals
                .lock()
                .unwrap()
                .iter()
                .find(|m| predicate(m))
                .cloned()
            {
                return found;
            }
            self.step();
        }
    }

    pub fn step(&self) {
        let _ = self.client.connection().process(Duration::from_millis(100));
    }
}

impl<'a> SignalWatcher<'a, AuthFactorStatusUpdate> {
    pub fn connect_status_update(
        printer: &Printer,
        client: Option<&'a DbusClient>,
    ) -> Option<Self> {
        let Some(client_ref) = client else {
            printer.print_human_output("Failed to connect to AuthFactorStatusUpdate Signal.\n");
            return None;
        };
        let Some(watcher) = Self::new(
            client_ref,
            INTERFACE_USER_DATA_AUTH,
            "AuthFactorStatusUpdate",
        ) else {
            printer.print_human_output("Failed to connect to AuthFactorStatusUpdate Signal.\n");
            return None;
        };
        Some(watcher)
    }

    pub fn wait_and_print(&self, printer: &Printer, broadcast_id: &[u8]) {
        let found = self.wait_for(|u| u.broadcast_id == broadcast_id);
        printer.print_reply_protobuf(&found);
    }
}

impl<M> Drop for SignalWatcher<'_, M> {
    fn drop(&mut self) {
        let _ = self.client.connection().remove_match(self.token);
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::printer::tests::make_test_printer;
    use crate::printer::OutputFormat;

    struct FakeTransport {
        result: Result<Vec<u8>, String>,
    }

    impl FakeTransport {
        fn ok_proto<M: Message>(msg: &M) -> Self {
            Self {
                result: Ok(msg.write_to_bytes().unwrap()),
            }
        }

        fn ok_bytes(bytes: Vec<u8>) -> Self {
            Self { result: Ok(bytes) }
        }

        fn err(msg: &str) -> Self {
            Self {
                result: Err(msg.to_string()),
            }
        }
    }

    impl ProtoTransport for FakeTransport {
        fn call_proto_bytes(
            &self,
            _interface: &str,
            _method: &str,
            _req_bytes: &[u8],
        ) -> Result<Vec<u8>, String> {
            self.result.clone()
        }
    }

    #[test]
    fn test_dbus_error_to_brillo_string() {
        let named = dbus::Error::new_custom("org.freedesktop.DBus.Error.NoReply", "timed out");
        assert_eq!(
            dbus_error_to_brillo_string(INTERFACE_USER_DATA_AUTH, "Remove", &named),
            concat!(
                "(dbus, org.freedesktop.DBus.Error.NoReply, ",
                "Error calling D-Bus method: ",
                "org.chromium.UserDataAuthInterface.Remove: timed out)",
            )
        );

        let unnamed = dbus::Error::new_failed("generic failure");
        assert!(
            dbus_error_to_brillo_string(INTERFACE_MISC, "GetSystemSalt", &unnamed)
                .contains("org.freedesktop.DBus.Error.Failed")
        );
    }

    #[test]
    fn test_call_proto_null_transport_and_errors() {
        let req = RemoveRequest::new();

        let (printer, out, _) = make_test_printer(OutputFormat::Default);
        let res = TransportCall(None).call_proto_named::<_, RemoveReply>(
            &printer,
            INTERFACE_USER_DATA_AUTH,
            "Remove",
            "CustomName",
            &req,
        );
        assert!(res.is_none());
        assert_eq!(
            String::from_utf8(out.into_vec()).unwrap(),
            "CustomName call failed: (null).\n"
        );

        let (printer, out, _) = make_test_printer(OutputFormat::Default);
        let transport = FakeTransport::err("(dbus, err, boom)");
        let res = TransportCall(Some(&transport)).call_proto::<_, RemoveReply>(
            &printer,
            INTERFACE_USER_DATA_AUTH,
            "Remove",
            &req,
        );
        assert!(res.is_none());
        assert_eq!(
            String::from_utf8(out.into_vec()).unwrap(),
            "Remove call failed: (dbus, err, boom).\n"
        );

        let (printer, out, _) = make_test_printer(OutputFormat::Default);
        let bad_proto = FakeTransport::ok_bytes(vec![0xff, 0xff, 0xff]);
        let res = TransportCall(Some(&bad_proto)).call_proto::<_, RemoveReply>(
            &printer,
            INTERFACE_USER_DATA_AUTH,
            "Remove",
            &req,
        );
        assert!(res.is_none());
        assert!(String::from_utf8(out.into_vec())
            .unwrap()
            .starts_with("Remove call failed: (protobuf, parse_error, "));
    }

    #[test]
    fn test_call_and_check_reply_success_error_and_binary_output() {
        let req = RemoveRequest::new();

        let mut ok_reply = RemoveReply::new();
        ok_reply.error = EnumOrUnknown::new(CryptohomeErrorCode::CRYPTOHOME_ERROR_NOT_SET);
        let transport = FakeTransport::ok_proto(&ok_reply);
        let (printer, out, _) = make_test_printer(OutputFormat::Default);
        let res = TransportCall(Some(&transport)).call_and_check_reply::<_, RemoveReply>(
            &printer,
            INTERFACE_USER_DATA_AUTH,
            "Remove",
            &req,
            "Remove failed.\n",
        );
        assert!(res.is_ok());
        assert_eq!(
            String::from_utf8(out.into_vec()).unwrap(),
            format!("{}\n", ok_reply.get_proto_debug_string())
        );

        let mut err_reply = RemoveReply::new();
        err_reply.error =
            EnumOrUnknown::new(CryptohomeErrorCode::CRYPTOHOME_ERROR_AUTHORIZATION_KEY_FAILED);
        let err_code = CryptohomeErrorCode::CRYPTOHOME_ERROR_AUTHORIZATION_KEY_FAILED as i32;
        let transport = FakeTransport::ok_proto(&err_reply);
        let (printer, out, _) = make_test_printer(OutputFormat::Default);
        let res = TransportCall(Some(&transport)).call_and_check_reply::<_, RemoveReply>(
            &printer,
            INTERFACE_USER_DATA_AUTH,
            "Remove",
            &req,
            "Remove failed.\n",
        );
        assert_eq!(res, Err(err_code));
        assert_eq!(
            String::from_utf8(out.into_vec()).unwrap(),
            format!("{}\nRemove failed.\n", err_reply.get_proto_debug_string())
        );

        let (printer, out, _) = make_test_printer(OutputFormat::BinaryProtobuf);
        let res = TransportCall(Some(&transport)).call_and_check_reply::<_, RemoveReply>(
            &printer,
            INTERFACE_USER_DATA_AUTH,
            "Remove",
            &req,
            "Remove failed.\n",
        );
        assert_eq!(res, Err(err_code));
        assert_eq!(out.into_vec(), err_reply.write_to_bytes().unwrap());
    }

    #[test]
    fn test_call_and_check_reply_print_on_success() {
        let req = GetVaultPropertiesRequest::new();

        let mut err_reply = GetVaultPropertiesReply::new();
        err_reply.error =
            EnumOrUnknown::new(CryptohomeErrorCode::CRYPTOHOME_ERROR_ACCOUNT_NOT_FOUND);
        let transport = FakeTransport::ok_proto(&err_reply);
        let (printer, out, _) = make_test_printer(OutputFormat::Default);
        let res = TransportCall(Some(&transport))
            .call_and_check_reply_print_on_success::<_, GetVaultPropertiesReply>(
                &printer,
                INTERFACE_USER_DATA_AUTH,
                "GetVaultProperties",
                &req,
                "Failed.\n",
            );
        assert_eq!(
            res,
            Err(CryptohomeErrorCode::CRYPTOHOME_ERROR_ACCOUNT_NOT_FOUND as i32)
        );
        assert_eq!(String::from_utf8(out.into_vec()).unwrap(), "Failed.\n");

        let ok_reply = GetVaultPropertiesReply::new();
        let transport = FakeTransport::ok_proto(&ok_reply);
        let (printer, out, _) = make_test_printer(OutputFormat::Default);
        let res = TransportCall(Some(&transport))
            .call_and_check_reply_print_on_success::<_, GetVaultPropertiesReply>(
                &printer,
                INTERFACE_USER_DATA_AUTH,
                "GetVaultProperties",
                &req,
                "Failed.\n",
            );
        assert!(res.is_ok());
        assert_eq!(
            String::from_utf8(out.into_vec()).unwrap(),
            format!("{}\n", ok_reply.get_proto_debug_string())
        );
    }

    #[test]
    fn test_call_and_check_status_reply_and_simple_helper() {
        let req = GetRsuDeviceIdRequest::new();
        let mut err_reply = GetRsuDeviceIdReply::new();
        err_reply.error = EnumOrUnknown::new(CryptohomeErrorCode::CRYPTOHOME_ERROR_TPM_COMM_ERROR);
        let err_code = CryptohomeErrorCode::CRYPTOHOME_ERROR_TPM_COMM_ERROR as i32;
        let transport = FakeTransport::ok_proto(&err_reply);

        let (printer, out, _) = make_test_printer(OutputFormat::Default);
        let res = TransportCall(Some(&transport))
            .call_and_check_status_reply::<_, GetRsuDeviceIdReply>(
                &printer,
                INTERFACE_MISC,
                "GetRsuDeviceId",
                &req,
            );
        assert_eq!(res, Err(err_code));
        assert_eq!(
            String::from_utf8(out.into_vec()).unwrap(),
            format!(
                "{}\nGetRsuDeviceId call failed: status {}\n",
                err_reply.get_proto_debug_string(),
                err_code
            )
        );

        let ok_reply = UnmountReply::new();
        let transport = FakeTransport::ok_proto(&ok_reply);
        let (printer, out, _) = make_test_printer(OutputFormat::Default);
        let code = TransportCall(Some(&transport)).call_user_data_auth_simple::<_, UnmountReply>(
            &printer,
            "Unmount",
            &UnmountRequest::new(),
            "Unmount failed.\n",
            Some("Unmount succeeded.\n"),
        );
        assert_eq!(code, 0);
        assert_eq!(
            String::from_utf8(out.into_vec()).unwrap(),
            format!(
                "{}\nUnmount succeeded.\n",
                ok_reply.get_proto_debug_string()
            )
        );
    }

    #[test]
    fn test_get_system_salt_dbus_transport() {
        assert!(TransportCall(None).get_system_salt().is_empty());

        let err_transport = FakeTransport::err("dbus error");
        assert!(TransportCall(Some(&err_transport))
            .get_system_salt()
            .is_empty());

        let mut reply = GetSystemSaltReply::new();
        reply.salt = vec![0xde, 0xad, 0xbe, 0xef];
        let ok_transport = FakeTransport::ok_proto(&reply);
        assert_eq!(
            TransportCall(Some(&ok_transport)).get_system_salt(),
            vec![0xde, 0xad, 0xbe, 0xef]
        );
    }
}
