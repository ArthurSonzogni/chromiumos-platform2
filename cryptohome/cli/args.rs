// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

use std::collections::HashMap;
use std::env;
use std::io::{self, BufRead};
use std::os::fd::{AsFd, BorrowedFd};

use nix::sys::termios::{tcgetattr, tcsetattr, LocalFlags, SetArg, Termios};
use protobuf::{Enum, EnumOrUnknown, MessageField};
use system_api::auth_factor::*;
use system_api::recoverable_key_store::*;
use system_api::rpc::*;
use system_api::UserDataAuth::*;

use crate::crypto::{hex_string_to_bytes, password_to_passkey};
use crate::dbus_client::{get_system_salt_dbus, DbusClient};
use crate::printer::Printer;

// Switch names matching cryptohome/cryptohome.cc
pub const SWITCH_SYSLOG: &str = "syslog";
pub const SWITCH_OUTPUT_FORMAT: &str = "output-format";
pub const SWITCH_ACTION: &str = "action";
pub const SWITCH_USER: &str = "user";
pub const SWITCH_PASSWORD: &str = "password";
pub const SWITCH_KEY_LABEL: &str = "key_label";
pub const SWITCH_KEY_LABELS: &str = "key_labels";
pub const SWITCH_NEW_KEY_LABEL: &str = "new_key_label";
pub const SWITCH_FORCE: &str = "force";
pub const SWITCH_FILE: &str = "file";
pub const SWITCH_INPUT: &str = "input";
pub const SWITCH_OUTPUT: &str = "output";
pub const SWITCH_ENSURE_EPHEMERAL: &str = "ensure_ephemeral";
pub const SWITCH_ECRYPTFS: &str = "ecryptfs";
pub const SWITCH_MINIMAL_MIGRATION: &str = "minimal_migration";
pub const SWITCH_PUBLIC_MOUNT: &str = "public_mount";
pub const SWITCH_USE_DBUS: &str = "use_dbus";
pub const SWITCH_AUTH_SESSION_ID: &str = "auth_session_id";
pub const SWITCH_BROADCAST_ID: &str = "broadcast_id";
pub const SWITCH_CHALLENGE_ALGORITHM: &str = "challenge_alg";
pub const SWITCH_CHALLENGE_SPKI: &str = "challenge_spki";
pub const SWITCH_KEY_DELEGATE_NAME: &str = "key_delegate_name";
pub const SWITCH_EXTENSION_DURATION: &str = "extension_duration";
pub const SWITCH_PIN: &str = "pin";
pub const SWITCH_RECOVERY_MEDIATOR_PUB_KEY: &str = "recovery_mediator_pub_key";
pub const SWITCH_RECOVERY_USER_ID: &str = "recovery_user_gaia_id";
pub const SWITCH_RECOVERY_DEVICE_ID: &str = "recovery_device_user_id";
pub const SWITCH_ENSURE_FRESH_RECOVERY_ID: &str = "ensure_fresh_recovery_id";
pub const SWITCH_RECOVERY_EPOCH_RESPONSE: &str = "recovery_epoch_response";
pub const SWITCH_RECOVERY_RESPONSE: &str = "recovery_response";
pub const SWITCH_RECOVERY_LEDGER_NAME: &str = "recovery_ledger_name";
pub const SWITCH_RECOVERY_LEDGER_PUBLIC_KEY_HASH: &str = "recovery_ledger_pub_key_hash";
pub const SWITCH_RECOVERY_LEDGER_PUBLIC_KEY: &str = "recovery_ledger_pub_key";
pub const SWITCH_AUTH_INTENT: &str = "auth_intent";
pub const SWITCH_APPLICATION_NAME: &str = "application_name";
pub const SWITCH_FINGERPRINT: &str = "fingerprint";
pub const SWITCH_PREPARE_PURPOSE_ADD: &str = "add";
pub const SWITCH_PREPARE_PURPOSE_AUTH: &str = "auth";
pub const SWITCH_USE_TIME_LOCKOUT: &str = "timed_lockout";
pub const SWITCH_HASH_SALT: &str = "hash_salt";
pub const SWITCH_HASH_ALGORITHM: &str = "hash_algorithm";
pub const SWITCH_GENERATE_KEY_STORE: &str = "generate_key_store";

/// CommandLine parser matching `base::CommandLine` behavior on POSIX.
#[derive(Clone, Debug, Default)]
pub struct CommandLine {
    switches: HashMap<String, String>,
    #[allow(dead_code)]
    args: Vec<String>,
}

impl CommandLine {
    pub fn from_env() -> Self {
        Self::parse(env::args().skip(1))
    }

