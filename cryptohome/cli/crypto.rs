// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

use std::fs;

const DEFAULT_LEGACY_SYSTEM_SALT_PATH: &str = "/home/.shadow/salt";
const DEFAULT_SYSTEM_SALT_PATH: &str = "/var/lib/system_salt";

/// Equivalent to `brillo::cryptohome::home::EnsureSystemSaltIsLoaded` and `GetSystemSalt`.
/// Tries reading `/home/.shadow/salt`, then `/var/lib/system_salt`.
/// Returns the raw salt bytes if found and non-empty.
pub fn load_system_salt_from_disk() -> Option<Vec<u8>> {
    for p in [DEFAULT_LEGACY_SYSTEM_SALT_PATH, DEFAULT_SYSTEM_SALT_PATH] {
        if let Ok(data) = fs::read(p) {
            if !data.is_empty() {
                return Some(data);
            }
        }
    }
    None
}

/// Equivalent to `brillo::cryptohome::home::IsSanitizedUserName(sanitized)`.
pub fn is_sanitized_user_name(sanitized: &str) -> bool {
    sanitized.len() == 40 && sanitized.bytes().all(|b| b.is_ascii_hexdigit())
}

/// Equivalent to `brillo::cryptohome::home::SanitizeUserNameWithSalt(username, salt)`.
pub fn sanitize_user_name_with_salt(username: &str, salt: &[u8]) -> String {
    let lower = username.to_ascii_lowercase();
    let mut hasher = openssl::sha::Sha1::new();
    hasher.update(salt);
    hasher.update(lower.as_bytes());
    let digest = hasher.finish();
    hex::encode(digest)
}

/// Equivalent to `cryptohome::Crypto::PasswordToPasskey(password, salt)`.
pub fn password_to_passkey(password: &str, salt: &[u8]) -> String {
    let ascii_salt = hex::encode(salt);
    let mut hasher = openssl::sha::Sha256::new();
    hasher.update(ascii_salt.as_bytes());
    hasher.update(password.as_bytes());
    let digest = hasher.finish();
    hex::encode(&digest[0..16])
}

/// Equivalent to `base::HexStringToString(input, &output)`.
/// Note: in libchrome `base::HexStringToString`, an empty string returns `false`!
pub fn hex_string_to_bytes(hex_str: &str) -> Option<Vec<u8>> {
    if hex_str.is_empty() {
        return None;
    }
    hex::decode(hex_str.as_bytes()).ok()
}

/// Equivalent to `base::HexStringToString` when the return value is ignored
/// (leaves output empty on failure).
pub fn hex_string_to_bytes_lossy(hex_str: &str) -> Vec<u8> {
    hex_string_to_bytes(hex_str).unwrap_or_default()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_sanitize_user_name_with_salt() {
        let salt = b"0123456789abcdef";
        let sanitized = sanitize_user_name_with_salt("TestUser@example.com", salt);
        assert_eq!(sanitized.len(), 40);
        assert!(is_sanitized_user_name(&sanitized));
        assert_eq!(
            sanitized,
            sanitize_user_name_with_salt("testuser@example.com", salt)
        );
    }

    #[test]
    fn test_password_to_passkey() {
        let salt = b"\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0a\x0b\x0c\x0d\x0e\x0f\x10";
        let passkey = password_to_passkey("secret123", salt);
        assert_eq!(passkey.len(), 32);
        let digest = openssl::sha::sha256(b"0102030405060708090a0b0c0d0e0f10secret123");
        assert_eq!(passkey, hex::encode(&digest[0..16]));
    }

    #[test]
    fn test_hex_string_to_bytes() {
        assert_eq!(hex_string_to_bytes(""), None);
        assert_eq!(hex_string_to_bytes("0a1B"), Some(vec![0x0a, 0x1b]));
        assert_eq!(hex_string_to_bytes("xyz"), None);
    }
}
