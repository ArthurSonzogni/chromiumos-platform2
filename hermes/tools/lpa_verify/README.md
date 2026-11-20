# `hermes_lpa_verify`: On-DUT Hermes + `google-lpa` Verification Tool

`hermes_lpa_verify` is a standalone diagnostic and verification CLI that links
directly against `libhermes` (`ModemMbim` or `ModemQrtr` depending on
`USE_QRTR`, `ModemManagerProxy`, `SmdpFactory`, `SmdsFactory`, `lpa_util`) and
`google-lpa` (`liblpa.a`) — the exact production code paths used by `hermesd`.

It exercises real cellular modems, physical eUICCs, live SM-DP+/SM-DS servers,
concurrency/lifecycle invariants, and controlled malformed-response checks
across both legacy (`--enable_sgp22_v25=false`) and GSMA SGP.22 v2.5
(`--enable_sgp22_v25=true`) protocol modes.

## Safety Guarantees

1. **No Modem Contention:** On startup, `hermes_lpa_verify` checks D-Bus for a
   running `org.chromium.Hermes` service and exits with `EX_UNAVAILABLE` unless
   `hermes` is stopped first (`stop hermes`) or `--allow_concurrent_hermes=true`
   is explicitly passed.
2. **Safe by Default (`--mode=safe`):** The default `safe` mode runs read-only
   eUICC/modem inspection, concurrency stress, and simulated error checks. It
   **never** toggles, downloads, installs, renames, deletes, or resets profiles.
3. **Explicit Destructive Guard:** `DeleteProfile` and `ResetMemory` are blocked
   unless `--allow_destructive=true` is explicitly passed. `DeleteProfile` only
   ever targets `--mode=delete --iccid=<ICCID>` or a profile newly downloaded by
   the current run.

## Modes

| Mode | Destructive? | What it verifies |
| --- | --- | --- |
| `init` | No | Standalone modem/slot discovery smoke-test (initializes ModemManager + eUICC slot detection without running further checks). |
| `safe` *(default)* | No | Runs `euicc` + `stress` + `error_checks`. Strictly read-only on installed profile state; safe on production eSIM DUTs (`--test_mode=false --test_certs=false`). |
| `euicc` | No | Fallback spec version (`2.2.0` vs `2.5.0`), flag propagation (`Lpa` + `EuiccCard`), modem & slot init, `ES10c.GetEID`, `ES10b.GetEUICCInfo1`, `GetEuiccInformation`, `ES10a.GetEuiccConfiguredAddresses`, 3GPP/5G NR `DeviceCapabilities` vs ModemManager `5GNR`, fresh/cached `GetInstalledProfiles` parity, `ES10b.GetRAT` (`0xBF43`) DER & PPAR validation, `ListNotifications`. |
| `stress` | No | Concurrent 3x queued `Lpa` commands (strict FIFO order under real modem latency), synchronous callback re-entrancy (`IsLpaIdle()`), and 3x full `Lpa` create/use/destroy teardown cycles. |
| `error_checks` | No | Invalid activation code guard, real eUICC `GetChallenge`+`GetEuiccInfo1` paired with malformed SM-DP+ JSON, plus in-process `SimulatedSmdpClient` / `SimulatedEuiccCard` checks covering local malformed BPP rejection, untrusted JSON/Base64/DER hardening, `ProfileInfo` strict DER BIT STRING, `EvaluateRatForPpr`, `kClientAuthenticated` `CancelSession`, sequential `LoadBoundProfilePackage` `ErrorReason=9` early-stop + inline notification, and `LpaErrorToBrillo` non-collision. |
| `toggle` | No (reversible) | Reversibly toggles an installed profile (`Disable`→`Enable` or `Enable`→`Disable`), verifying duplicate-enable/disable guards and restoring the exact original state. Auto-skips if 0 profiles are installed or `PPR1` (`disableNotAllowed`) / legacy `PPR3` (`deleteAfterDisabling`) blocks disabling. |
| `get_metadata` | No *(leaves SM-DP+ session open)* | Live `ES9+` metadata-only fetch (`GetProfileMetadata`). Note: `Lpa::GetProfileFromActivationCode` intentionally leaves the authenticated RSP session open without `CancelSession`, which may lock single-session SM-DP+ orders until expiry or follow-up download. |
| `smds` | No | Live `ES11` SM-DS discovery (`GetPendingProfilesFromSmds`). |
| `lifecycle` | Yes (`--allow_destructive`) | Optional bad MatchingID abort, non-test-mode abort (`kNoOpForTestingProfile`), download, post-install notification flush, optional duplicate-ICCID re-install (`ErrorReason=9`), 2x `SetProfileNickname` readback, `EnableProfile` + duplicate guard, `DisableProfile` + duplicate guard, and `DeleteProfile` cleanup. |
| `confirmation_code` | Yes (`--allow_destructive`) | Empty CC (`kNeedConfirmationCode`), wrong CC (`kConfirmationCodeRefused` in v2.5 vs `kMalformedResponse` in legacy), valid CC install, and cleanup. |
| `ppr` | Yes (`--allow_destructive`) | `ES10b.GetRAT` decode, initial download with `allow_policy_rules=false`, optional `--retry_with_allow_policy_rules=true` on the same activation code (verifying non-terminal `kPostponed` session cancellation), and `--accept_euicc_ppr_error=true` for standalone `pprUpdateControl(0)` on test eUICCs. |
| `reset_test_profiles` | Yes (`--allow_destructive`) | `ResetMemory(kDeleteFieldLoadedTestProfiles)` + notifications + profile parity. |
| `delete` | Yes (`--allow_destructive`) | Delete a single `--iccid=<ICCID>` and verify removal. |
| `all` | Yes (opt-in) | Runs `safe` plus `lifecycle` and optional `smds` (intentionally omitting `get_metadata` so the live activation code session is not left open prior to `lifecycle`). Requires `--activation_code` (and `--allow_destructive=true` for cleanup). |