    pub fn parse<I, S>(iter: I) -> Self
    where
        I: IntoIterator<Item = S>,
        S: AsRef<str>,
    {
        let mut switches = HashMap::new();
        let mut args = Vec::new();
        let mut parse_switches = true;

        for raw in iter {
            let s = raw.as_ref();
            if parse_switches && s == "--" {
                parse_switches = false;
                continue;
            }
            if parse_switches && s.starts_with('-') {
                let trimmed = if let Some(rest) = s.strip_prefix("--") {
                    rest
                } else if let Some(rest) = s.strip_prefix('-') {
                    rest
                } else {
                    s
                };
                if let Some((k, v)) = trimmed.split_once('=') {
                    switches.insert(k.to_ascii_lowercase(), v.to_string());
                } else {
                    switches.insert(trimmed.to_ascii_lowercase(), String::new());
                }
            } else {
                args.push(s.to_string());
            }
        }

        Self { switches, args }
    }

    pub fn has_switch(&self, name: &str) -> bool {
        self.switches.contains_key(name)
    }

    pub fn get_switch_value_ascii(&self, name: &str) -> &str {
        self.switches.get(name).map(|s| s.as_str()).unwrap_or("")
    }
}

pub fn is_mixing_old_and_new_file_switches(cl: &CommandLine) -> bool {
    cl.has_switch(SWITCH_FILE) && (cl.has_switch(SWITCH_INPUT) || cl.has_switch(SWITCH_OUTPUT))
}

pub fn get_account_id<'a>(printer: &Printer, cl: &'a CommandLine) -> Option<&'a str> {
    let user_out = cl.get_switch_value_ascii(SWITCH_USER);
    if user_out.is_empty() {
        printer.print_human_output("No user specified (--user=<account_id>)\n");
        return None;
    }
    Some(user_out)
}

pub fn get_auth_session_id<'a>(printer: &Printer, cl: &'a CommandLine) -> Option<&'a str> {
    let session_id = cl.get_switch_value_ascii(SWITCH_AUTH_SESSION_ID);
    if session_id.is_empty() {
        printer.print_human_output(
            "No auth_session_id specified (--auth_session_id=<auth_session_id>)\n",
        );
        return None;
    }
    Some(session_id)
}

pub fn get_broadcast_id<'a>(printer: &Printer, cl: &'a CommandLine) -> Option<&'a str> {
    let broadcast_id = cl.get_switch_value_ascii(SWITCH_BROADCAST_ID);
    if broadcast_id.is_empty() {
        printer.print_human_output("No broadcast_id specified (--broadcast_id=<broadcast_id>)\n");
        return None;
    }
    Some(broadcast_id)
}

pub fn require_switch<'a>(
    printer: &Printer,
    cl: &'a CommandLine,
    switch_name: &str,
) -> Option<&'a str> {
    if !cl.has_switch(switch_name) {
        printer.print_human_output(&format!("No {} switch specified\n", switch_name));
        return None;
    }
    Some(cl.get_switch_value_ascii(switch_name))
}

struct TermiosEchoGuard<'a> {
    fd: BorrowedFd<'a>,
    original_attr: Termios,
}

impl<'a> TermiosEchoGuard<'a> {
    fn disable_echo<F: AsFd>(fd: &'a F) -> Option<Self> {
        let fd = fd.as_fd();
        let original_attr = tcgetattr(fd).ok()?;
        let mut new_attr = original_attr.clone();
        new_attr.local_flags.remove(LocalFlags::ECHO);
        tcsetattr(fd, SetArg::TCSANOW, &new_attr).ok()?;
        Some(Self { fd, original_attr })
    }
}

impl Drop for TermiosEchoGuard<'_> {
    fn drop(&mut self) {
        let _ = tcsetattr(self.fd, SetArg::TCSANOW, &self.original_attr);
    }
}

pub fn get_secret(
    printer: &Printer,
    client: Option<&DbusClient>,
    cl: &CommandLine,
    cl_switch: &str,
    prompt: &str,
) -> Vec<u8> {
    let mut secret = cl.get_switch_value_ascii(cl_switch).to_string();
    if secret.is_empty() {
        let stdin = io::stdin();
        let _echo_guard = TermiosEchoGuard::disable_echo(&stdin);
        printer.print_human_output(&format!("{}: ", prompt));
        printer.flush();

        let mut line = String::new();
        if stdin.lock().read_line(&mut line).is_ok() {
            secret = line;
        }
        printer.print_human_output("\n");
    }

    let trimmed_secret = secret.trim_matches(|c| c == '\r' || c == '\n');
    let salt = get_system_salt_dbus(client);
    password_to_passkey(trimmed_secret, &salt).into_bytes()
}

