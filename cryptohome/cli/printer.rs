// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

use std::io::{self, Write};
use std::sync::Mutex;

use protobuf::Message;

use crate::proto_print::ProtoDebugPrint;

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub enum OutputFormat {
    Default,
    BinaryProtobuf,
    DelimitedBinaryProtobuf,
}

pub struct Printer {
    output_format: OutputFormat,
    stdout: Mutex<Box<dyn Write + Send>>,
    stderr: Mutex<Box<dyn Write + Send>>,
}

impl Printer {
    pub fn new(output_format: OutputFormat) -> Self {
        Self::with_writers(
            output_format,
            Box::new(io::stdout()),
            Box::new(io::stderr()),
        )
    }

    pub fn with_writers(
        output_format: OutputFormat,
        stdout: Box<dyn Write + Send>,
        stderr: Box<dyn Write + Send>,
    ) -> Self {
        Self {
            output_format,
            stdout: Mutex::new(stdout),
            stderr: Mutex::new(stderr),
        }
    }

    pub fn print_reply_protobuf<T: Message + ProtoDebugPrint>(&self, protobuf: &T) {
        let mut out = self.stdout.lock().unwrap();
        match self.output_format {
            OutputFormat::Default => {
                let _ = writeln!(out, "{}", protobuf.get_proto_debug_string());
            }
            OutputFormat::BinaryProtobuf => {
                if let Ok(bytes) = protobuf.write_to_bytes() {
                    let _ = out.write_all(&bytes);
                }
            }
            OutputFormat::DelimitedBinaryProtobuf => {
                if let Ok(binary_protobuf) = protobuf.write_to_bytes() {
                    let proto_size = binary_protobuf.len() as u32;
                    let size_bytes = proto_size.to_le_bytes();
                    let _ = out.write_all(&size_bytes);
                    let _ = out.write_all(&binary_protobuf);
                }
            }
        }
    }

    pub fn print_human_output(&self, s: &str) {
        match self.output_format {
            OutputFormat::Default => {
                let _ = self.stdout.lock().unwrap().write_all(s.as_bytes());
            }
            OutputFormat::BinaryProtobuf | OutputFormat::DelimitedBinaryProtobuf => {
                let _ = self.stderr.lock().unwrap().write_all(s.as_bytes());
            }
        }
    }

    pub fn flush(&self) {
        match self.output_format {
            OutputFormat::Default => {
                let _ = self.stdout.lock().unwrap().flush();
            }
            OutputFormat::BinaryProtobuf | OutputFormat::DelimitedBinaryProtobuf => {
                let _ = self.stdout.lock().unwrap().flush();
                let _ = self.stderr.lock().unwrap().flush();
            }
        }
    }
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;
    use std::sync::Arc;
    use system_api::UserDataAuth::GetLoginStatusReply;

    #[derive(Clone, Default)]
    pub(crate) struct SharedBuffer(Arc<Mutex<Vec<u8>>>);

    impl SharedBuffer {
        pub(crate) fn into_vec(self) -> Vec<u8> {
            self.0.lock().unwrap().clone()
        }
    }

    impl Write for SharedBuffer {
        fn write(&mut self, buf: &[u8]) -> io::Result<usize> {
            self.0.lock().unwrap().extend_from_slice(buf);
            Ok(buf.len())
        }

        fn flush(&mut self) -> io::Result<()> {
            Ok(())
        }
    }

    pub(crate) fn make_test_printer(
        output_format: OutputFormat,
    ) -> (Printer, SharedBuffer, SharedBuffer) {
        let out = SharedBuffer::default();
        let err = SharedBuffer::default();
        let printer =
            Printer::with_writers(output_format, Box::new(out.clone()), Box::new(err.clone()));
        (printer, out, err)
    }

    #[test]
    fn test_printer_output_formats() {
        let mut reply = GetLoginStatusReply::new();
        reply.owner_user_exists = true;
        reply.is_locked_to_single_user = false;
        let expected_bytes = reply.write_to_bytes().unwrap();

        // Default format: human output and debug protobuf both go to stdout
        let (p_default, out_buf, err_buf) = make_test_printer(OutputFormat::Default);
        p_default.print_human_output("hello\n");
        p_default.print_reply_protobuf(&reply);
        assert!(err_buf.into_vec().is_empty());
        let out_str = String::from_utf8(out_buf.into_vec()).unwrap();
        assert!(out_str.starts_with("hello\n[user_data_auth.GetLoginStatusReply] {\n"));
        assert!(out_str.contains("owner_user_exists: true\n"));

        // BinaryProtobuf format: human output goes to stderr, raw proto bytes go to stdout
        let (p_bin, out_buf, err_buf) = make_test_printer(OutputFormat::BinaryProtobuf);
        p_bin.print_human_output("status msg\n");
        p_bin.print_reply_protobuf(&reply);
        assert_eq!(out_buf.into_vec(), expected_bytes);
        assert_eq!(
            String::from_utf8(err_buf.into_vec()).unwrap(),
            "status msg\n"
        );

        // DelimitedBinaryProtobuf format: 4-byte little-endian size followed by raw proto bytes
        let (p_delim, out_buf, err_buf) = make_test_printer(OutputFormat::DelimitedBinaryProtobuf);
        p_delim.print_reply_protobuf(&reply);
        assert!(err_buf.into_vec().is_empty());
        let out = out_buf.into_vec();
        assert_eq!(out.len(), 4 + expected_bytes.len());
        let len_prefix = u32::from_le_bytes(out[0..4].try_into().unwrap()) as usize;
        assert_eq!(len_prefix, expected_bytes.len());
        assert_eq!(&out[4..], expected_bytes.as_slice());
    }
}
