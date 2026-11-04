// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

use std::borrow::Cow;
use std::collections::HashSet;
use std::fmt::Write as _;
use std::fs;
use std::path::Path;

use protobuf::descriptor::field_descriptor_proto::{Label, Type};
use protobuf::descriptor::{DescriptorProto, EnumDescriptorProto};
use protobuf_parse::{camel_case, snake_case, Parser};

const DBUS_PROTOS: &[(&str, &str)] = &[
    ("auth_factor", "auth_factor.proto"),
    ("fido", "fido.proto"),
    ("recoverable_key_store", "recoverable_key_store.proto"),
    ("key", "key.proto"),
    ("rpc", "rpc.proto"),
    ("UserDataAuth", "UserDataAuth.proto"),
];

const RUST_KEYWORDS: &[&str] = &[
    "_", "abstract", "alignof", "as", "async", "await", "become", "box", "break", "const",
    "continue", "crate", "do", "dyn", "else", "enum", "extern", "false", "final", "fn", "for",
    "if", "impl", "in", "let", "loop", "macro", "match", "mod", "move", "mut", "offsetof",
    "override", "priv", "proc", "pub", "pure", "ref", "return", "Self", "self", "sizeof", "static",
    "struct", "super", "trait", "true", "type", "typeof", "unsafe", "unsized", "use", "virtual",
    "where", "while", "yield",
];

fn escape_rust_ident(s: &str) -> Cow<'_, str> {
    if RUST_KEYWORDS.contains(&s) {
        Cow::Owned(format!("{}_", s))
    } else {
        Cow::Borrowed(s)
    }
}

fn capitalize(s: &str) -> String {
    let mut chars = s.chars();
    match chars.next() {
        None => String::new(),
        Some(first) => first.to_uppercase().collect::<String>() + chars.as_str(),
    }
}

fn write_value_format(out: &mut String, field_type: Type, field_name: &str, indent_expr: &str) {
    match field_type {
        Type::TYPE_BOOL => {
            writeln!(
                out,
                "            out.push_str(if *v {{ \"true\" }} else {{ \"false\" }});"
            )
            .unwrap();
        }
        Type::TYPE_INT32
        | Type::TYPE_SINT32
        | Type::TYPE_SFIXED32
        | Type::TYPE_INT64
        | Type::TYPE_SINT64
        | Type::TYPE_SFIXED64
        | Type::TYPE_FLOAT
        | Type::TYPE_DOUBLE => {
            writeln!(out, "            write!(out, \"{{}}\", v).unwrap();").unwrap();
        }
        Type::TYPE_UINT32 | Type::TYPE_FIXED32 => {
            writeln!(
                out,
                "            write!(out, \"{{}} (0x{{:08X}})\", v, v).unwrap();"
            )
            .unwrap();
        }
        Type::TYPE_UINT64 | Type::TYPE_FIXED64 => {
            writeln!(
                out,
                "            write!(out, \"{{}} (0x{{:016X}})\", v, v).unwrap();"
            )
            .unwrap();
        }
        Type::TYPE_STRING => {
            writeln!(out, "            out.push_str(v);").unwrap();
        }
        Type::TYPE_BYTES => {
            writeln!(out, "            out.push_str(&hex::encode_upper(v));").unwrap();
        }
        Type::TYPE_ENUM | Type::TYPE_MESSAGE => {
            writeln!(out, "            v.fmt_proto_debug(out, {});", indent_expr).unwrap();
        }
        Type::TYPE_GROUP => {
            panic!("unsupported protobuf group field: {}", field_name);
        }
    }
}

struct FileGenerator<'a> {
    out: &'a mut String,
    package: &'a str,
    is_proto2: bool,
    msg_ancestors: Vec<&'a str>,
}

