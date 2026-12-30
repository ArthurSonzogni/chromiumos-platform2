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
constexpr char kBaguetteVersion[] = "2026-12-30-000111_502cb9a33535148f7e486376a33d28a678c60cd2";  // NOLINT
constexpr char kBaguetteSHA256X86[] = "a034c5f4d28a912624dec7d264fe8424066a01486b99c5419ed2ed4a5fcaf214";  // NOLINT
constexpr char kBaguetteSHA256Arm[] = "1e60ef079a8541304f841881d3c6dc320c69657f873bb620ac01625994a28bfe";  // NOLINT
// cpplint:enable

#endif  // VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_
