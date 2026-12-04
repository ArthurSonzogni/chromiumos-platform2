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
constexpr char kBaguetteVersion[] = "2026-12-04-000115_9f681c78378c7f6afd5d27d4744b7c45c5453340";  // NOLINT
constexpr char kBaguetteSHA256X86[] = "3216060cd93d55b0e6a1c3db0793012939b9484d4b79021f7df20169d53efe10";  // NOLINT
constexpr char kBaguetteSHA256Arm[] = "c20cf4b9e89df204f0ca0288eced61520ca031173965c4561781e86005cd119d";  // NOLINT
// cpplint:enable

#endif  // VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_
