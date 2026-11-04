// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <brillo/brillo_export.h>

#include "cryptohome/pkcs11_init.h"

extern "C" {

BRILLO_EXPORT bool cryptohome_is_user_token_ok() {
  cryptohome::Pkcs11Init init;
  return init.IsUserTokenOK();
}

}  // extern "C"
