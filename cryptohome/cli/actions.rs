// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

use std::fs;
use std::path::Path;
use std::time::{SystemTime, UNIX_EPOCH};

use protobuf::{EnumOrUnknown, Message, MessageField};
use system_api::auth_factor::*;
use system_api::UserDataAuth::*;

use crate::args::*;
use crate::crypto::{
    hex_string_to_bytes_lossy, is_sanitized_user_name, load_system_salt_from_disk,
    sanitize_user_name_with_salt,
};
use crate::dbus_client::{
    call_and_check_reply, call_and_check_reply_print_on_success, call_and_check_status_reply,
    call_dbus_proto, call_dbus_proto_named, call_user_data_auth_simple, get_system_salt_dbus,
    DbusClient, ReplyWithError, SignalWatcher, INTERFACE_MISC, INTERFACE_PKCS11,
    INTERFACE_USER_DATA_AUTH,
};
use crate::printer::Printer;
use crate::protos::timestamp::Timestamp;
use crate::protos::vault_keyset::{serialized_vault_keyset::Flags, SerializedVaultKeyset};

extern "C" {
    fn cryptohome_is_user_token_ok() -> bool;
}

// Duration that the set_current_user_old action uses when updating the home
// directory timestamp (~3 months = 92 days).
const SET_CURRENT_USER_OLD_OFFSET_SEC: i32 = 92 * 86_400;

const PINWEAVER_PK_ESTABLISHMENT_BLOCKED_PATH: &str = "/run/cryptohome/pw_pk_establishment_blocked";

// Windows epoch (1601-01-01 00:00:00 UTC) to Unix epoch (1970-01-01 00:00:00 UTC) in seconds.
const WINDOWS_TO_UNIX_EPOCH_SECONDS: i64 = 11_644_473_600;

const ACTIONS: &[&str] = &[
    "unmount",
    "is_mounted",
    "update_key_ex",
    "remove",
    "obfuscate_user",
    "get_system_salt",
    "dump_keyset",
    "dump_last_activity",
    "set_current_user_old",
    "pkcs11_get_user_token_info",
    "pkcs11_get_system_token_info",
    "pkcs11_is_user_token_ok",
    "pkcs11_terminate",
    "pkcs11_restore_tpm_tokens",
    "get_login_status",
    "migrate_to_dircrypto",
    "needs_dircrypto_migration",
    "get_supported_key_policies",
    "get_account_disk_usage",
    "lock_to_single_user_mount_until_reboot",
    "get_rsu_device_id",
    "start_auth_session",
    "invalidate_auth_session",
    "extend_auth_session",
    "create_persistent_user",
    "prepare_guest_vault",
    "prepare_ephemeral_vault",
    "prepare_persistent_vault",
    "prepare_vault_for_migration",
    "add_auth_factor",
    "authenticate_auth_factor",
    "authenticate_with_status_update",
    "start_auth_session_with_status_update",
    "fetch_status_update",
    "update_auth_factor",
    "relabel_auth_factor",
    "replace_auth_factor",
    "remove_auth_factor",
    "list_auth_factors",
    "get_auth_session_status",
    "reset_application_container",
    "prepare_auth_factor",
    "terminate_auth_factor",
    "prepare_and_add_auth_factor",
    "prepare_and_authenticate_auth_factor",
    "prepare_recovery_auth_factor",
    "get_recovery_ids",
    "is_pw_pk_establishment_blocked",
    "lock_factor_until_reboot",
    "migrate_legacy_fingerprints",
    "get_vault_properties",
];

fn start_auth_session(
    client: Option<&DbusClient>,
    printer: &Printer,
    cl: &CommandLine,
    broadcast_id_out: Option<&mut Vec<u8>>,
) -> i32 {
    let Some(req) = build_start_auth_session_request(printer, cl) else {
        return 1;
    };
    let reply = match call_and_check_reply_print_on_success::<_, StartAuthSessionReply>(
        client,
        printer,
        INTERFACE_USER_DATA_AUTH,
        "StartAuthSession",
        &req,
        "Auth session failed to start.\n",
    ) {
        Ok(r) => r,
        Err(code) => return code,
    };
    if let Some(b_out) = broadcast_id_out {
        *b_out = reply.broadcast_id;
    }
    printer.print_human_output("Auth session start succeeded.\n");
    0
}

fn do_add_auth_factor(printer: &Printer, cl: &CommandLine, client: Option<&DbusClient>) -> i32 {
    let mut req = AddAuthFactorRequest::new();
    let Some(auth_session_id_hex) = get_auth_session_id(printer, cl) else {
        return 1;
    };
    req.auth_session_id = hex_string_to_bytes_lossy(auth_session_id_hex);
    let Some(auth_factor) = build_auth_factor(printer, cl, SWITCH_KEY_LABEL) else {
        return 1;
    };
    let Some(auth_input) = build_auth_input(printer, cl, client) else {
        return 1;
    };
    req.auth_factor = MessageField::some(auth_factor);
    req.auth_input = MessageField::some(auth_input);

    call_user_data_auth_simple::<_, AddAuthFactorReply>(
        client,
        printer,
        "AddAuthFactor",
        &req,
        "Failed to AddAuthFactor.\n",
        Some("AuthFactor added.\n"),
    )
}

fn do_authenticate_auth_factor(
    printer: &Printer,
    cl: &CommandLine,
    client: Option<&DbusClient>,
) -> i32 {
    let mut req = AuthenticateAuthFactorRequest::new();
    let Some(auth_session_id_hex) = get_auth_session_id(printer, cl) else {
        return 1;
    };
    req.auth_session_id = hex_string_to_bytes_lossy(auth_session_id_hex);

    let has_key_label_switch = cl.has_switch(SWITCH_KEY_LABEL);
    let has_key_labels_switch = cl.has_switch(SWITCH_KEY_LABELS);
    if !(has_key_label_switch ^ has_key_labels_switch) {
        printer.print_human_output(
            "Exactly one of `key_label` and `key_labels` should be specified.\n",
        );
        return 1;
    }
    if has_key_label_switch {
        req.auth_factor_labels
            .push(cl.get_switch_value_ascii(SWITCH_KEY_LABEL).to_string());
    }
    if has_key_labels_switch {
        let raw_labels = cl.get_switch_value_ascii(SWITCH_KEY_LABELS);
        if !raw_labels.is_empty() {
            for label in raw_labels.split(',') {
                req.auth_factor_labels.push(label.to_string());
            }
        }
    }
    let Some(auth_input) = build_auth_input(printer, cl, client) else {
        return 1;
    };
    req.auth_input = MessageField::some(auth_input);

    call_user_data_auth_simple::<_, AuthenticateAuthFactorReply>(
        client,
        printer,
        "AuthenticateAuthFactor",
        &req,
        "Failed to authenticate AuthFactor.\n",
        Some("AuthFactor authenticated.\n"),
    )
}

fn start_auth_session_with_status_update(
    printer: &Printer,
    cl: &CommandLine,
    client: Option<&DbusClient>,
) -> i32 {
    let Some(watcher) = SignalWatcher::connect_status_update(printer, client) else {
        return 1;
    };
    let mut broadcast_id = Vec::new();
    let ret_code = start_auth_session(client, printer, cl, Some(&mut broadcast_id));
    if ret_code == 0 {
        watcher.wait_and_print(printer, &broadcast_id);
    }
    ret_code
}

fn do_authenticate_with_status_update(
    printer: &Printer,
    cl: &CommandLine,
    client: Option<&DbusClient>,
    broadcast_id: &[u8],
) -> i32 {
    let Some(watcher) = SignalWatcher::connect_status_update(printer, client) else {
        return 1;
    };
    let ret_code = do_authenticate_auth_factor(printer, cl, client);
    watcher.wait_and_print(printer, broadcast_id);
    ret_code
}

fn fetch_status_update_signal(
    printer: &Printer,
    client: Option<&DbusClient>,
    broadcast_id: &[u8],
) -> i32 {
    let Some(watcher) = SignalWatcher::connect_status_update(printer, client) else {
        return 1;
    };
    watcher.wait_and_print(printer, broadcast_id);
    0
}