pub fn confirm_remove(printer: &Printer, user: &str) -> bool {
    printer.print_human_output("!!! Are you sure you want to remove the user's cryptohome?\n");
    printer.print_human_output("!!!\n");
    printer.print_human_output("!!! Re-enter the username at the prompt to remove the\n");
    printer.print_human_output("!!! cryptohome for the user.\n");
    printer.print_human_output(&format!("Enter the username <{}>: ", user));
    printer.flush();

    let mut buffer = String::new();
    let stdin = io::stdin();
    match stdin.lock().read_line(&mut buffer) {
        Ok(0) | Err(_) => {
            printer.print_human_output("Error while reading username.\n");
            return false;
        }
        Ok(_) => {}
    }
    let verification = buffer.trim_ascii();
    if user != verification {
        printer.print_human_output("Usernames do not match.\n");
        return false;
    }
    true
}

pub fn build_account_id(printer: &Printer, cl: &CommandLine) -> Option<AccountIdentifier> {
    let Some(account_id) = get_account_id(printer, cl) else {
        printer.print_human_output("No account_id specified.\n");
        return None;
    };
    let mut id = AccountIdentifier::new();
    id.set_account_id(account_id.to_string());
    Some(id)
}

pub fn build_start_auth_session_request(
    printer: &Printer,
    cl: &CommandLine,
) -> Option<StartAuthSessionRequest> {
    let mut req = StartAuthSessionRequest::new();
    req.account_id = MessageField::some(build_account_id(printer, cl)?);
    if cl.has_switch(SWITCH_ENSURE_EPHEMERAL) {
        req.is_ephemeral_user = true;
    }
    req.intent = EnumOrUnknown::new(AuthIntent::AUTH_INTENT_DECRYPT);
    if cl.has_switch(SWITCH_AUTH_INTENT) {
        let intent_string = cl.get_switch_value_ascii(SWITCH_AUTH_INTENT);
        let Some(intent) = AuthIntent::from_str(intent_string) else {
            printer.print_human_output(&format!("Invalid auth intent \"{}\".\n", intent_string));
            return None;
        };
        req.intent = EnumOrUnknown::new(intent);
    }
    Some(req)
}

fn has_knowledge_factor_hash_info(cl: &CommandLine) -> bool {
    cl.has_switch(SWITCH_HASH_SALT)
        || cl.has_switch(SWITCH_HASH_ALGORITHM)
        || cl.has_switch(SWITCH_GENERATE_KEY_STORE)
}

fn build_knowledge_factor_hash_info(
    printer: &Printer,
    cl: &CommandLine,
) -> Option<KnowledgeFactorHashInfo> {
    if !(cl.has_switch(SWITCH_HASH_SALT) && cl.has_switch(SWITCH_HASH_ALGORITHM)) {
        printer.print_human_output(
            "One or more of the switches for knowledge factor hash info is missing.\n",
        );
        return None;
    }
    let salt_hex = cl.get_switch_value_ascii(SWITCH_HASH_SALT);
    let Some(salt) = hex_string_to_bytes(salt_hex) else {
        printer.print_human_output("Couldn't convert salt_hex to string\n");
        return None;
    };
    let algo_str = cl.get_switch_value_ascii(SWITCH_HASH_ALGORITHM);
    let Some(algorithm) = KnowledgeFactorHashAlgorithm::from_str(algo_str) else {
        printer.print_human_output(&format!(
            "Invalid knowledge factor hash algorithm \"{}\".\n",
            algo_str
        ));
        return None;
    };
    let mut info = KnowledgeFactorHashInfo::new();
    info.algorithm = EnumOrUnknown::new(algorithm);
    info.salt = salt;
    info.should_generate_key_store = cl.has_switch(SWITCH_GENERATE_KEY_STORE);
    Some(info)
}

fn build_optional_hash_info(
    printer: &Printer,
    cl: &CommandLine,
) -> Result<Option<KnowledgeFactorHashInfo>, ()> {
    if !has_knowledge_factor_hash_info(cl) {
        return Ok(None);
    }
    let Some(hash_info) = build_knowledge_factor_hash_info(printer, cl) else {
        printer.print_human_output("Failed to build knowledge factor hash info proto.\n");
        return Err(());
    };
    Ok(Some(hash_info))
}

