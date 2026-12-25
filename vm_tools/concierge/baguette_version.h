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
constexpr char kBaguetteVersion[] = "2026-12-25-000120_fccd6d55f046ddf332c2ce965c8f7e626a9eef22";  // NOLINT
constexpr char kBaguetteSHA256X86[] = "6000aa8feeee36fb667a85232f2bf34232abe4cdeb01e95900ad3be121d67a70";  // NOLINT
constexpr char kBaguetteSHA256Arm[] = "67fbe7a0c5e7169e1322213b5b160ad90df91f9cb4c04f7831c3d6252bc9fa8e";  // NOLINT
// cpplint:enable

#endif  // VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_