fn handle_prepare_progress_signal<F>(
    printer: &Printer,
    progress: &PrepareAuthFactorProgress,
    prepare_purpose: AuthFactorPreparePurpose,
    auth_factor_type: AuthFactorType,
    on_success: &mut F,
) -> Option<i32>
where
    F: FnMut() -> (bool, i32),
{
    if progress.purpose != EnumOrUnknown::new(prepare_purpose) {
        printer.print_human_output("Mismatched purpose.\n");
        return Some(1);
    }
    match prepare_purpose {
        AuthFactorPreparePurpose::PURPOSE_ADD_AUTH_FACTOR => {
            let add_progress = progress.add_progress();
            if add_progress.auth_factor_type != EnumOrUnknown::new(auth_factor_type) {
                printer.print_human_output("Mismatched auth factor type.\n");
                return Some(1);
            }
            if auth_factor_type != AuthFactorType::AUTH_FACTOR_TYPE_FINGERPRINT {
                printer
                    .print_human_output("Invalid auth factor type for PrepareAuthFactorForAdd.\n");
                return Some(1);
            }
            let fp_progress = add_progress.biometrics_progress();
            printer.print_reply_protobuf(fp_progress);
            let scan_res = fp_progress
                .scan_result
                .get_or_default()
                .fingerprint_result();
            if scan_res == FingerprintScanResult::FINGERPRINT_SCAN_RESULT_FATAL_ERROR {
                printer.print_human_output("Session failed.\n");
                return Some(1);
            } else if fp_progress.done {
                let (quit, code) = on_success();
                if quit {
                    return Some(code);
                }
            }
            None
        }
        AuthFactorPreparePurpose::PURPOSE_AUTHENTICATE_AUTH_FACTOR => {
            let auth_progress = progress.auth_progress();
            if auth_progress.auth_factor_type != EnumOrUnknown::new(auth_factor_type) {
                printer.print_human_output("Mismatched auth factor type.\n");
                return Some(1);
            }
            if auth_factor_type != AuthFactorType::AUTH_FACTOR_TYPE_FINGERPRINT {
                printer
                    .print_human_output("Invalid auth factor type for PrepareAuthFactorForAuth.\n");
                return Some(1);
            }
            let fp_progress = auth_progress.biometrics_progress();
            printer.print_reply_protobuf(fp_progress);
            let scan_res = fp_progress
                .scan_result
                .get_or_default()
                .fingerprint_result();
            if scan_res != FingerprintScanResult::FINGERPRINT_SCAN_RESULT_SUCCESS {
                printer.print_human_output("Session failed.\n");
                return Some(1);
            }
            let (quit, code) = on_success();
            if quit {
                return Some(code);
            }
            None
        }
        _ => {
            printer.print_human_output("Unrecognized prepare purpose.\n");
            Some(1)
        }
    }
}

fn prepare_auth_factor_and_watch_signal<F>(
    printer: &Printer,
    cl: &CommandLine,
    client: Option<&DbusClient>,
    prepare_purpose: AuthFactorPreparePurpose,
    mut on_success: F,
) -> i32
where
    F: FnMut() -> (bool, i32),
{
    let mut request = PrepareAuthFactorRequest::new();
    let Some(auth_session_id_hex) = get_auth_session_id(printer, cl) else {
        return 1;
    };
    request.auth_session_id = hex_string_to_bytes_lossy(auth_session_id_hex);
    let Some(auth_factor_type) = get_auth_factor_type(printer, cl) else {
        return 1;
    };
    request.auth_factor_type = EnumOrUnknown::new(auth_factor_type);
    request.purpose = EnumOrUnknown::new(prepare_purpose);

    let Some(client_ref) = client else {
        printer.print_human_output("Failed to connect to signal PrepareAuthFactorProgress.\n");
        return 1;
    };

    let Some(watcher) = SignalWatcher::<PrepareAuthFactorProgress>::new(
        client_ref,
        INTERFACE_USER_DATA_AUTH,
        "PrepareAuthFactorProgress",
    ) else {
        printer.print_human_output("Failed to connect to signal PrepareAuthFactorProgress.\n");
        return 1;
    };

    if let Err(code) = call_and_check_reply::<_, PrepareAuthFactorReply>(
        client,
        printer,
        INTERFACE_USER_DATA_AUTH,
        "PrepareAuthFactor",
        &request,
        "Failed to prepare auth factor.\n",
    ) {
        return code;
    }

    loop {
        for progress in watcher.drain() {
            if let Some(code) = handle_prepare_progress_signal(
                printer,
                &progress,
                prepare_purpose,
                auth_factor_type,
                &mut on_success,
            ) {
                return code;
            }
        }
        watcher.step();
    }
}

fn do_terminate_auth_factor(
    printer: &Printer,
    cl: &CommandLine,
    client: Option<&DbusClient>,
) -> i32 {
    let mut request = TerminateAuthFactorRequest::new();
    let Some(auth_session_id_hex) = get_auth_session_id(printer, cl) else {
        return 1;
    };
    request.auth_session_id = hex_string_to_bytes_lossy(auth_session_id_hex);
    let Some(auth_factor_type) = get_auth_factor_type(printer, cl) else {
        return 1;
    };
    request.auth_factor_type = EnumOrUnknown::new(auth_factor_type);

    call_user_data_auth_simple::<_, TerminateAuthFactorReply>(
        client,
        printer,
        "TerminateAuthFactor",
        &request,
        "Failed to prepare auth factor.\n",
        None,
    )
}

fn do_prepare_add_terminate(
    printer: &Printer,
    cl: &CommandLine,
    client: Option<&DbusClient>,
) -> i32 {
    let prepare_add_result = prepare_auth_factor_and_watch_signal(
        printer,
        cl,
        client,
        AuthFactorPreparePurpose::PURPOSE_ADD_AUTH_FACTOR,
        || (true, do_add_auth_factor(printer, cl, client)),
    );
    let terminate_result = do_terminate_auth_factor(printer, cl, client);
    if prepare_add_result != 0 {
        return prepare_add_result;
    }
    terminate_result
}

fn do_prepare_authenticate_terminate(
    printer: &Printer,
    cl: &CommandLine,
    client: Option<&DbusClient>,
) -> i32 {
    let prepare_auth_result = prepare_auth_factor_and_watch_signal(
        printer,
        cl,
        client,
        AuthFactorPreparePurpose::PURPOSE_AUTHENTICATE_AUTH_FACTOR,
        || {
            let code = do_authenticate_auth_factor(printer, cl, client);
            let quit =
                code != CryptohomeErrorCode::CRYPTOHOME_ERROR_FINGERPRINT_RETRY_REQUIRED as i32;
            (quit, code)
        },
    );
    let terminate_result = do_terminate_auth_factor(printer, cl, client);
    if prepare_auth_result != 0 {
        return prepare_auth_result;
    }
    terminate_result
}

fn do_remove(printer: &Printer, cl: &CommandLine, client: Option<&DbusClient>) -> i32 {
    let mut req = RemoveRequest::new();
    let Some(account_id) = get_account_id(printer, cl) else {
        return 1;
    };
    if cl.has_switch(SWITCH_AUTH_SESSION_ID) {
        let Some(auth_session_id_hex) = get_auth_session_id(printer, cl) else {
            return 1;
        };
        req.auth_session_id = hex_string_to_bytes_lossy(auth_session_id_hex);
    }
    if !cl.has_switch(SWITCH_FORCE) && !confirm_remove(printer, account_id) {
        return 1;
    }
    req.identifier
        .mut_or_insert_default()
        .set_account_id(account_id.to_string());

    call_user_data_auth_simple::<_, RemoveReply>(
        client,
        printer,
        "Remove",
        &req,
        "Remove failed.\n",
        Some("Remove succeeded.\n"),
    )
}

fn do_unmount(printer: &Printer, client: Option<&DbusClient>) -> i32 {
    let req = UnmountRequest::new();
    call_user_data_auth_simple::<_, UnmountReply>(
        client,
        printer,
        "Unmount",
        &req,
        "Unmount failed.\n",
        Some("Unmount succeeded.\n"),
    )
}

fn do_is_mounted(printer: &Printer, cl: &CommandLine, client: Option<&DbusClient>) -> i32 {
    let mut req = IsMountedRequest::new();
    let account_id = cl.get_switch_value_ascii(SWITCH_USER);
    if !account_id.is_empty() {
        req.username = account_id.to_string();
    }
    let is_mounted = call_dbus_proto::<_, IsMountedReply>(
        client,
        printer,
        INTERFACE_USER_DATA_AUTH,
        "IsMounted",
        &req,
    )
    .map(|reply| reply.is_mounted)
    .unwrap_or(false);
    if is_mounted {
        printer.print_human_output("true\n");
    } else {
        printer.print_human_output("false\n");
    }
    0
}

fn do_obfuscate_user(printer: &Printer, cl: &CommandLine, client: Option<&DbusClient>) -> i32 {
    let Some(account_id) = get_account_id(printer, cl) else {
        return 1;
    };
    if cl.has_switch(SWITCH_USE_DBUS) {
        let mut req = GetSanitizedUsernameRequest::new();
        req.username = account_id.to_string();
        let Some(reply) = call_dbus_proto_named::<_, GetSanitizedUsernameReply>(
            client,
            printer,
            INTERFACE_MISC,
            "GetSanitizedUsername",
            "GetSanitizedUserName",
            &req,
        ) else {
            return 1;
        };
        printer.print_human_output(&format!("{}\n", reply.sanitized_username));
    } else {
        let Some(system_salt) = load_system_salt_from_disk() else {
            printer.print_human_output("Failed to load system salt\n");
            return 1;
        };
        printer.print_human_output(&format!(
            "{}\n",
            sanitize_user_name_with_salt(account_id, &system_salt)
        ));
    }
    0
}

fn do_get_system_salt(printer: &Printer, cl: &CommandLine, client: Option<&DbusClient>) -> i32 {
    let system_salt = if cl.has_switch(SWITCH_USE_DBUS) {
        let salt = get_system_salt_dbus(client);
        if salt.is_empty() {
            printer.print_human_output("Failed to retrieve system salt\n");
        }
        salt
    } else {
        let Some(salt) = load_system_salt_from_disk() else {
            printer.print_human_output("Failed to load system salt\n");
            return 1;
        };
        salt
    };
    let hex_salt = hex::encode(&system_salt);
    printer.print_human_output(&format!("{}\n", hex_salt));
    0
}