pub fn build_auth_factor(
    printer: &Printer,
    cl: &CommandLine,
    label_switch: &str,
) -> Option<AuthFactor> {
    let label = cl.get_switch_value_ascii(label_switch);
    if label.is_empty() {
        printer.print_human_output("No auth factor label specified\n");
        return None;
    }
    let mut auth_factor = AuthFactor::new();
    auth_factor.label = label.to_string();
    if cl.has_switch(SWITCH_PASSWORD) {
        auth_factor.type_ = EnumOrUnknown::new(AuthFactorType::AUTH_FACTOR_TYPE_PASSWORD);
        let meta = auth_factor.mut_password_metadata();
        if let Some(hash_info) = build_optional_hash_info(printer, cl).ok()? {
            meta.hash_info = MessageField::some(hash_info);
        }
    } else if cl.has_switch(SWITCH_PIN) {
        auth_factor.type_ = EnumOrUnknown::new(AuthFactorType::AUTH_FACTOR_TYPE_PIN);
        let meta = auth_factor.mut_pin_metadata();
        if let Some(hash_info) = build_optional_hash_info(printer, cl).ok()? {
            meta.hash_info = MessageField::some(hash_info);
        }
        auth_factor
            .common_metadata
            .mut_or_insert_default()
            .lockout_policy = EnumOrUnknown::new(if cl.has_switch(SWITCH_USE_TIME_LOCKOUT) {
            LockoutPolicy::LOCKOUT_POLICY_TIME_LIMITED
        } else {
            LockoutPolicy::LOCKOUT_POLICY_ATTEMPT_LIMITED
        });
    } else if cl.has_switch(SWITCH_RECOVERY_MEDIATOR_PUB_KEY) {
        auth_factor.type_ =
            EnumOrUnknown::new(AuthFactorType::AUTH_FACTOR_TYPE_CRYPTOHOME_RECOVERY);
        let mediator_pub_key_hex = cl.get_switch_value_ascii(SWITCH_RECOVERY_MEDIATOR_PUB_KEY);
        let Some(mediator_pub_key) = hex_string_to_bytes(mediator_pub_key_hex) else {
            printer.print_human_output("Couldn't convert mediator_pub_key_hex to string.\n");
            return None;
        };
        auth_factor
            .mut_cryptohome_recovery_metadata()
            .mediator_pub_key = mediator_pub_key;
    } else if cl.has_switch(SWITCH_PUBLIC_MOUNT) {
        auth_factor.type_ = EnumOrUnknown::new(AuthFactorType::AUTH_FACTOR_TYPE_KIOSK);
        let _ = auth_factor.mut_kiosk_metadata();
    } else if cl.has_switch(SWITCH_CHALLENGE_SPKI) {
        auth_factor.type_ = EnumOrUnknown::new(AuthFactorType::AUTH_FACTOR_TYPE_SMART_CARD);
        let spki_hex = cl.get_switch_value_ascii(SWITCH_CHALLENGE_SPKI);
        let Some(challenge_spki) = hex_string_to_bytes(spki_hex) else {
            printer.print_human_output("Challenge SPKI Public Key DER is not hex encoded.\n");
            return None;
        };
        auth_factor.mut_smart_card_metadata().public_key_spki_der = challenge_spki;
    } else if cl.has_switch(SWITCH_FINGERPRINT) {
        auth_factor.type_ = EnumOrUnknown::new(AuthFactorType::AUTH_FACTOR_TYPE_FINGERPRINT);
        let _ = auth_factor.mut_fingerprint_metadata();
    } else {
        printer.print_human_output("No auth factor specified\n");
        return None;
    }
    Some(auth_factor)
}