impl<'a> FileGenerator<'a> {
    fn generate_enum_printer(&mut self, mod_prefix: &str, enum_proto: &EnumDescriptorProto) {
        let rust_enum_path = format!("{}::{}", mod_prefix, escape_rust_ident(enum_proto.name()));
        writeln!(self.out, "impl ProtoDebugPrint for {} {{", rust_enum_path).unwrap();
        writeln!(
            self.out,
            "    fn fmt_proto_debug(&self, out: &mut String, _indent: usize) {{"
        )
        .unwrap();
        writeln!(self.out, "        out.push_str(match *self {{").unwrap();
        let mut seen_numbers = HashSet::new();
        for val in &enum_proto.value {
            if !seen_numbers.insert(val.number()) {
                continue;
            }
            let variant_ident = escape_rust_ident(val.name());
            let label: Cow<'_, str> = if self.msg_ancestors.is_empty() {
                Cow::Borrowed(val.name())
            } else {
                Cow::Owned(format!(
                    "{}_{}_{}",
                    self.msg_ancestors.join("_"),
                    enum_proto.name(),
                    val.name()
                ))
            };
            writeln!(
                self.out,
                "            Self::{} => {:?},",
                variant_ident, label
            )
            .unwrap();
        }
        writeln!(self.out, "        }});").unwrap();
        writeln!(self.out, "    }}").unwrap();
        writeln!(self.out, "}}\n").unwrap();
    }

    fn generate_message_printer(&mut self, mod_prefix: &str, msg: &'a DescriptorProto) {
        if msg.options.map_entry() {
            return;
        }

        let nested_mod = format!(
            "{}::{}",
            mod_prefix,
            escape_rust_ident(&snake_case(msg.name()))
        );
        self.msg_ancestors.push(msg.name());

        for nested_enum in &msg.enum_type {
            self.generate_enum_printer(&nested_mod, nested_enum);
        }
        for nested_msg in &msg.nested_type {
            self.generate_message_printer(&nested_mod, nested_msg);
        }

        let rel_proto_name = self.msg_ancestors.join(".");
        let full_proto_name = if self.package.is_empty() {
            rel_proto_name
        } else {
            format!("{}.{}", self.package, rel_proto_name)
        };
        self.msg_ancestors.pop();

        let rust_msg_path = format!("{}::{}", mod_prefix, escape_rust_ident(msg.name()));

        writeln!(self.out, "impl ProtoDebugPrint for {} {{", rust_msg_path).unwrap();
        writeln!(
            self.out,
            "    fn fmt_proto_debug(&self, out: &mut String, indent: usize) {{"
        )
        .unwrap();
        writeln!(
            self.out,
            "        out.push_str(\"[{}] {{\\n\");",
            full_proto_name
        )
        .unwrap();

        for field in &msg.field {
            let proto_name = field.name();
            let rust_field = escape_rust_ident(proto_name);
            let field_type = field.type_();

            if field.label() == Label::LABEL_REPEATED {
                writeln!(
                    self.out,
                    "        write!(out, \"{{:indent$}}  {}: {{{{\", \"\").unwrap();",
                    proto_name
                )
                .unwrap();
                writeln!(
                    self.out,
                    "        for (i, v) in self.{}.iter().enumerate() {{",
                    rust_field
                )
                .unwrap();
                writeln!(self.out, "            if i > 0 {{ out.push(','); }}").unwrap();
                self.out
                    .push_str("            write!(out, \"\\n{:indent$}    \", \"\").unwrap();\n");
                write_value_format(self.out, field_type, proto_name, "indent + 4");
                writeln!(
                    self.out,
                    "            if i + 1 == self.{}.len() {{",
                    rust_field
                )
                .unwrap();
                self.out
                    .push_str("                write!(out, \"\\n{:indent$}  \", \"\").unwrap();\n");
                writeln!(self.out, "            }}").unwrap();
                writeln!(self.out, "        }}").unwrap();
                writeln!(self.out, "        out.push_str(\"}}\\n\");").unwrap();
            } else if field.has_oneof_index() && !field.proto3_optional() {
                let oneof_decl = usize::try_from(field.oneof_index())
                    .ok()
                    .and_then(|i| msg.oneof_decl.get(i))
                    .unwrap_or_else(|| {
                        panic!(
                            "invalid oneof_index {} on {}.{}",
                            field.oneof_index(),
                            msg.name(),
                            proto_name
                        )
                    });
                let oneof_field = escape_rust_ident(oneof_decl.name());
                let raw_oneof_enum = capitalize(oneof_decl.name());
                let oneof_enum = escape_rust_ident(&raw_oneof_enum);
                let raw_variant = camel_case(proto_name);
                let variant = escape_rust_ident(&raw_variant);
                writeln!(
                    self.out,
                    "        if let Some({}::{}::{}(ref v)) = self.{} {{",
                    nested_mod, oneof_enum, variant, oneof_field
                )
                .unwrap();
                writeln!(
                    self.out,
                    "            write!(out, \"{{:indent$}}  {}: \", \"\").unwrap();",
                    proto_name
                )
                .unwrap();
                write_value_format(self.out, field_type, proto_name, "indent + 2");
                writeln!(self.out, "            out.push('\\n');").unwrap();
                writeln!(self.out, "        }}").unwrap();
            } else if field_type == Type::TYPE_MESSAGE {
                writeln!(
                    self.out,
                    "        if let Some(v) = self.{}.as_ref() {{",
                    rust_field
                )
                .unwrap();
                writeln!(
                    self.out,
                    "            write!(out, \"{{:indent$}}  {}: \", \"\").unwrap();",
                    proto_name
                )
                .unwrap();
                write_value_format(self.out, field_type, proto_name, "indent + 2");
                writeln!(self.out, "            out.push('\\n');").unwrap();
                writeln!(self.out, "        }}").unwrap();
            } else if self.is_proto2 || field.proto3_optional() {
                writeln!(
                    self.out,
                    "        if let Some(ref v) = self.{} {{",
                    rust_field
                )
                .unwrap();
                writeln!(
                    self.out,
                    "            write!(out, \"{{:indent$}}  {}: \", \"\").unwrap();",
                    proto_name
                )
                .unwrap();
                write_value_format(self.out, field_type, proto_name, "indent + 2");
                writeln!(self.out, "            out.push('\\n');").unwrap();
                writeln!(self.out, "        }}").unwrap();
            } else {
                writeln!(self.out, "        {{").unwrap();
                writeln!(self.out, "            let v = &self.{};", rust_field).unwrap();
                writeln!(
                    self.out,
                    "            write!(out, \"{{:indent$}}  {}: \", \"\").unwrap();",
                    proto_name
                )
                .unwrap();
                write_value_format(self.out, field_type, proto_name, "indent + 2");
                writeln!(self.out, "            out.push('\\n');").unwrap();
                writeln!(self.out, "        }}").unwrap();
            }
        }

        self.out
            .push_str("        write!(out, \"{:indent$}}}\", \"\").unwrap();\n");
        writeln!(self.out, "    }}").unwrap();
        writeln!(self.out, "}}\n").unwrap();
    }
}