fn print_vault_keyset(printer: &Printer, vault_path: &str, serialized: &SerializedVaultKeyset) {
    printer.print_human_output(&format!("For keyset: {}\n", vault_path));
    printer.print_human_output("  Flags:\n");
    let flags = serialized.flags();
    if (flags & Flags::TPM_WRAPPED as i32) != 0 && serialized.has_tpm_key() {
        printer.print_human_output("    TPM_WRAPPED\n");
    }
    if (flags & Flags::PCR_BOUND as i32) != 0
        && serialized.has_tpm_key()
        && serialized.has_extended_tpm_key()
    {
        printer.print_human_output("    PCR_BOUND\n");
    }
    if (flags & Flags::SCRYPT_WRAPPED as i32) != 0 {
        printer.print_human_output("    SCRYPT_WRAPPED\n");
    }
    printer.print_human_output("  Salt:\n");
    printer.print_human_output(&format!("    {}\n", hex::encode(serialized.salt())));
    printer.print_human_output("  Wrapped (Encrypted) Keyset:\n");
    printer.print_human_output(&format!(
        "    {}\n",
        hex::encode(serialized.wrapped_keyset())
    ));
    if serialized.has_tpm_key() {
        printer.print_human_output("  TPM-Bound (Encrypted) Vault Encryption Key:\n");
        printer.print_human_output(&format!("    {}\n", hex::encode(serialized.tpm_key())));
    }
    if serialized.has_extended_tpm_key() {
        printer.print_human_output("  TPM-Bound (Encrypted) Vault Encryption Key, PCR extended:\n");
        printer.print_human_output(&format!(
            "    {}\n",
            hex::encode(serialized.extended_tpm_key())
        ));
    }
    if serialized.has_tpm_public_key_hash() {
        // Replicate exact C++ behavior in cryptohome.cc lines 1631-1633:
        // blob.resize(serialized.tpm_public_key_hash().length());
        // serialized.tpm_public_key_hash().copy(
        //     blob.char_data(), serialized.tpm_key().length(), 0);
        let pub_key_hash = serialized.tpm_public_key_hash();
        let tpm_key_len = serialized.tpm_key().len();
        let mut blob = vec![0u8; pub_key_hash.len()];
        let copy_len = pub_key_hash.len().min(tpm_key_len);
        blob[..copy_len].copy_from_slice(&pub_key_hash[..copy_len]);
        printer.print_human_output("  TPM Public Key Hash:\n");
        printer.print_human_output(&format!("    {}\n", hex::encode(&blob)));
    }
    if serialized.has_password_rounds() {
        printer.print_human_output("  Password rounds:\n");
        printer.print_human_output(&format!("    {}\n", serialized.password_rounds()));
    }
}

fn do_dump_keyset(printer: &Printer, cl: &CommandLine, client: Option<&DbusClient>) -> i32 {
    let Some(account_id) = get_account_id(printer, cl) else {
        return 1;
    };
    let salt = get_system_salt_dbus(client);
    let sanitized = sanitize_user_name_with_salt(account_id, &salt);
    let vault_path = format!("/home/.shadow/{}/master.0", sanitized);
    let Ok(contents) = fs::read(&vault_path) else {
        printer.print_human_output(&format!("Couldn't load keyset contents: {}.\n", vault_path));
        return 1;
    };
    let Ok(serialized) = SerializedVaultKeyset::parse_from_bytes(&contents) else {
        printer.print_human_output(&format!(
            "Couldn't parse keyset contents: {}.\n",
            vault_path
        ));
        return 1;
    };
    print_vault_keyset(printer, &vault_path, &serialized);
    0
}

fn dump_last_activity_in_dir(printer: &Printer, shadow_dir: &Path, now_sec: i64) -> i32 {
    let Ok(read_dir) = fs::read_dir(shadow_dir) else {
        return 1;
    };
    let mut entries: Vec<_> = read_dir.filter_map(|e| e.ok()).collect();
    entries.sort_by_key(|e| e.file_name());
    for entry in entries {
        let Ok(ft) = entry.file_type() else {
            continue;
        };
        if !ft.is_dir() {
            continue;
        }
        let dir_name = entry.file_name().to_string_lossy().to_string();
        if !is_sanitized_user_name(&dir_name) {
            continue;
        }
        let timestamp_path = shadow_dir.join(&dir_name).join("timestamp");
        let mut last_activity_unix_sec: i64 = 0;
        if let Ok(tcontents) = fs::read(&timestamp_path) {
            match Timestamp::parse_from_bytes(&tcontents) {
                Ok(ts) => {
                    last_activity_unix_sec = ts.timestamp() - WINDOWS_TO_UNIX_EPOCH_SECONDS;
                }
                Err(_) => {
                    printer.print_human_output(&format!(
                        "Couldn't parse timestamp contents: {}.\n",
                        timestamp_path.display()
                    ));
                }
            }
        } else {
            printer.print_human_output(&format!(
                "Couldn't load timestamp contents: {}.\n",
                timestamp_path.display()
            ));
        }
        if last_activity_unix_sec > 0 {
            let days = ((now_sec - last_activity_unix_sec) / 86_400) as i32;
            printer.print_human_output(&format!("{} {:3}\n", dir_name, days));
        }
    }
    0
}

fn do_dump_last_activity(printer: &Printer) -> i32 {
    let now_sec = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default()
        .as_secs() as i64;
    dump_last_activity_in_dir(printer, Path::new("/home/.shadow"), now_sec)
}

fn do_set_current_user_old(printer: &Printer, client: Option<&DbusClient>) -> i32 {
    let mut req = UpdateCurrentUserActivityTimestampRequest::new();
    req.time_shift_sec = SET_CURRENT_USER_OLD_OFFSET_SEC;
    if call_dbus_proto::<_, UpdateCurrentUserActivityTimestampReply>(
        client,
        printer,
        INTERFACE_MISC,
        "UpdateCurrentUserActivityTimestamp",
        &req,
    )
    .is_some()
    {
        printer.print_human_output(concat!(
            "Timestamp successfully updated. You may verify it with ",
            "--action=dump_keyset --user=...\n",
        ));
    }
    0
}

fn print_pkcs11_token_info(
    printer: &Printer,
    client: Option<&DbusClient>,
    req: &Pkcs11GetTpmTokenInfoRequest,
    header: &str,
) -> i32 {
    if let Some(reply) = call_dbus_proto_named::<_, Pkcs11GetTpmTokenInfoReply>(
        client,
        printer,
        INTERFACE_PKCS11,
        "Pkcs11GetTpmTokenInfo",
        "PKCS #11 info",
        req,
    ) {
        let ti = reply.token_info.get_or_default();
        printer.print_human_output(header);
        printer.print_human_output(&format!("Label = {}\n", ti.label));
        printer.print_human_output(&format!("Pin = {}\n", ti.user_pin));
        printer.print_human_output(&format!("Slot = {}\n", ti.slot));
    }
    0
}

fn do_pkcs11_get_user_token_info(
    printer: &Printer,
    cl: &CommandLine,
    client: Option<&DbusClient>,
) -> i32 {
    let account_id = cl.get_switch_value_ascii(SWITCH_USER);
    if account_id.is_empty() {
        printer.print_human_output("Account ID/Username not specified.\n");
        return 1;
    }
    let mut req = Pkcs11GetTpmTokenInfoRequest::new();
    req.username = account_id.to_string();
    print_pkcs11_token_info(
        printer,
        client,
        &req,
        &format!("Token properties for {}:\n", account_id),
    )
}

fn do_pkcs11_get_system_token_info(printer: &Printer, client: Option<&DbusClient>) -> i32 {
    let req = Pkcs11GetTpmTokenInfoRequest::new();
    print_pkcs11_token_info(printer, client, &req, "System token properties:\n")
}

fn do_pkcs11_is_user_token_ok(printer: &Printer) -> i32 {
    // SAFETY: `cryptohome_is_user_token_ok` (in `cli/ffi.cc`) is a stateless C-ABI
    // wrapper taking no arguments and returning a `bool`. It touches no Rust-owned
    // memory, cannot unwind across FFI (`-fno-exceptions`), and is invoked from this
    // single-threaded CLI action handler.
    if !unsafe { cryptohome_is_user_token_ok() } {
        printer.print_human_output("User token looks broken!\n");
        return 1;
    }
    printer.print_human_output("User token looks OK!\n");
    0
}

fn do_pkcs11_terminate(printer: &Printer, cl: &CommandLine, client: Option<&DbusClient>) -> i32 {
    let mut req = Pkcs11TerminateRequest::new();
    if cl.has_switch(SWITCH_USER) {
        let Some(account_id) = get_account_id(printer, cl) else {
            return 1;
        };
        req.username = account_id.to_string();
    }
    let _ = call_dbus_proto_named::<_, Pkcs11TerminateReply>(
        client,
        printer,
        INTERFACE_PKCS11,
        "Pkcs11Terminate",
        "PKCS #11 terminate",
        &req,
    );
    0
}

fn do_pkcs11_restore_tpm_tokens(printer: &Printer, client: Option<&DbusClient>) -> i32 {
    let req = Pkcs11RestoreTpmTokensRequest::new();
    let _ = call_dbus_proto_named::<_, Pkcs11RestoreTpmTokensReply>(
        client,
        printer,
        INTERFACE_PKCS11,
        "Pkcs11RestoreTpmTokens",
        "PKCS #11 restore TPM tokens",
        &req,
    );
    0
}