pub fn build_auth_input(
    printer: &Printer,
    cl: &CommandLine,
    client: Option<&DbusClient>,
) -> Option<AuthInput> {
    let mut auth_input = AuthInput::new();
    if cl.has_switch(SWITCH_PASSWORD) {
        let password = get_secret(printer, client, cl, SWITCH_PASSWORD, "Enter the password");
        auth_input.mut_password_input().secret = password;
    } else if cl.has_switch(SWITCH_PIN) {
        let pin = get_secret(printer, client, cl, SWITCH_PIN, "Enter the pin");
        auth_input.mut_pin_input().secret = pin;
    } else if cl.has_switch(SWITCH_RECOVERY_MEDIATOR_PUB_KEY) {
        let mediator_pub_key_hex = cl.get_switch_value_ascii(SWITCH_RECOVERY_MEDIATOR_PUB_KEY);
        let Some(mediator_pub_key) = hex_string_to_bytes(mediator_pub_key_hex) else {
            printer.print_human_output("Couldn't convert mediator_pub_key_hex to string\n");
            return None;
        };
        let rec = auth_input.mut_cryptohome_recovery_input();
        rec.mediator_pub_key = mediator_pub_key;
        if cl.has_switch(SWITCH_RECOVERY_USER_ID) {
            rec.user_gaia_id = cl
                .get_switch_value_ascii(SWITCH_RECOVERY_USER_ID)
                .to_string();
        }
        if cl.has_switch(SWITCH_RECOVERY_DEVICE_ID) {
            rec.device_user_id = cl
                .get_switch_value_ascii(SWITCH_RECOVERY_DEVICE_ID)
                .to_string();
        }
        rec.ensure_fresh_recovery_id = Some(cl.has_switch(SWITCH_ENSURE_FRESH_RECOVERY_ID));
    } else if cl.has_switch(SWITCH_RECOVERY_RESPONSE) {
        let recovery_response_hex = cl.get_switch_value_ascii(SWITCH_RECOVERY_RESPONSE);
        let Some(recovery_response) = hex_string_to_bytes(recovery_response_hex) else {
            printer.print_human_output("Couldn't convert recovery_response_hex to string\n");
            return None;
        };
        let epoch_response_hex = require_switch(printer, cl, SWITCH_RECOVERY_EPOCH_RESPONSE)?;
        let Some(epoch_response) = hex_string_to_bytes(epoch_response_hex) else {
            printer.print_human_output("Couldn't convert epoch_response_hex to string\n");
            return None;
        };
        let ledger_name = require_switch(printer, cl, SWITCH_RECOVERY_LEDGER_NAME)?;
        let hash_str = require_switch(printer, cl, SWITCH_RECOVERY_LEDGER_PUBLIC_KEY_HASH)?;
        let pub_key = require_switch(printer, cl, SWITCH_RECOVERY_LEDGER_PUBLIC_KEY)?;
        let Ok(pub_key_hash) = hash_str.parse::<u32>() else {
            printer.print_human_output("ledger_pub_key_hash value cannot be converted to int.\n");
            return None;
        };
        let rec = auth_input.mut_cryptohome_recovery_input();
        rec.recovery_response = recovery_response;
        rec.epoch_response = epoch_response;
        let ledger_info = rec.ledger_info.mut_or_insert_default();
        ledger_info.name = ledger_name.to_string();
        ledger_info.key_hash = pub_key_hash;
        ledger_info.public_key = pub_key.as_bytes().to_vec();
    } else if cl.has_switch(SWITCH_PUBLIC_MOUNT) {
        let _ = auth_input.mut_kiosk_input();
    } else if cl.has_switch(SWITCH_CHALLENGE_ALGORITHM) || cl.has_switch(SWITCH_KEY_DELEGATE_NAME) {
        if !(cl.has_switch(SWITCH_CHALLENGE_ALGORITHM) && cl.has_switch(SWITCH_KEY_DELEGATE_NAME)) {
            printer.print_human_output(
                "One or more of the switches for challenge response auth is missing.\n",
            );
            return None;
        }
        let alg_raw = cl.get_switch_value_ascii(SWITCH_CHALLENGE_ALGORITHM);
        for algo_string in alg_raw
            .split(',')
            .map(|s| s.trim_ascii())
            .filter(|s| !s.is_empty())
        {
            let Some(challenge_alg) = SmartCardSignatureAlgorithm::from_str(algo_string) else {
                printer.print_human_output(&format!(
                    "Invalid challenge response algorithm \"{}\".\n",
                    algo_string
                ));
                return None;
            };
            auth_input
                .mut_smart_card_input()
                .signature_algorithms
                .push(EnumOrUnknown::new(challenge_alg));
        }
        auth_input
            .mut_smart_card_input()
            .key_delegate_dbus_service_name = cl
            .get_switch_value_ascii(SWITCH_KEY_DELEGATE_NAME)
            .to_string();
    } else if cl.has_switch(SWITCH_FINGERPRINT) {
        let _ = auth_input.mut_fingerprint_input();
    } else {
        printer.print_human_output("No auth input specified\n");
        return None;
    }
    Some(auth_input)
}

pub fn get_auth_factor_type(printer: &Printer, cl: &CommandLine) -> Option<AuthFactorType> {
    if cl.has_switch(SWITCH_PASSWORD) {
        return Some(AuthFactorType::AUTH_FACTOR_TYPE_PASSWORD);
    } else if cl.has_switch(SWITCH_PIN) {
        return Some(AuthFactorType::AUTH_FACTOR_TYPE_PIN);
    } else if cl.has_switch(SWITCH_RECOVERY_MEDIATOR_PUB_KEY) {
        return Some(AuthFactorType::AUTH_FACTOR_TYPE_CRYPTOHOME_RECOVERY);
    } else if cl.has_switch(SWITCH_PUBLIC_MOUNT) {
        return Some(AuthFactorType::AUTH_FACTOR_TYPE_KIOSK);
    } else if cl.has_switch(SWITCH_CHALLENGE_SPKI) {
        return Some(AuthFactorType::AUTH_FACTOR_TYPE_SMART_CARD);
    } else if cl.has_switch(SWITCH_FINGERPRINT) {
        return Some(AuthFactorType::AUTH_FACTOR_TYPE_FINGERPRINT);
    }
    printer.print_human_output("No auth factor type specified\n");
    None
}

