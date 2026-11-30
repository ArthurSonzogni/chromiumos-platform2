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
constexpr char kBaguetteVersion[] = "2026-11-30-000122_e22e5a7f81db3fd7f7e4422954d1c2bfcc81c894";  // NOLINT
constexpr char kBaguetteSHA256X86[] = "2f6669cfbc4fbd9ecea05fcc0679bd83d689ff8d0553971071b927bf2a2bcf80";  // NOLINT
constexpr char kBaguetteSHA256Arm[] = "fcf3281aded0fab06d548190705f567b5df0019ddb39d0206f4c6aa9b347aad8";  // NOLINT
// cpplint:enable

#endif  // VM_TOOLS_CONCIERGE_BAGUETTE_VERSION_H_
