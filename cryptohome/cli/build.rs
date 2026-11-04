// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

mod proto_print_gen;

use std::path::PathBuf;

fn find_dbus_proto_dir() -> PathBuf {
    println!("cargo:rerun-if-env-changed=SYSROOT");
    if let Ok(sysroot) = std::env::var("SYSROOT") {
        let dir = PathBuf::from(sysroot).join("usr/include/chromeos/dbus/cryptohome");
        if dir.exists() {
            return dir;
        }
    }
    let fallback = PathBuf::from("../system_api/dbus/cryptohome");
    if fallback.exists() {
        return fallback;
    }
    panic!("Unable to locate cryptohome D-Bus .proto directory");
}

fn main() {
    println!("cargo:rerun-if-changed=cli/build.rs");
    println!("cargo:rerun-if-changed=cli/proto_print_gen.rs");
    println!("cargo:rerun-if-changed=signature_sealed_data.proto");
    println!("cargo:rerun-if-changed=timestamp.proto");
    println!("cargo:rerun-if-changed=vault_keyset.proto");

    let dbus_proto_dir = find_dbus_proto_dir();

    let mut codegen = protobuf_codegen::Codegen::new();
    codegen
        .pure()
        .cargo_out_dir("protos")
        .include(".")
        .include(&dbus_proto_dir)
        .inputs([
            "signature_sealed_data.proto",
            "timestamp.proto",
            "vault_keyset.proto",
        ]);
    codegen.run_from_script();

    let out_path = PathBuf::from(std::env::var("OUT_DIR").expect("OUT_DIR not set"))
        .join("proto_print_generated.rs");
    proto_print_gen::generate_proto_printers(&dbus_proto_dir, &out_path);

    println!("cargo:rerun-if-env-changed=OUT");
    if let Ok(out_dir) = std::env::var("OUT") {
        if !out_dir.is_empty() {
            println!("cargo:rustc-link-search=native={}", out_dir);
        }
    }
    println!("cargo:rustc-link-lib=static=cryptohome_cli_ffi");
    println!("cargo:rustc-link-lib=dylib=chaps");
    println!("cargo:rustc-link-lib=dylib=brillo");
    println!("cargo:rustc-link-lib=dylib=system_api");
    println!("cargo:rustc-link-lib=dylib=base");
    println!("cargo:rustc-link-lib=dylib=abseil_dll");
    println!("cargo:rustc-link-lib=dylib=protobuf-lite");
    println!("cargo:rustc-link-lib=dylib=c++");
}