fn do_get_login_status(printer: &Printer, client: Option<&DbusClient>) -> i32 {
    let req = GetLoginStatusRequest::new();
    let Some(client) = client else {
        printer.print_human_output("Failed to call GetLoginStatus: (null)\n");
        return 1;
    };
    let reply = match client.call_proto_method::<_, GetLoginStatusReply>(
        INTERFACE_MISC,
        "GetLoginStatus",
        &req,
    ) {
        Ok(r) => r,
        Err(e) => {
            printer.print_human_output(&format!("Failed to call GetLoginStatus: {}\n", e));
            return 1;
        }
    };
    printer.print_reply_protobuf(&reply);
    if let Some(code) = reply.error_value() {
        printer.print_human_output(&format!("Failed to call GetLoginStatus: status {}\n", code));
        return code;
    }
    if !reply.owner_user_exists {
        printer.print_human_output("owner_user_exists: false\n");
    }
    if !reply.is_locked_to_single_user {
        printer.print_human_output("is_locked_to_single_user: false\n");
    }
    printer.print_human_output("GetLoginStatus success.\n");
    0
}

fn do_migrate_to_dircrypto(
    printer: &Printer,
    cl: &CommandLine,
    client: Option<&DbusClient>,
) -> i32 {
    let Some(id) = build_account_id(printer, cl) else {
        return 1;
    };
    let mut req = StartMigrateToDircryptoRequest::new();
    req.account_id = MessageField::some(id);
    req.minimal_migration = cl.has_switch(SWITCH_MINIMAL_MIGRATION);
    let Some(client) = client else {
        printer.print_human_output("MigrateToDircrypto call failed: (null)\n");
        return 1;
    };
    let reply = match client.call_proto_method::<_, StartMigrateToDircryptoReply>(
        INTERFACE_USER_DATA_AUTH,
        "StartMigrateToDircrypto",
        &req,
    ) {
        Ok(r) => r,
        Err(e) => {
            printer.print_human_output(&format!("MigrateToDircrypto call failed: {}\n", e));
            return 1;
        }
    };
    if let Some(code) = reply.error_value() {
        printer.print_human_output(&format!(
            "MigrateToDircrypto call failed: status {}\n",
            code
        ));
        return code;
    }
    printer.print_human_output("MigrateToDircrypto call succeeded.\n");
    0
}

fn do_needs_dircrypto_migration(
    printer: &Printer,
    cl: &CommandLine,
    client: Option<&DbusClient>,
) -> i32 {
    let Some(id) = build_account_id(printer, cl) else {
        printer.print_human_output("No account_id specified.\n");
        return 1;
    };
    let mut req = NeedsDircryptoMigrationRequest::new();
    req.account_id = MessageField::some(id);
    let Some(reply) = call_dbus_proto_named::<_, NeedsDircryptoMigrationReply>(
        client,
        printer,
        INTERFACE_USER_DATA_AUTH,
        "NeedsDircryptoMigration",
        "NeedsDirCryptoMigration",
        &req,
    ) else {
        return 1;
    };
    if let Some(code) = reply.error_value() {
        printer.print_human_output(&format!(
            "NeedsDirCryptoMigration call failed: status {}\n",
            code
        ));
        return code;
    }
    if reply.needs_dircrypto_migration {
        printer.print_human_output("Yes\n");
    } else {
        printer.print_human_output("No\n");
    }
    0
}

fn do_get_supported_key_policies(printer: &Printer, client: Option<&DbusClient>) -> i32 {
    let req = GetSupportedKeyPoliciesRequest::new();
    let Some(reply) = call_dbus_proto::<_, GetSupportedKeyPoliciesReply>(
        client,
        printer,
        INTERFACE_USER_DATA_AUTH,
        "GetSupportedKeyPolicies",
        &req,
    ) else {
        return 1;
    };
    printer.print_reply_protobuf(&reply);
    printer.print_human_output("GetSupportedKeyPolicies success.\n");
    0
}

fn do_get_account_disk_usage(
    printer: &Printer,
    cl: &CommandLine,
    client: Option<&DbusClient>,
) -> i32 {
    let Some(id) = build_account_id(printer, cl) else {
        return 1;
    };
    let mut req = GetAccountDiskUsageRequest::new();
    req.identifier = MessageField::some(id);
    let reply = match call_and_check_status_reply::<_, GetAccountDiskUsageReply>(
        client,
        printer,
        INTERFACE_USER_DATA_AUTH,
        "GetAccountDiskUsage",
        &req,
    ) {
        Ok(r) => r,
        Err(code) => return code,
    };
    printer.print_human_output(&format!("Account Disk Usage in bytes: {}\n", reply.size));
    0
}

fn do_lock_to_single_user_mount_until_reboot(
    printer: &Printer,
    cl: &CommandLine,
    client: Option<&DbusClient>,
) -> i32 {
    let Some(id) = build_account_id(printer, cl) else {
        return 1;
    };
    let mut req = LockToSingleUserMountUntilRebootRequest::new();
    req.account_id = MessageField::some(id);
    if let Err(code) = call_and_check_status_reply::<_, LockToSingleUserMountUntilRebootReply>(
        client,
        printer,
        INTERFACE_MISC,
        "LockToSingleUserMountUntilReboot",
        &req,
    ) {
        return code;
    }
    printer.print_human_output("Login disabled.\n");
    0
}

fn do_get_rsu_device_id(printer: &Printer, client: Option<&DbusClient>) -> i32 {
    let req = GetRsuDeviceIdRequest::new();
    match call_and_check_status_reply::<_, GetRsuDeviceIdReply>(
        client,
        printer,
        INTERFACE_MISC,
        "GetRsuDeviceId",
        &req,
    ) {
        Ok(_) => 0,
        Err(code) => code,
    }
}

fn do_start_auth_session(printer: &Printer, cl: &CommandLine, client: Option<&DbusClient>) -> i32 {
    let ret = start_auth_session(client, printer, cl, None);
    if ret > 0 {
        return ret;
    }
    0
}

fn do_invalidate_auth_session(
    printer: &Printer,
    cl: &CommandLine,
    client: Option<&DbusClient>,
) -> i32 {
    let Some(auth_session_id_hex) = get_auth_session_id(printer, cl) else {
        return 1;
    };
    let mut req = InvalidateAuthSessionRequest::new();
    req.auth_session_id = hex_string_to_bytes_lossy(auth_session_id_hex);
    if let Some(client) = client {
        client.call_proto_method_async_ignore(
            INTERFACE_USER_DATA_AUTH,
            "InvalidateAuthSession",
            &req,
        );
    }
    printer.print_human_output("Auth session invalidated.\n");
    0
}

fn do_extend_auth_session(printer: &Printer, cl: &CommandLine, client: Option<&DbusClient>) -> i32 {
    let Some(auth_session_id_hex) = get_auth_session_id(printer, cl) else {
        return 1;
    };
    let mut req = ExtendAuthSessionRequest::new();
    req.auth_session_id = hex_string_to_bytes_lossy(auth_session_id_hex);

    let extension_duration_str = cl.get_switch_value_ascii(SWITCH_EXTENSION_DURATION);
    let mut extension_duration: i32 = 60;
    if extension_duration_str.is_empty() {
        printer
            .print_human_output("Extension duration not specified, using default of 60 seconds\n");
    } else {
        match extension_duration_str.parse::<i32>() {
            Err(_) => {
                printer.print_human_output(&format!(
                    concat!(
                        "Extension duration specified is not a valid duration",
                        "(--{}=<extension_duration>)\n",
                    ),
                    SWITCH_EXTENSION_DURATION
                ));
                return 1;
            }
            Ok(v) if v < 0 => {
                printer.print_human_output(&format!(
                    concat!(
                        "Extension duration specified is a negative value",
                        "(--{}=<extension_duration>)\n",
                    ),
                    SWITCH_EXTENSION_DURATION
                ));
                return 1;
            }
            Ok(v) => {
                extension_duration = v;
            }
        }
    }
    req.extension_duration = extension_duration as u32;

    call_user_data_auth_simple::<_, ExtendAuthSessionReply>(
        client,
        printer,
        "ExtendAuthSession",
        &req,
        "Auth session failed to extend.\n",
        Some("Auth session extended.\n"),
    )
}

fn do_create_persistent_user(
    printer: &Printer,
    cl: &CommandLine,
    client: Option<&DbusClient>,
) -> i32 {
    let Some(auth_session_id_hex) = get_auth_session_id(printer, cl) else {
        return 1;
    };
    let mut req = CreatePersistentUserRequest::new();
    req.auth_session_id = hex_string_to_bytes_lossy(auth_session_id_hex);
    call_user_data_auth_simple::<_, CreatePersistentUserReply>(
        client,
        printer,
        "CreatePersistentUser",
        &req,
        "Failed to create persistent user.\n",
        Some("Created persistent user.\n"),
    )
}

fn do_prepare_guest_vault(printer: &Printer, client: Option<&DbusClient>) -> i32 {
    let req = PrepareGuestVaultRequest::new();
    call_user_data_auth_simple::<_, PrepareGuestVaultReply>(
        client,
        printer,
        "PrepareGuestVault",
        &req,
        "Failed to prepare guest vault.\n",
        Some("Prepared guest vault.\n"),
    )
}

