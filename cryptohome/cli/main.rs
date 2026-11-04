// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

mod actions;
mod args;
mod crypto;
mod dbus_client;
mod printer;
mod proto_print;
mod protos {
    pub use system_api::key;
    include!(concat!(env!("OUT_DIR"), "/protos/mod.rs"));
}

use std::process;

use crate::actions::run_action;
use crate::args::{
    is_mixing_old_and_new_file_switches, CommandLine, SWITCH_ACTION, SWITCH_FILE, SWITCH_INPUT,
    SWITCH_OUTPUT, SWITCH_OUTPUT_FORMAT, SWITCH_SYSLOG,
};
use crate::dbus_client::DbusClient;
use crate::printer::{OutputFormat, Printer};

fn main() {
    let cl = CommandLine::from_env();
    let _syslog = cl.has_switch(SWITCH_SYSLOG);

    let mut output_format = OutputFormat::Default;
    if cl.has_switch(SWITCH_OUTPUT_FORMAT) {
        let output_format_str = cl.get_switch_value_ascii(SWITCH_OUTPUT_FORMAT);
        match output_format_str {
            "default" => output_format = OutputFormat::Default,
            "binary-protobuf" => output_format = OutputFormat::BinaryProtobuf,
            "delimited-binary-protobuf" => output_format = OutputFormat::DelimitedBinaryProtobuf,
            _ => {
                eprintln!("Invalid output format: {}", output_format_str);
                process::exit(1);
            }
        }
    }
    let printer = Printer::new(output_format);

    if is_mixing_old_and_new_file_switches(&cl) {
        printer.print_human_output(&format!(
            "Use either --{} and --{} together, or --{} only.\n",
            SWITCH_INPUT, SWITCH_OUTPUT, SWITCH_FILE
        ));
        printer.flush();
        process::exit(1);
    }

    let action = cl.get_switch_value_ascii(SWITCH_ACTION);
    let client = DbusClient::connect_system().ok();
    let code = run_action(action, &cl, &printer, client.as_ref());
    printer.flush();
    process::exit(code);
}
