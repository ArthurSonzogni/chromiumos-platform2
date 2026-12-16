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
constexpr char kBaguetteVersion[] = "2026-12-16-000118_1e0e30cde7b2b0a16549587c5bb6d769c8ca2b90";  // NOLINT
constexpr char kBaguetteSHA256X86[] = "b1871a452c98a529f0fc26271056519c8091c346c484decffeadab3938350d51";  // NOLINT
constexpr char kBaguetteSHA256Arm[] = "c06d80a117d78b080adb598bff8597eb0416428df3a4e9833f11a52807526508";  // NOLINT
// cpplint:enable

#endif  // VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_
