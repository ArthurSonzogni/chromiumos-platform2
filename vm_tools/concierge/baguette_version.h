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
constexpr char kBaguetteVersion[] = "2026-12-12-000116_c06e592c97b528adfdf87cb28f34b36a9d77397d";  // NOLINT
constexpr char kBaguetteSHA256X86[] = "445c677fc6a20de012511d55910fa37d0c13a63a0216b2b872bf0b82ed6c61e6";  // NOLINT
constexpr char kBaguetteSHA256Arm[] = "522bc17a4137c14bb09eeae4439982a9042f963f9b9cdb0d39444fe50e2a76a0";  // NOLINT
// cpplint:enable

#endif  // VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_