fn do_prepare_ephemeral_vault(
    printer: &Printer,
    cl: &CommandLine,
    client: Option<&DbusClient>,
) -> i32 {
    let Some(auth_session_id_hex) = get_auth_session_id(printer, cl) else {
        return 1;
    };
    let mut req = PrepareEphemeralVaultRequest::new();
    req.auth_session_id = hex_string_to_bytes_lossy(auth_session_id_hex);
    call_user_data_auth_simple::<_, PrepareEphemeralVaultReply>(
        client,
        printer,
        "PrepareEphemeralVault",
        &req,
        "Failed to prepare ephemeral vault.\n",
        Some("Prepared ephemeral vault.\n"),
    )
}

fn do_prepare_persistent_vault(
    printer: &Printer,
    cl: &CommandLine,
    client: Option<&DbusClient>,
) -> i32 {
    let Some(auth_session_id_hex) = get_auth_session_id(printer, cl) else {
        return 1;
    };
    let mut req = PreparePersistentVaultRequest::new();
    req.auth_session_id = hex_string_to_bytes_lossy(auth_session_id_hex);
    if cl.has_switch(SWITCH_ECRYPTFS) {
        req.encryption_type =
            EnumOrUnknown::new(VaultEncryptionType::CRYPTOHOME_VAULT_ENCRYPTION_ECRYPTFS);
    }
    call_user_data_auth_simple::<_, PreparePersistentVaultReply>(
        client,
        printer,
        "PreparePersistentVault",
        &req,
        "Failed to prepare persistent vault.\n",
        Some("Prepared persistent vault.\n"),
    )
}

fn do_prepare_vault_for_migration(
    printer: &Printer,
    cl: &CommandLine,
    client: Option<&DbusClient>,
) -> i32 {
    let Some(auth_session_id_hex) = get_auth_session_id(printer, cl) else {
        return 1;
    };
    let mut req = PrepareVaultForMigrationRequest::new();
    req.auth_session_id = hex_string_to_bytes_lossy(auth_session_id_hex);
    call_user_data_auth_simple::<_, PrepareVaultForMigrationReply>(
        client,
        printer,
        "PrepareVaultForMigration",
        &req,
        "Failed to prepare vault for migration.\n",
        Some("Prepared vault for migration.\n"),
    )
}

fn do_action_authenticate_with_status_update(
    printer: &Printer,
    cl: &CommandLine,
    client: Option<&DbusClient>,
) -> i32 {
    let Some(broadcast_id_hex) = get_broadcast_id(printer, cl) else {
        return 1;
    };
    let broadcast_id = hex_string_to_bytes_lossy(broadcast_id_hex);
    do_authenticate_with_status_update(printer, cl, client, &broadcast_id)
}

fn do_fetch_status_update(printer: &Printer, cl: &CommandLine, client: Option<&DbusClient>) -> i32 {
    let Some(broadcast_id_hex) = get_broadcast_id(printer, cl) else {
        return 1;
    };
    let broadcast_id = hex_string_to_bytes_lossy(broadcast_id_hex);
    fetch_status_update_signal(printer, client, &broadcast_id)
}

fn do_update_auth_factor(printer: &Printer, cl: &CommandLine, client: Option<&DbusClient>) -> i32 {
    let mut req = UpdateAuthFactorRequest::new();
    let Some(auth_session_id_hex) = get_auth_session_id(printer, cl) else {
        return 1;
    };
    req.auth_session_id = hex_string_to_bytes_lossy(auth_session_id_hex);
    let Some(auth_factor) = build_auth_factor(printer, cl, SWITCH_KEY_LABEL) else {
        return 1;
    };
    let Some(auth_input) = build_auth_input(printer, cl, client) else {
        return 1;
    };
    req.auth_factor_label = auth_factor.label.clone();
    req.auth_factor = MessageField::some(auth_factor);
    req.auth_input = MessageField::some(auth_input);

    call_user_data_auth_simple::<_, UpdateAuthFactorReply>(
        client,
        printer,
        "UpdateAuthFactor",
        &req,
        "Failed to update AuthFactor.\n",
        Some("AuthFactor updated.\n"),
    )
}

fn do_relabel_auth_factor(printer: &Printer, cl: &CommandLine, client: Option<&DbusClient>) -> i32 {
    let mut req = RelabelAuthFactorRequest::new();
    let Some(auth_session_id_hex) = get_auth_session_id(printer, cl) else {
        return 1;
    };
    req.auth_session_id = hex_string_to_bytes_lossy(auth_session_id_hex);
    let old_label = cl.get_switch_value_ascii(SWITCH_KEY_LABEL);
    if old_label.is_empty() {
        printer.print_human_output("No old auth factor label specified.\n");
        return 1;
    }
    req.auth_factor_label = old_label.to_string();
    let new_label = cl.get_switch_value_ascii(SWITCH_NEW_KEY_LABEL);
    if new_label.is_empty() {
        printer.print_human_output("No new auth factor label specified.\n");
        return 1;
    }
    req.new_auth_factor_label = new_label.to_string();

    call_user_data_auth_simple::<_, RelabelAuthFactorReply>(
        client,
        printer,
        "RelabelAuthFactor",
        &req,
        "Failed to relabel AuthFactor.\n",
        Some("AuthFactor relabelled.\n"),
    )
}

fn do_replace_auth_factor(printer: &Printer, cl: &CommandLine, client: Option<&DbusClient>) -> i32 {
    let mut req = ReplaceAuthFactorRequest::new();
    let Some(auth_session_id_hex) = get_auth_session_id(printer, cl) else {
        return 1;
    };
    req.auth_session_id = hex_string_to_bytes_lossy(auth_session_id_hex);
    let old_label = cl.get_switch_value_ascii(SWITCH_KEY_LABEL);
    if old_label.is_empty() {
        printer.print_human_output("No old auth factor label specified.\n");
        return 1;
    }
    req.auth_factor_label = old_label.to_string();
    let Some(auth_factor) = build_auth_factor(printer, cl, SWITCH_NEW_KEY_LABEL) else {
        return 1;
    };
    let Some(auth_input) = build_auth_input(printer, cl, client) else {
        return 1;
    };
    req.auth_factor = MessageField::some(auth_factor);
    req.auth_input = MessageField::some(auth_input);

    call_user_data_auth_simple::<_, ReplaceAuthFactorReply>(
        client,
        printer,
        "ReplaceAuthFactor",
        &req,
        "Failed to replace AuthFactor.\n",
        Some("AuthFactor updated.\n"),
    )
}

fn do_remove_auth_factor(printer: &Printer, cl: &CommandLine, client: Option<&DbusClient>) -> i32 {
    let mut req = RemoveAuthFactorRequest::new();
    let Some(auth_session_id_hex) = get_auth_session_id(printer, cl) else {
        return 1;
    };
    req.auth_session_id = hex_string_to_bytes_lossy(auth_session_id_hex);
    let label = cl.get_switch_value_ascii(SWITCH_KEY_LABEL);
    if label.is_empty() {
        printer.print_human_output("No auth factor label specified.\n");
        return 1;
    }
    req.auth_factor_label = label.to_string();

    call_user_data_auth_simple::<_, RemoveAuthFactorReply>(
        client,
        printer,
        "RemoveAuthFactor",
        &req,
        "Failed to remove AuthFactor.\n",
        Some("AuthFactor removed.\n"),
    )
}

fn do_list_auth_factors(printer: &Printer, cl: &CommandLine, client: Option<&DbusClient>) -> i32 {
    let mut req = ListAuthFactorsRequest::new();
    let Some(account_id) = build_account_id(printer, cl) else {
        return 1;
    };
    req.account_id = MessageField::some(account_id);
    call_user_data_auth_simple::<_, ListAuthFactorsReply>(
        client,
        printer,
        "ListAuthFactors",
        &req,
        "Failed to list auth factors.\n",
        None,
    )
}

fn do_get_auth_session_status(
    printer: &Printer,
    cl: &CommandLine,
    client: Option<&DbusClient>,
) -> i32 {
    let mut req = GetAuthSessionStatusRequest::new();
    let Some(auth_session_id_hex) = get_auth_session_id(printer, cl) else {
        return 1;
    };
    req.auth_session_id = hex_string_to_bytes_lossy(auth_session_id_hex);
    call_user_data_auth_simple::<_, GetAuthSessionStatusReply>(
        client,
        printer,
        "GetAuthSessionStatus",
        &req,
        "Failed to get auth session status.\n",
        None,
    )
}

fn do_reset_application_container(
    printer: &Printer,
    cl: &CommandLine,
    client: Option<&DbusClient>,
) -> i32 {
    let mut request = ResetApplicationContainerRequest::new();
    let Some(account_id) = build_account_id(printer, cl) else {
        return 1;
    };
    request.account_id = MessageField::some(account_id);
    request.application_name = cl
        .get_switch_value_ascii(SWITCH_APPLICATION_NAME)
        .to_string();
    call_user_data_auth_simple::<_, ResetApplicationContainerReply>(
        client,
        printer,
        "ResetApplicationContainer",
        &request,
        "Failed to reset application container.\n",
        None,
    )
}

fn do_prepare_auth_factor(printer: &Printer, cl: &CommandLine, client: Option<&DbusClient>) -> i32 {
    let mut request = PrepareAuthFactorRequest::new();
    let Some(auth_session_id_hex) = get_auth_session_id(printer, cl) else {
        return 1;
    };
    request.auth_session_id = hex_string_to_bytes_lossy(auth_session_id_hex);
    let Some(prepare_purpose) = get_prepare_purpose(printer, cl) else {
        return 1;
    };
    request.purpose = EnumOrUnknown::new(prepare_purpose);
    let Some(auth_factor_type) = get_auth_factor_type(printer, cl) else {
        return 1;
    };
    request.auth_factor_type = EnumOrUnknown::new(auth_factor_type);

    call_user_data_auth_simple::<_, PrepareAuthFactorReply>(
        client,
        printer,
        "PrepareAuthFactor",
        &request,
        "Failed to prepare auth factor.\n",
        None,
    )
}

