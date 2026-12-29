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
constexpr char kBaguetteVersion[] = "2026-12-29-000113_a4adb7de73515d0d41e2176e74933aeaeb2a35b2";  // NOLINT
constexpr char kBaguetteSHA256X86[] = "3e3c972a8a8e2b81e68cbeba4ec8e17e9741f2622cbf97da77ec78f71af74486";  // NOLINT
constexpr char kBaguetteSHA256Arm[] = "3bf8c9aaf57148bc5edde06cd9efdd246e7c5f908bdd900f839fd8ae0f4ed52f";  // NOLINT
// cpplint:enable

#endif  // VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_
