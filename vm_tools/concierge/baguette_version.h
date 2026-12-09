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
constexpr char kBaguetteVersion[] = "2026-12-09-000111_c2a774919ba43de895b6797f7fa0f858e12a0cae";  // NOLINT
constexpr char kBaguetteSHA256X86[] = "825df01a06d942c648cc911d49c071693fe6c11332cfe7c2172775a1c2ee1987";  // NOLINT
constexpr char kBaguetteSHA256Arm[] = "449d4c858a7be614fc512739a2d0c8e3861807de9c8173e07303c8e7028ca418";  // NOLINT
// cpplint:enable

#endif  // VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_
