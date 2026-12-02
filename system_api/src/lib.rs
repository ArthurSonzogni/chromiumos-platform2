// Copyright 2019 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Imports the Rust D-Bus bindings and protobuf definitions for system_api.

include!("bindings/include_modules.rs");
include!("protos/include_protos.rs");
#[cfg(feature = "proto_print")]
include!("protos/proto_print.rs");

#[cfg(all(test, feature = "proto_print"))]
mod proto_print_tests {
    use proto_print::ProtoDebugPrint;
    use protobuf::EnumOrUnknown;

    use crate::apps::MimeTypes;
    use crate::auth_factor::{AuthFactor, AuthFactorType, SmartCardMetadata};
    use crate::key::{key_data, KeyData};
    use crate::rpc::AccountIdentifier;
    use crate::UserDataAuth::{
        ExtendAuthSessionReply, GetAccountDiskUsageReply, GetLoginStatusReply, ListAuthFactorsReply,
    };

    #[test]
    fn test_account_identifier_debug_print() {
        let mut id = AccountIdentifier::new();
        assert_eq!(
            id.get_proto_debug_string(),
            "[cryptohome.AccountIdentifier] {\n}"
        );
        id.set_account_id("user@example.com".to_string());
        assert_eq!(
            id.get_proto_debug_string(),
            "[cryptohome.AccountIdentifier] {\n  account_id: user@example.com\n}"
        );
    }

    #[test]
    fn test_auth_factor_oneof_and_bytes_debug_print() {
        let mut af = AuthFactor::new();
        af.type_ = EnumOrUnknown::new(AuthFactorType::AUTH_FACTOR_TYPE_SMART_CARD);
        af.label = "my-smart-card".to_string();
        let mut sc_meta = SmartCardMetadata::new();
        sc_meta.public_key_spki_der = vec![0x01, 0xab, 0xff];
        af.set_smart_card_metadata(sc_meta);

        let expected = concat!(
            "[user_data_auth.AuthFactor] {\n",
            "  type: AUTH_FACTOR_TYPE_SMART_CARD\n",
            "  label: my-smart-card\n",
            "  smart_card_metadata: [user_data_auth.SmartCardMetadata] {\n",
            "    public_key_spki_der: 01ABFF\n",
            "  }\n",
            "}",
        );
        assert_eq!(af.get_proto_debug_string(), expected);
    }

    #[test]
    fn test_key_data_optional_fields_debug_print() {
        let mut kd = KeyData::new();
        kd.set_type(key_data::KeyType::KEY_TYPE_PASSWORD);
        kd.set_label("gaia".to_string());
        kd.set_revision(42);
        let expected = concat!(
            "[cryptohome.KeyData] {\n",
            "  type: KeyData_KeyType_KEY_TYPE_PASSWORD\n",
            "  label: gaia\n",
            "  revision: 42\n",
            "  challenge_response_key: {}\n",
            "}",
        );
        assert_eq!(kd.get_proto_debug_string(), expected);
    }

    #[test]
    fn test_scalars_repeated_and_unknown_enum_debug_print() {
        let mut reply = GetLoginStatusReply::new();
        reply.error = EnumOrUnknown::from_i32(999_999);
        reply.owner_user_exists = true;
        reply.is_locked_to_single_user = false;
        assert_eq!(
            reply.get_proto_debug_string(),
            concat!(
                "[user_data_auth.GetLoginStatusReply] {\n",
                "  error: <unknown>\n",
                "  owner_user_exists: true\n",
                "  is_locked_to_single_user: false\n",
                "}",
            )
        );

        let mut disk_reply = GetAccountDiskUsageReply::new();
        disk_reply.size = 1024;
        assert_eq!(
            disk_reply.get_proto_debug_string(),
            concat!(
                "[user_data_auth.GetAccountDiskUsageReply] {\n",
                "  error: CRYPTOHOME_ERROR_NOT_SET\n",
                "  size: 1024\n",
                "}",
            )
        );

        let mut session = ExtendAuthSessionReply::new();
        session.seconds_left = Some(0x1a2b);
        assert_eq!(
            session.get_proto_debug_string(),
            concat!(
                "[user_data_auth.ExtendAuthSessionReply] {\n",
                "  error: CRYPTOHOME_ERROR_NOT_SET\n",
                "  seconds_left: 6699 (0x00001A2B)\n",
                "}",
            )
        );

        let mut list = ListAuthFactorsReply::new();
        list.supported_auth_factors = vec![
            EnumOrUnknown::new(AuthFactorType::AUTH_FACTOR_TYPE_PASSWORD),
            EnumOrUnknown::new(AuthFactorType::AUTH_FACTOR_TYPE_PIN),
        ];
        assert_eq!(
            list.get_proto_debug_string(),
            concat!(
                "[user_data_auth.ListAuthFactorsReply] {\n",
                "  error: CRYPTOHOME_ERROR_NOT_SET\n",
                "  configured_auth_factors: {}\n",
                "  configured_auth_factors_with_status: {}\n",
                "  supported_auth_factors: {\n",
                "    AUTH_FACTOR_TYPE_PASSWORD,\n",
                "    AUTH_FACTOR_TYPE_PIN\n",
                "  }\n",
                "  auth_intents_for_types: {}\n",
                "}",
            )
        );
    }

    #[test]
    fn test_map_field_debug_print() {
        let mut mime = MimeTypes::new();
        mime.mime_type_mappings
            .insert("b".to_string(), "text/b".to_string());
        mime.mime_type_mappings
            .insert("a".to_string(), "text/a".to_string());
        let rendered = mime.get_proto_debug_string();
        assert!(rendered.contains("  mime_type_mappings: {\n    a: text/a,\n    b: text/b\n  }\n"));
    }
}