fn do_prepare_recovery_auth_factor(
    printer: &Printer,
    cl: &CommandLine,
    client: Option<&DbusClient>,
) -> i32 {
    let mut req = PrepareAuthFactorRequest::new();
    let Some(auth_session_id_hex) = get_auth_session_id(printer, cl) else {
        return 1;
    };
    req.auth_session_id = hex_string_to_bytes_lossy(auth_session_id_hex);
    req.auth_factor_type = EnumOrUnknown::new(AuthFactorType::AUTH_FACTOR_TYPE_CRYPTOHOME_RECOVERY);
    req.purpose = EnumOrUnknown::new(AuthFactorPreparePurpose::PURPOSE_AUTHENTICATE_AUTH_FACTOR);
    let recovery_input = req
        .prepare_input
        .mut_or_insert_default()
        .mut_cryptohome_recovery_input();

    let key_label = cl.get_switch_value_ascii(SWITCH_KEY_LABEL);
    if key_label.is_empty() {
        printer.print_human_output("No auth factor label specified.\n");
        return 1;
    }
    recovery_input.auth_factor_label = key_label.to_string();

    let epoch_response_hex = cl.get_switch_value_ascii(SWITCH_RECOVERY_EPOCH_RESPONSE);
    if epoch_response_hex.is_empty() {
        printer.print_human_output("No epoch response specified.\n");
        return 1;
    }
    recovery_input.epoch_response = hex_string_to_bytes_lossy(epoch_response_hex);

    call_user_data_auth_simple::<_, PrepareAuthFactorReply>(
        client,
        printer,
        "PrepareAuthFactor",
        &req,
        "Failed to prepare recovery factor.\n",
        None,
    )
}

fn do_get_recovery_ids(printer: &Printer, cl: &CommandLine, client: Option<&DbusClient>) -> i32 {
    let mut req = GetAuthFactorExtendedInfoRequest::new();
    let Some(account_id) = build_account_id(printer, cl) else {
        return 1;
    };
    req.account_id = MessageField::some(account_id);
    req.auth_factor_label = cl.get_switch_value_ascii(SWITCH_KEY_LABEL).to_string();
    let mut req_extended_info = RecoveryExtendedInfoRequest::new();
    req_extended_info.max_depth = 5;
    req.set_recovery_info_request(req_extended_info);

    let Some(reply) = call_dbus_proto::<_, GetAuthFactorExtendedInfoReply>(
        client,
        printer,
        INTERFACE_USER_DATA_AUTH,
        "GetAuthFactorExtendedInfo",
        &req,
    ) else {
        return 1;
    };
    printer.print_reply_protobuf(reply.recovery_info_reply());
    0
}

fn do_is_pw_pk_establishment_blocked(printer: &Printer) -> i32 {
    if Path::new(PINWEAVER_PK_ESTABLISHMENT_BLOCKED_PATH).exists() {
        printer.print_human_output("true\n");
    } else {
        printer.print_human_output("false\n");
    }
    0
}

fn do_lock_factor_until_reboot(
    printer: &Printer,
    cl: &CommandLine,
    client: Option<&DbusClient>,
) -> i32 {
    let mut req = LockFactorUntilRebootRequest::new();
    let Some(auth_factor_type) = get_auth_factor_type(printer, cl) else {
        return 1;
    };
    req.auth_factor_type = EnumOrUnknown::new(auth_factor_type);
    call_user_data_auth_simple::<_, LockFactorUntilRebootReply>(
        client,
        printer,
        "LockFactorUntilReboot",
        &req,
        "LockFactorUntilReboot failed to create flag file.\n",
        Some("CryptohomeRecovery factor is locked.\n"),
    )
}

fn do_migrate_legacy_fingerprints(
    printer: &Printer,
    cl: &CommandLine,
    client: Option<&DbusClient>,
) -> i32 {
    let mut req = MigrateLegacyFingerprintsRequest::new();
    let Some(auth_session_id_hex) = get_auth_session_id(printer, cl) else {
        return 1;
    };
    req.auth_session_id = hex_string_to_bytes_lossy(auth_session_id_hex);
    match call_and_check_reply_print_on_success::<_, MigrateLegacyFingerprintsReply>(
        client,
        printer,
        INTERFACE_USER_DATA_AUTH,
        "MigrateLegacyFingerprints",
        &req,
        "Failed to migrate legacy fingerprints.\n",
    ) {
        Ok(_) => 0,
        Err(code) => code,
    }
}

fn do_get_vault_properties(
    printer: &Printer,
    cl: &CommandLine,
    client: Option<&DbusClient>,
) -> i32 {
    let mut req = GetVaultPropertiesRequest::new();
    let Some(account_id) = get_account_id(printer, cl) else {
        return 1;
    };
    req.username = account_id.to_string();
    match call_and_check_reply_print_on_success::<_, GetVaultPropertiesReply>(
        client,
        printer,
        INTERFACE_USER_DATA_AUTH,
        "GetVaultProperties",
        &req,
        "Failed to get vault properties.\n",
    ) {
        Ok(_) => 0,
        Err(code) => code,
    }
}

