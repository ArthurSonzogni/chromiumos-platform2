// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Runtime trait for formatting protobuf messages in the same debug text format
//! as `libhwsec-foundation/utility/proto_print.py`.

pub trait ProtoDebugPrint {
    fn fmt_proto_debug(&self, out: &mut String, indent: usize);

    fn get_proto_debug_string(&self) -> String {
        let mut out = String::new();
        self.fmt_proto_debug(&mut out, 0);
        out
    }
}

impl<E: ProtoDebugPrint + protobuf::Enum> ProtoDebugPrint for protobuf::EnumOrUnknown<E> {
    fn fmt_proto_debug(&self, out: &mut String, indent: usize) {
        match self.enum_value() {
            Ok(v) => v.fmt_proto_debug(out, indent),
            Err(_) => out.push_str("<unknown>"),
        }
    }
}

impl<T: ProtoDebugPrint> ProtoDebugPrint for Box<T> {
    fn fmt_proto_debug(&self, out: &mut String, indent: usize) {
        (**self).fmt_proto_debug(out, indent);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
    enum SampleEnum {
        #[default]
        Zero = 0,
        One = 1,
    }

    impl protobuf::Enum for SampleEnum {
        const NAME: &'static str = "SampleEnum";

        fn value(&self) -> i32 {
            *self as i32
        }

        fn from_i32(value: i32) -> Option<Self> {
            match value {
                0 => Some(Self::Zero),
                1 => Some(Self::One),
                _ => None,
            }
        }

        fn from_str(str: &str) -> Option<Self> {
            match str {
                "Zero" => Some(Self::Zero),
                "One" => Some(Self::One),
                _ => None,
            }
        }

        const VALUES: &'static [Self] = &[Self::Zero, Self::One];
    }

    impl ProtoDebugPrint for SampleEnum {
        fn fmt_proto_debug(&self, out: &mut String, _indent: usize) {
            out.push_str(match *self {
                Self::Zero => "ZERO",
                Self::One => "ONE",
            });
        }
    }

    #[test]
    fn test_enum_or_unknown_and_box_debug_print() {
        let known = protobuf::EnumOrUnknown::new(SampleEnum::One);
        assert_eq!(known.get_proto_debug_string(), "ONE");

        let unknown = protobuf::EnumOrUnknown::<SampleEnum>::from_i32(99);
        assert_eq!(unknown.get_proto_debug_string(), "<unknown>");

        let boxed = Box::new(known);
        assert_eq!(boxed.get_proto_debug_string(), "ONE");
    }
}