## Building & Deploying

`hermes_lpa_verify` is gated behind `use.test` in `hermes/BUILD.gn` (with
`install_path = "/usr/local/bin"`) so it is never compiled on production builds
or installed into `/usr/bin` on signed production rootfs images. Because
`hermes-9999.ebuild` defines a custom `src_install()` (`dobin "${OUT}"/hermes`)
without calling `platform_src_install`, `cros deploy ${DUT} hermes` will not
install `/usr/local/bin/hermes_lpa_verify` even with `FEATURES=test`; build and
copy it manually from `${OUT}` instead:

```bash
FEATURES=test emerge-${BOARD} hermes
scp /build/${BOARD}/var/cache/portage/chromeos-base/hermes/out/Default/hermes_lpa_verify \
    root@${DUT}:/usr/local/bin/hermes_lpa_verify
```

## Usage Examples

Always stop `hermes` before running and restart it afterwards:

```bash
stop hermes

# Safe side-by-side Legacy vs SGP.22 v2.5 audit on a Production eSIM DUT:
/usr/local/bin/hermes_lpa_verify --mode=safe --compare_modes=true \
    --test_mode=false --test_certs=false

# Run only read-only eUICC & modem inspection on a specific slot (1-based):
/usr/local/bin/hermes_lpa_verify --mode=euicc --slot=2 --compare_modes=true

# Full profile lifecycle on a Test-eSIM DUT against a minted Stork profile:
/usr/local/bin/hermes_lpa_verify --mode=lifecycle --enable_sgp22_v25=true \
    --test_mode=true --test_certs=true \
    --activation_code='1$prod.smdp-plus.rsp.goog$<MATCHING_ID>' \
    --test_bad_matching_id=true --test_non_test_mode_abort=true \
    --test_duplicate_install=true --allow_destructive=true

start hermes
```

## Output Format

Each check logs a single-line `[PASS]` / `[FAIL]` / `[SKIP]` entry with elapsed
milliseconds. Failures emit structured `WHY`, `EXPECTED`, and `ACTUAL` lines
both inline and in the final `FAILURES DETAIL` summary. Passing
`--compare_modes=true` runs Legacy (`false`) followed by SGP.22 v2.5 (`true`)
and prints a side-by-side comparison table. Exit code is `0` if and only if
`FAIL=0` across all passes.