pub fn run_action(
    action: &str,
    cl: &CommandLine,
    printer: &Printer,
    client: Option<&DbusClient>,
) -> i32 {
    match action {
        "remove" => do_remove(printer, cl, client),
        "unmount" => do_unmount(printer, client),
        "is_mounted" => do_is_mounted(printer, cl, client),
        "obfuscate_user" => do_obfuscate_user(printer, cl, client),
        "get_system_salt" => do_get_system_salt(printer, cl, client),
        "dump_keyset" => do_dump_keyset(printer, cl, client),
        "dump_last_activity" => do_dump_last_activity(printer),
        "set_current_user_old" => do_set_current_user_old(printer, client),
        "pkcs11_get_user_token_info" => do_pkcs11_get_user_token_info(printer, cl, client),
        "pkcs11_get_system_token_info" => do_pkcs11_get_system_token_info(printer, client),
        "pkcs11_is_user_token_ok" => do_pkcs11_is_user_token_ok(printer),
        "pkcs11_terminate" => do_pkcs11_terminate(printer, cl, client),
        "pkcs11_restore_tpm_tokens" => do_pkcs11_restore_tpm_tokens(printer, client),
        "get_login_status" => do_get_login_status(printer, client),
        "migrate_to_dircrypto" => do_migrate_to_dircrypto(printer, cl, client),
        "needs_dircrypto_migration" => do_needs_dircrypto_migration(printer, cl, client),
        "get_supported_key_policies" => do_get_supported_key_policies(printer, client),
        "get_account_disk_usage" => do_get_account_disk_usage(printer, cl, client),
        "lock_to_single_user_mount_until_reboot" => {
            do_lock_to_single_user_mount_until_reboot(printer, cl, client)
        }
        "get_rsu_device_id" => do_get_rsu_device_id(printer, client),
        "start_auth_session" => do_start_auth_session(printer, cl, client),
        "invalidate_auth_session" => do_invalidate_auth_session(printer, cl, client),
        "extend_auth_session" => do_extend_auth_session(printer, cl, client),
        "create_persistent_user" => do_create_persistent_user(printer, cl, client),
        "prepare_guest_vault" => do_prepare_guest_vault(printer, client),
        "prepare_ephemeral_vault" => do_prepare_ephemeral_vault(printer, cl, client),
        "prepare_persistent_vault" => do_prepare_persistent_vault(printer, cl, client),
        "prepare_vault_for_migration" => do_prepare_vault_for_migration(printer, cl, client),
        "add_auth_factor" => do_add_auth_factor(printer, cl, client),
        "authenticate_auth_factor" => do_authenticate_auth_factor(printer, cl, client),
        "authenticate_with_status_update" => {
            do_action_authenticate_with_status_update(printer, cl, client)
        }
        "start_auth_session_with_status_update" => {
            start_auth_session_with_status_update(printer, cl, client)
        }
        "fetch_status_update" => do_fetch_status_update(printer, cl, client),
        "update_auth_factor" => do_update_auth_factor(printer, cl, client),
        "relabel_auth_factor" => do_relabel_auth_factor(printer, cl, client),
        "replace_auth_factor" => do_replace_auth_factor(printer, cl, client),
        "remove_auth_factor" => do_remove_auth_factor(printer, cl, client),
        "list_auth_factors" => do_list_auth_factors(printer, cl, client),
        "get_auth_session_status" => do_get_auth_session_status(printer, cl, client),
        "reset_application_container" => do_reset_application_container(printer, cl, client),
        "prepare_auth_factor" => do_prepare_auth_factor(printer, cl, client),
        "terminate_auth_factor" => do_terminate_auth_factor(printer, cl, client),
        "prepare_and_add_auth_factor" => do_prepare_add_terminate(printer, cl, client),
        "prepare_and_authenticate_auth_factor" => {
            do_prepare_authenticate_terminate(printer, cl, client)
        }
        "prepare_recovery_auth_factor" => do_prepare_recovery_auth_factor(printer, cl, client),
        "get_recovery_ids" => do_get_recovery_ids(printer, cl, client),
        "is_pw_pk_establishment_blocked" => do_is_pw_pk_establishment_blocked(printer),
        "lock_factor_until_reboot" => do_lock_factor_until_reboot(printer, cl, client),
        "migrate_legacy_fingerprints" => do_migrate_legacy_fingerprints(printer, cl, client),
        "get_vault_properties" => do_get_vault_properties(printer, cl, client),
        _ => {
            printer.print_human_output("Unknown action or no action given.  Available actions:\n");
            for a in ACTIONS {
                printer.print_human_output(&format!("  --action={}\n", a));
            }
            0
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::printer::tests::make_test_printer;
    use crate::printer::OutputFormat;

    #[test]
    fn test_parsed_vault_keyset_and_timestamp() {
        let mut vk = SerializedVaultKeyset::new();
        vk.set_flags(Flags::TPM_WRAPPED as i32 | Flags::PCR_BOUND as i32);
        vk.set_salt(vec![0xaa, 0xbb]);
        vk.set_wrapped_keyset(vec![0xcc, 0xdd]);
        vk.set_tpm_key(vec![0x11]);
        vk.set_tpm_public_key_hash(vec![0x22]);
        vk.set_password_rounds(12345);
        vk.set_extended_tpm_key(vec![0x33]);
        let buf = vk.write_to_bytes().unwrap();

        let parsed =
            SerializedVaultKeyset::parse_from_bytes(&buf).expect("valid SerializedVaultKeyset");
        assert_eq!(parsed.flags(), 33);
        assert_eq!(parsed.salt(), &[0xaa, 0xbb]);
        assert_eq!(parsed.wrapped_keyset(), &[0xcc, 0xdd]);
        assert_eq!(parsed.tpm_key(), &[0x11]);
        assert_eq!(parsed.tpm_public_key_hash(), &[0x22]);
        assert_eq!(parsed.password_rounds(), 12345);
        assert_eq!(parsed.extended_tpm_key(), &[0x33]);

        let mut ts = Timestamp::new();
        ts.set_timestamp(13_300_000_000);
        let ts_buf = ts.write_to_bytes().unwrap();
        let parsed_ts = Timestamp::parse_from_bytes(&ts_buf).expect("valid Timestamp");
        assert_eq!(parsed_ts.timestamp(), 13_300_000_000);
    }

    #[test]
    fn test_run_action_unknown_and_missing_user() {
        let (printer, out_buf, _) = make_test_printer(OutputFormat::Default);
        let cl = CommandLine::parse(["--action=nonexistent"]);
        let code = run_action("nonexistent", &cl, &printer, None);
        assert_eq!(code, 0);
        let out_str = String::from_utf8(out_buf.into_vec()).unwrap();
        assert!(out_str.starts_with("Unknown action or no action given.  Available actions:\n"));

        let (printer2, out_buf2, _) = make_test_printer(OutputFormat::Default);
        let cl2 = CommandLine::parse(["--action=remove"]);
        let code2 = run_action("remove", &cl2, &printer2, None);
        assert_eq!(code2, 1);
        assert_eq!(
            String::from_utf8(out_buf2.into_vec()).unwrap(),
            "No user specified (--user=<account_id>)\n"
        );
    }

    #[test]
    fn test_handle_prepare_progress_signal_add() {
        let mut called = 0;
        let make_add_progress = |factor_type: AuthFactorType,
                                 scan: FingerprintScanResult,
                                 done: bool| {
            let mut prog = PrepareAuthFactorProgress::new();
            prog.purpose = EnumOrUnknown::new(AuthFactorPreparePurpose::PURPOSE_ADD_AUTH_FACTOR);
            let add = prog.mut_add_progress();
            add.auth_factor_type = EnumOrUnknown::new(factor_type);
            let bio = add.mut_biometrics_progress();
            bio.scan_result
                .mut_or_insert_default()
                .set_fingerprint_result(scan);
            bio.done = done;
            prog
        };

        // Purpose mismatch.
        let (printer, out, _) = make_test_printer(OutputFormat::Default);
        let mut wrong_purpose = PrepareAuthFactorProgress::new();
        wrong_purpose.purpose =
            EnumOrUnknown::new(AuthFactorPreparePurpose::PURPOSE_AUTHENTICATE_AUTH_FACTOR);
        assert_eq!(
            handle_prepare_progress_signal(
                &printer,
                &wrong_purpose,
                AuthFactorPreparePurpose::PURPOSE_ADD_AUTH_FACTOR,
                AuthFactorType::AUTH_FACTOR_TYPE_FINGERPRINT,
                &mut || {
                    called += 1;
                    (true, 0)
                },
            ),
            Some(1)
        );
        assert_eq!(
            String::from_utf8(out.into_vec()).unwrap(),
            "Mismatched purpose.\n"
        );
        assert_eq!(called, 0);

        // Mismatched auth factor type.
        let (printer, out, _) = make_test_printer(OutputFormat::Default);
        let prog = make_add_progress(
            AuthFactorType::AUTH_FACTOR_TYPE_PIN,
            FingerprintScanResult::FINGERPRINT_SCAN_RESULT_SUCCESS,
            false,
        );
        assert_eq!(
            handle_prepare_progress_signal(
                &printer,
                &prog,
                AuthFactorPreparePurpose::PURPOSE_ADD_AUTH_FACTOR,
                AuthFactorType::AUTH_FACTOR_TYPE_FINGERPRINT,
                &mut || (true, 0),
            ),
            Some(1)
        );
        assert_eq!(
            String::from_utf8(out.into_vec()).unwrap(),
            "Mismatched auth factor type.\n"
        );

        // Non-fingerprint factor type.
        let (printer, out, _) = make_test_printer(OutputFormat::Default);
        let prog = make_add_progress(
            AuthFactorType::AUTH_FACTOR_TYPE_PIN,
            FingerprintScanResult::FINGERPRINT_SCAN_RESULT_SUCCESS,
            false,
        );
        assert_eq!(
            handle_prepare_progress_signal(
                &printer,
                &prog,
                AuthFactorPreparePurpose::PURPOSE_ADD_AUTH_FACTOR,
                AuthFactorType::AUTH_FACTOR_TYPE_PIN,
                &mut || (true, 0),
            ),
            Some(1)
        );
        assert_eq!(
            String::from_utf8(out.into_vec()).unwrap(),
            "Invalid auth factor type for PrepareAuthFactorForAdd.\n"
        );

        // Intermediate scan (done == false): continue watching without calling on_success.
        let (printer, _, _) = make_test_printer(OutputFormat::Default);
        let prog = make_add_progress(
            AuthFactorType::AUTH_FACTOR_TYPE_FINGERPRINT,
            FingerprintScanResult::FINGERPRINT_SCAN_RESULT_PARTIAL,
            false,
        );
        assert_eq!(
            handle_prepare_progress_signal(
                &printer,
                &prog,
                AuthFactorPreparePurpose::PURPOSE_ADD_AUTH_FACTOR,
                AuthFactorType::AUTH_FACTOR_TYPE_FINGERPRINT,
                &mut || {
                    called += 1;
                    (true, 0)
                },
            ),
            None
        );
        assert_eq!(called, 0);

        // Fatal error terminates immediately.
        let (printer, out, _) = make_test_printer(OutputFormat::Default);
        let prog = make_add_progress(
            AuthFactorType::AUTH_FACTOR_TYPE_FINGERPRINT,
            FingerprintScanResult::FINGERPRINT_SCAN_RESULT_FATAL_ERROR,
            true,
        );
        assert_eq!(
            handle_prepare_progress_signal(
                &printer,
                &prog,
                AuthFactorPreparePurpose::PURPOSE_ADD_AUTH_FACTOR,
                AuthFactorType::AUTH_FACTOR_TYPE_FINGERPRINT,
                &mut || {
                    called += 1;
                    (true, 0)
                },
            ),
            Some(1)
        );
        assert!(String::from_utf8(out.into_vec())
            .unwrap()
            .ends_with("Session failed.\n"));
        assert_eq!(called, 0);

        // Completed scan calls on_success and returns its code when quit == true.
        let (printer, _, _) = make_test_printer(OutputFormat::Default);
        let prog = make_add_progress(
            AuthFactorType::AUTH_FACTOR_TYPE_FINGERPRINT,
            FingerprintScanResult::FINGERPRINT_SCAN_RESULT_SUCCESS,
            true,
        );
        assert_eq!(
            handle_prepare_progress_signal(
                &printer,
                &prog,
                AuthFactorPreparePurpose::PURPOSE_ADD_AUTH_FACTOR,
                AuthFactorType::AUTH_FACTOR_TYPE_FINGERPRINT,
                &mut || {
                    called += 1;
                    (true, 0)
                },
            ),
            Some(0)
        );
        assert_eq!(called, 1);
    }

    #[test]
    fn test_handle_prepare_progress_signal_auth_and_unrecognized() {
        let make_auth_progress = |scan: FingerprintScanResult| {
            let mut prog = PrepareAuthFactorProgress::new();
            prog.purpose =
                EnumOrUnknown::new(AuthFactorPreparePurpose::PURPOSE_AUTHENTICATE_AUTH_FACTOR);
            let auth = prog.mut_auth_progress();
            auth.auth_factor_type =
                EnumOrUnknown::new(AuthFactorType::AUTH_FACTOR_TYPE_FINGERPRINT);
            auth.mut_biometrics_progress()
                .scan_result
                .mut_or_insert_default()
                .set_fingerprint_result(scan);
            prog
        };

        // Non-success scan terminates session.
        let (printer, out, _) = make_test_printer(OutputFormat::Default);
        let fail_prog =
            make_auth_progress(FingerprintScanResult::FINGERPRINT_SCAN_RESULT_INSUFFICIENT);
        assert_eq!(
            handle_prepare_progress_signal(
                &printer,
                &fail_prog,
                AuthFactorPreparePurpose::PURPOSE_AUTHENTICATE_AUTH_FACTOR,
                AuthFactorType::AUTH_FACTOR_TYPE_FINGERPRINT,
                &mut || (true, 0),
            ),
            Some(1)
        );
        assert!(String::from_utf8(out.into_vec())
            .unwrap()
            .ends_with("Session failed.\n"));

        // Retryable auth failure (quit == false) continues watching; next success exits.
        let (printer, _, _) = make_test_printer(OutputFormat::Default);
        let ok_prog = make_auth_progress(FingerprintScanResult::FINGERPRINT_SCAN_RESULT_SUCCESS);
        let mut attempts = 0;
        let mut on_success = || {
            attempts += 1;
            if attempts == 1 {
                (false, 42)
            } else {
                (true, 0)
            }
        };
        assert_eq!(
            handle_prepare_progress_signal(
                &printer,
                &ok_prog,
                AuthFactorPreparePurpose::PURPOSE_AUTHENTICATE_AUTH_FACTOR,
                AuthFactorType::AUTH_FACTOR_TYPE_FINGERPRINT,
                &mut on_success,
            ),
            None
        );
        assert_eq!(
            handle_prepare_progress_signal(
                &printer,
                &ok_prog,
                AuthFactorPreparePurpose::PURPOSE_AUTHENTICATE_AUTH_FACTOR,
                AuthFactorType::AUTH_FACTOR_TYPE_FINGERPRINT,
                &mut on_success,
            ),
            Some(0)
        );
        assert_eq!(attempts, 2);

        // Unrecognized prepare purpose.
        let (printer, out, _) = make_test_printer(OutputFormat::Default);
        let prog = PrepareAuthFactorProgress::new();
        assert_eq!(
            handle_prepare_progress_signal(
                &printer,
                &prog,
                AuthFactorPreparePurpose::PURPOSE_UNSPECIFIED,
                AuthFactorType::AUTH_FACTOR_TYPE_FINGERPRINT,
                &mut || (true, 0),
            ),
            Some(1)
        );
        assert_eq!(
            String::from_utf8(out.into_vec()).unwrap(),
            "Unrecognized prepare purpose.\n"
        );
    }

    #[test]
    fn test_extend_auth_session_and_authenticate_validation() {
        let (printer, out, _) = make_test_printer(OutputFormat::Default);
        let cl_bad = CommandLine::parse(["--auth_session_id=aa", "--extension_duration=abc"]);
        assert_eq!(do_extend_auth_session(&printer, &cl_bad, None), 1);
        assert!(String::from_utf8(out.into_vec())
            .unwrap()
            .contains("not a valid duration"));

        let (printer, out, _) = make_test_printer(OutputFormat::Default);
        let cl_neg = CommandLine::parse(["--auth_session_id=aa", "--extension_duration=-5"]);
        assert_eq!(do_extend_auth_session(&printer, &cl_neg, None), 1);
        assert!(String::from_utf8(out.into_vec())
            .unwrap()
            .contains("negative value"));

        let (printer, out, _) = make_test_printer(OutputFormat::Default);
        let cl_default = CommandLine::parse(["--auth_session_id=aa"]);
        assert_eq!(do_extend_auth_session(&printer, &cl_default, None), 1);
        assert!(String::from_utf8(out.into_vec())
            .unwrap()
            .starts_with("Extension duration not specified, using default of 60 seconds\n"));

        for args in [
            vec!["--auth_session_id=aa"],
            vec!["--auth_session_id=aa", "--key_label=a", "--key_labels=a,b"],
        ] {
            let (printer, out, _) = make_test_printer(OutputFormat::Default);
            let cl = CommandLine::parse(args);
            assert_eq!(do_authenticate_auth_factor(&printer, &cl, None), 1);
            assert_eq!(
                String::from_utf8(out.into_vec()).unwrap(),
                "Exactly one of `key_label` and `key_labels` should be specified.\n"
            );
        }
    }

    #[test]
    fn test_print_vault_keyset_formatting_and_quirks() {
        // Flag bits require corresponding key fields; tpm_public_key_hash copies up to
        // tpm_key.len() bytes and zero-pads the rest (matching C++ cryptohome.cc).
        let mut vk = SerializedVaultKeyset::new();
        vk.set_flags(
            Flags::TPM_WRAPPED as i32 | Flags::PCR_BOUND as i32 | Flags::SCRYPT_WRAPPED as i32,
        );
        vk.set_salt(vec![0xaa, 0xbb]);
        vk.set_wrapped_keyset(vec![0xcc]);
        vk.set_tpm_key(vec![0x11, 0x22]);
        vk.set_extended_tpm_key(vec![0x33]);
        vk.set_tpm_public_key_hash(vec![0xde, 0xad, 0xbe, 0xef]);
        vk.set_password_rounds(5000);

        let (printer, out, _) = make_test_printer(OutputFormat::Default);
        print_vault_keyset(&printer, "/home/.shadow/abc/master.0", &vk);
        assert_eq!(
            String::from_utf8(out.into_vec()).unwrap(),
            concat!(
                "For keyset: /home/.shadow/abc/master.0\n",
                "  Flags:\n",
                "    TPM_WRAPPED\n",
                "    PCR_BOUND\n",
                "    SCRYPT_WRAPPED\n",
                "  Salt:\n",
                "    aabb\n",
                "  Wrapped (Encrypted) Keyset:\n",
                "    cc\n",
                "  TPM-Bound (Encrypted) Vault Encryption Key:\n",
                "    1122\n",
                "  TPM-Bound (Encrypted) Vault Encryption Key, PCR extended:\n",
                "    33\n",
                "  TPM Public Key Hash:\n",
                "    dead0000\n",
                "  Password rounds:\n",
                "    5000\n",
            )
        );

        // Without tpm_key/extended_tpm_key, TPM_WRAPPED and PCR_BOUND must not print.
        let mut vk_no_tpm = SerializedVaultKeyset::new();
        vk_no_tpm.set_flags(Flags::TPM_WRAPPED as i32 | Flags::PCR_BOUND as i32);
        let (printer, out, _) = make_test_printer(OutputFormat::Default);
        print_vault_keyset(&printer, "/path", &vk_no_tpm);
        let rendered = String::from_utf8(out.into_vec()).unwrap();
        assert!(!rendered.contains("TPM_WRAPPED"));
        assert!(!rendered.contains("PCR_BOUND"));
    }

    #[test]
    fn test_dump_last_activity_in_dir() {
        struct TempDir(std::path::PathBuf);
        impl Drop for TempDir {
            fn drop(&mut self) {
                let _ = fs::remove_dir_all(&self.0);
            }
        }

        let base = std::env::temp_dir().join(format!(
            "cryptohome_cli_activity_test_{}",
            std::process::id()
        ));
        let _ = fs::remove_dir_all(&base);
        fs::create_dir_all(&base).unwrap();
        let temp = TempDir(base);

        let user_ok = "0123456789abcdef0123456789abcdef01234567";
        let user_missing_ts = "abcdef0123456789abcdef0123456789abcdef01";
        let user_corrupt_ts = "fedcba9876543210fedcba9876543210fedcba98";
        fs::create_dir(temp.0.join(user_ok)).unwrap();
        fs::create_dir(temp.0.join(user_missing_ts)).unwrap();
        fs::create_dir(temp.0.join(user_corrupt_ts)).unwrap();
        fs::create_dir(temp.0.join("not_a_sanitized_dir")).unwrap();
        fs::write(
            temp.0.join("1111111111111111111111111111111111111111"),
            b"regular file ignored",
        )
        .unwrap();

        let now_sec: i64 = 1_700_000_000;
        let mut ts = Timestamp::new();
        ts.set_timestamp(WINDOWS_TO_UNIX_EPOCH_SECONDS + (now_sec - 5 * 86_400));
        fs::write(
            temp.0.join(user_ok).join("timestamp"),
            ts.write_to_bytes().unwrap(),
        )
        .unwrap();
        fs::write(
            temp.0.join(user_corrupt_ts).join("timestamp"),
            [0xff, 0xff, 0xff],
        )
        .unwrap();

        let (printer, out, _) = make_test_printer(OutputFormat::Default);
        assert_eq!(dump_last_activity_in_dir(&printer, &temp.0, now_sec), 0);
        let rendered = String::from_utf8(out.into_vec()).unwrap();
        let expected = format!(
            concat!(
                "{}   5\n",
                "Couldn't load timestamp contents: {}.\n",
                "Couldn't parse timestamp contents: {}.\n",
            ),
            user_ok,
            temp.0.join(user_missing_ts).join("timestamp").display(),
            temp.0.join(user_corrupt_ts).join("timestamp").display(),
        );
        assert_eq!(rendered, expected);

        let (printer, _, _) = make_test_printer(OutputFormat::Default);
        assert_eq!(
            dump_last_activity_in_dir(&printer, &temp.0.join("does_not_exist"), now_sec),
            1
        );
    }
}
