// Copyright 2025 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_
#define VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_

// This constant points to the image downloaded for new installations of
// Baguette.
// TODO(crbug.com/393151776): Point to luci recipe and builders that update this
// URL when new images are available.

// clang-format off
constexpr char kBaguetteVersion[] = "2026-12-24-000118_9a315f26b32e3e240bb6a438a24ecc86c3914835";  // NOLINT
constexpr char kBaguetteSHA256X86[] = "d4e2dcd3f27c373eec4f2a5bf56ec27e5c832761e26636eee7ab9d73935cb0ae";  // NOLINT
constexpr char kBaguetteSHA256Arm[] = "e62f876e3bdc0b38a59c25089282d3ff34ac9c14652b33d82965b836f841eb1a";  // NOLINT
// cpplint:enable

#endif  // VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_