pub fn generate_proto_printers(dbus_proto_dir: &Path, out_path: &Path) {
    let mut parser = Parser::new();
    parser.pure().include(dbus_proto_dir);
    for (_, file_name) in DBUS_PROTOS {
        let path = dbus_proto_dir.join(file_name);
        println!("cargo:rerun-if-changed={}", path.display());
        parser.input(path);
    }

    let parsed = parser
        .parse_and_typecheck()
        .expect("failed to parse cryptohome D-Bus protos");

    let mut generated = String::new();
    for &(rust_mod, file_name) in DBUS_PROTOS {
        let fd = parsed
            .file_descriptors
            .iter()
            .find(|fd| fd.name() == file_name)
            .unwrap_or_else(|| panic!("missing parsed descriptor for {}", file_name));
        let mod_prefix = format!("system_api::{}", rust_mod);
        let mut gen = FileGenerator {
            out: &mut generated,
            package: fd.package(),
            is_proto2: fd.syntax() != "proto3",
            msg_ancestors: Vec::new(),
        };
        for enum_proto in &fd.enum_type {
            gen.generate_enum_printer(&mod_prefix, enum_proto);
        }
        for msg_proto in &fd.message_type {
            gen.generate_message_printer(&mod_prefix, msg_proto);
        }
    }

    fs::write(out_path, generated)
        .unwrap_or_else(|e| panic!("failed to write {}: {}", out_path.display(), e));
}