pub fn get_prepare_purpose(
    printer: &Printer,
    cl: &CommandLine,
) -> Option<AuthFactorPreparePurpose> {
    if cl.has_switch(SWITCH_PREPARE_PURPOSE_ADD) {
        return Some(AuthFactorPreparePurpose::PURPOSE_ADD_AUTH_FACTOR);
    } else if cl.has_switch(SWITCH_PREPARE_PURPOSE_AUTH) {
        return Some(AuthFactorPreparePurpose::PURPOSE_AUTHENTICATE_AUTH_FACTOR);
    }
    printer.print_human_output("No auth factor prepare purpose specified\n");
    None
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::printer::tests::make_test_printer;
    use crate::printer::OutputFormat;

    #[test]
    fn test_command_line_parsing() {
        let cl = CommandLine::parse([
            "--action=obfuscate_user",
            "--User=test@example.com",
            "-force",
            "--",
            "--ignored_switch=1",
        ]);
        assert!(cl.has_switch("action"));
        assert_eq!(cl.get_switch_value_ascii("action"), "obfuscate_user");
        assert!(cl.has_switch("user"));
        assert_eq!(cl.get_switch_value_ascii("user"), "test@example.com");
        assert!(cl.has_switch("force"));
        assert_eq!(cl.get_switch_value_ascii("force"), "");
        assert!(!cl.has_switch("ignored_switch"));
    }

    #[test]
    fn test_build_auth_factor_and_input() {
        let (printer, _, _) = make_test_printer(OutputFormat::Default);
        let cl = CommandLine::parse([
            "--auth_factor_type=pin",
            "--key_label=my-pin",
            "--pin=123456",
            "--no_Passkey",
        ]);
        let af_type = get_auth_factor_type(&printer, &cl);
        assert_eq!(af_type, Some(AuthFactorType::AUTH_FACTOR_TYPE_PIN));

        let af = build_auth_factor(&printer, &cl, SWITCH_KEY_LABEL).expect("valid AuthFactor");
        assert_eq!(af.label, "my-pin");
        assert!(af.has_pin_metadata());

        let input = build_auth_input(&printer, &cl, None).expect("valid AuthInput");
        assert!(input.has_pin_input());
        assert_eq!(
            input.pin_input().secret,
            password_to_passkey("123456", &[]).as_bytes()
        );
    }

    #[test]
    fn test_termios_echo_guard_non_tty() {
        let dev_null = std::fs::File::open("/dev/null").expect("open /dev/null");
        assert!(TermiosEchoGuard::disable_echo(&dev_null).is_none());
    }

    #[test]
    fn test_build_start_auth_session_request() {
        let (printer, _, _) = make_test_printer(OutputFormat::Default);
        let cl = CommandLine::parse(["--user=alice@example.com"]);
        let req = build_start_auth_session_request(&printer, &cl).expect("valid request");
        assert_eq!(
            req.account_id.get_or_default().account_id(),
            "alice@example.com"
        );
        assert!(!req.is_ephemeral_user);
        assert_eq!(
            req.intent,
            EnumOrUnknown::new(AuthIntent::AUTH_INTENT_DECRYPT)
        );

        let cl_eph = CommandLine::parse([
            "--user=alice@example.com",
            "--ensure_ephemeral",
            "--auth_intent=AUTH_INTENT_VERIFY_ONLY",
        ]);
        let req_eph = build_start_auth_session_request(&printer, &cl_eph).expect("valid request");
        assert!(req_eph.is_ephemeral_user);
        assert_eq!(
            req_eph.intent,
            EnumOrUnknown::new(AuthIntent::AUTH_INTENT_VERIFY_ONLY)
        );

        let (printer, out, _) = make_test_printer(OutputFormat::Default);
        let cl_bad = CommandLine::parse(["--user=alice@example.com", "--auth_intent=NO_SUCH"]);
        assert!(build_start_auth_session_request(&printer, &cl_bad).is_none());
        assert_eq!(
            String::from_utf8(out.into_vec()).unwrap(),
            "Invalid auth intent \"NO_SUCH\".\n"
        );

        let (printer, _, _) = make_test_printer(OutputFormat::Default);
        assert!(
            build_start_auth_session_request(&printer, &CommandLine::parse(["--force"])).is_none()
        );
    }

    #[test]
    fn test_build_auth_factor_password_pin_lockout_and_hash_info() {
        let (printer, _, _) = make_test_printer(OutputFormat::Default);
        let cl_pw = CommandLine::parse([
            "--key_label=gaia",
            "--password=secret",
            "--hash_salt=0a1b",
            "--hash_algorithm=HASH_TYPE_PBKDF2_AES256_1234",
            "--generate_key_store",
        ]);
        let af = build_auth_factor(&printer, &cl_pw, SWITCH_KEY_LABEL).expect("valid password");
        assert_eq!(
            af.type_,
            EnumOrUnknown::new(AuthFactorType::AUTH_FACTOR_TYPE_PASSWORD)
        );
        let hi = af
            .password_metadata()
            .hash_info
            .as_ref()
            .expect("hash_info");
        assert_eq!(
            hi.algorithm,
            EnumOrUnknown::new(KnowledgeFactorHashAlgorithm::HASH_TYPE_PBKDF2_AES256_1234)
        );
        assert_eq!(hi.salt, vec![0x0a, 0x1b]);
        assert!(hi.should_generate_key_store);

        let cl_pin_time = CommandLine::parse(["--key_label=p", "--pin=1234", "--timed_lockout"]);
        let af_pin = build_auth_factor(&printer, &cl_pin_time, SWITCH_KEY_LABEL).expect("pin");
        assert_eq!(
            af_pin.common_metadata.get_or_default().lockout_policy,
            EnumOrUnknown::new(LockoutPolicy::LOCKOUT_POLICY_TIME_LIMITED)
        );

        let cl_pin_default = CommandLine::parse(["--key_label=p", "--pin=1234"]);
        let af_pin_def = build_auth_factor(&printer, &cl_pin_default, SWITCH_KEY_LABEL).unwrap();
        assert_eq!(
            af_pin_def.common_metadata.get_or_default().lockout_policy,
            EnumOrUnknown::new(LockoutPolicy::LOCKOUT_POLICY_ATTEMPT_LIMITED)
        );

        for bad_args in [
            vec!["--key_label=gaia", "--password=x", "--hash_salt=0a1b"],
            vec![
                "--key_label=gaia",
                "--password=x",
                "--hash_salt=zz",
                "--hash_algorithm=HASH_TYPE_PBKDF2_AES256_1234",
            ],
            vec![
                "--key_label=gaia",
                "--password=x",
                "--hash_salt=0a1b",
                "--hash_algorithm=BOGUS",
            ],
        ] {
            let (printer, _, _) = make_test_printer(OutputFormat::Default);
            let cl = CommandLine::parse(bad_args);
            assert!(build_auth_factor(&printer, &cl, SWITCH_KEY_LABEL).is_none());
        }
    }

    #[test]
    fn test_build_auth_factor_and_input_other_types() {
        let (printer, _, _) = make_test_printer(OutputFormat::Default);

        // Smart card factor & input (multiple algorithms + whitespace trimming).
        let cl_sc = CommandLine::parse([
            "--key_label=sc",
            "--challenge_spki=01abff",
            concat!(
                "--challenge_alg=CHALLENGE_RSASSA_PKCS1_V1_5_SHA256, ",
                "CHALLENGE_RSASSA_PKCS1_V1_5_SHA512",
            ),
            "--key_delegate_name=org.example.Delegate",
        ]);
        let af_sc = build_auth_factor(&printer, &cl_sc, SWITCH_KEY_LABEL).expect("smart card af");
        assert_eq!(
            af_sc.smart_card_metadata().public_key_spki_der,
            vec![0x01, 0xab, 0xff]
        );
        let in_sc = build_auth_input(&printer, &cl_sc, None).expect("smart card input");
        assert_eq!(in_sc.smart_card_input().signature_algorithms.len(), 2);
        assert_eq!(
            in_sc.smart_card_input().key_delegate_dbus_service_name,
            "org.example.Delegate"
        );

        // Missing half of smart-card switches or invalid algorithm / SPKI hex fails.
        assert!(build_auth_input(
            &printer,
            &CommandLine::parse(["--challenge_alg=CHALLENGE_RSASSA_PKCS1_V1_5_SHA256"]),
            None
        )
        .is_none());
        assert!(build_auth_input(
            &printer,
            &CommandLine::parse(["--challenge_alg=BOGUS", "--key_delegate_name=x"]),
            None
        )
        .is_none());
        assert!(build_auth_factor(
            &printer,
            &CommandLine::parse(["--key_label=sc", "--challenge_spki=nothex"]),
            SWITCH_KEY_LABEL
        )
        .is_none());

        // Cryptohome recovery creation & authentication inputs.
        let cl_rec_add = CommandLine::parse([
            "--key_label=rec",
            "--recovery_mediator_pub_key=aabb",
            "--recovery_user_gaia_id=gaia-1",
            "--recovery_device_user_id=dev-1",
            "--ensure_fresh_recovery_id",
        ]);
        let af_rec = build_auth_factor(&printer, &cl_rec_add, SWITCH_KEY_LABEL).expect("rec af");
        assert_eq!(
            af_rec.cryptohome_recovery_metadata().mediator_pub_key,
            vec![0xaa, 0xbb]
        );
        let in_rec_add = build_auth_input(&printer, &cl_rec_add, None).expect("rec add input");
        let rec_add = in_rec_add.cryptohome_recovery_input();
        assert_eq!(rec_add.user_gaia_id, "gaia-1");
        assert_eq!(rec_add.device_user_id, "dev-1");
        assert_eq!(rec_add.ensure_fresh_recovery_id, Some(true));

        let cl_rec_auth = CommandLine::parse([
            "--recovery_response=0102",
            "--recovery_epoch_response=0304",
            "--recovery_ledger_name=ledger",
            "--recovery_ledger_pub_key_hash=42",
            "--recovery_ledger_pub_key=pk-bytes",
        ]);
        let in_rec_auth = build_auth_input(&printer, &cl_rec_auth, None).expect("rec auth input");
        let rec_auth = in_rec_auth.cryptohome_recovery_input();
        assert_eq!(rec_auth.recovery_response, vec![0x01, 0x02]);
        assert_eq!(rec_auth.epoch_response, vec![0x03, 0x04]);
        let ledger = rec_auth.ledger_info.as_ref().expect("ledger_info");
        assert_eq!(ledger.name, "ledger");
        assert_eq!(ledger.key_hash, 42);
        assert_eq!(ledger.public_key, b"pk-bytes");

        let cl_rec_bad_hash = CommandLine::parse([
            "--recovery_response=0102",
            "--recovery_epoch_response=0304",
            "--recovery_ledger_name=ledger",
            "--recovery_ledger_pub_key_hash=notanint",
            "--recovery_ledger_pub_key=pk-bytes",
        ]);
        assert!(build_auth_input(&printer, &cl_rec_bad_hash, None).is_none());

        // Kiosk & Fingerprint.
        let cl_kiosk = CommandLine::parse(["--key_label=k", "--public_mount"]);
        assert!(build_auth_factor(&printer, &cl_kiosk, SWITCH_KEY_LABEL)
            .unwrap()
            .has_kiosk_metadata());
        assert!(build_auth_input(&printer, &cl_kiosk, None)
            .unwrap()
            .has_kiosk_input());

        let cl_fp = CommandLine::parse(["--key_label=fp", "--fingerprint"]);
        assert!(build_auth_factor(&printer, &cl_fp, SWITCH_KEY_LABEL)
            .unwrap()
            .has_fingerprint_metadata());
        assert!(build_auth_input(&printer, &cl_fp, None)
            .unwrap()
            .has_fingerprint_input());

        // Missing label / missing type / missing input.
        assert!(
            build_auth_factor(&printer, &CommandLine::parse(["--pin=1"]), SWITCH_KEY_LABEL)
                .is_none()
        );
        assert!(build_auth_factor(
            &printer,
            &CommandLine::parse(["--key_label=x"]),
            SWITCH_KEY_LABEL
        )
        .is_none());
        assert!(build_auth_input(&printer, &CommandLine::parse(["--key_label=x"]), None).is_none());
    }

    #[test]
    fn test_prepare_purpose_and_file_switch_mixing() {
        let (printer, _, _) = make_test_printer(OutputFormat::Default);
        assert_eq!(
            get_prepare_purpose(&printer, &CommandLine::parse(["--add"])),
            Some(AuthFactorPreparePurpose::PURPOSE_ADD_AUTH_FACTOR)
        );
        assert_eq!(
            get_prepare_purpose(&printer, &CommandLine::parse(["--auth"])),
            Some(AuthFactorPreparePurpose::PURPOSE_AUTHENTICATE_AUTH_FACTOR)
        );
        assert_eq!(
            get_prepare_purpose(&printer, &CommandLine::parse(["--force"])),
            None
        );

        assert!(is_mixing_old_and_new_file_switches(&CommandLine::parse([
            "--file=a",
            "--input=b",
        ])));
        assert!(is_mixing_old_and_new_file_switches(&CommandLine::parse([
            "--file=a",
            "--output=b",
        ])));
        assert!(!is_mixing_old_and_new_file_switches(&CommandLine::parse([
            "--input=a",
            "--output=b",
        ])));
    }
}
