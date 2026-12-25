#!/usr/bin/env bash
# octarine-macos-notarize.sh - codesign, package, and optionally notarize + staple a macOS .dmg.
#
# Takes a CPack-produced .dmg containing <AppName>.app, performs inside-out codesigning
# (no deprecated --deep), re-stages a clean drag-installer .dmg (<AppName>.app, /Applications
# symlink, and LICENSE if present), verifies DMG contents via hdiutil, and:
#
#   - With Developer ID credentials: signs the .dmg itself, submits to Apple notarytool,
#     staples the notarization ticket onto the .dmg, and runs spctl --assess.
#   - Free ad-hoc fallback (when --ad-hoc is passed or no Developer ID identity/team is supplied):
#     performs inside-out ad-hoc signing (codesign --force --sign -), builds and verifies the
#     properly structured .dmg, and exits 0 with a notice skipping notarization/stapling.
#
# Inputs (env or args):
#   INPUT_DMG                    --input            path to the CPack-produced .dmg (required)
#   OUTPUT_DMG                   --output           path to write the output .dmg (required)
#   SIGN_IDENTITY                --identity         codesign identity (optional; auto-detected from --team)
#   ENTITLEMENTS                 --entitlements     path to .entitlements plist (default: scripts/octarine-macos.entitlements)
#                                --ad-hoc           force free ad-hoc signing fallback (skip notarization)
#
# Notarization auth (choose one when using Developer ID):
#   1. App Store Connect API key:
#      APPLE_NOTARY_KEY          --key              path to AuthKey_<id>.p8
#      APPLE_NOTARY_KEY_ID       --key-id           App Store Connect API Key ID
#      APPLE_NOTARY_ISSUER       --issuer           App Store Connect Issuer UUID
#   2. Keychain profile (stored via `xcrun notarytool store-credentials`):
#      APPLE_NOTARY_PROFILE      --keychain-profile keychain profile name
#   3. Apple ID + App-Specific Password:
#      APPLE_TEAM_ID             --team             10-char Apple Team ID
#      APPLE_ID_USERNAME         --apple-id         Apple ID email
#      APPLE_APP_SPECIFIC_PASSWORD --password       app-specific password from appleid.apple.com

set -euo pipefail

script_dir="$(cd "$(dirname "$0")" && pwd)"
input_dmg="${INPUT_DMG:-}"
output_dmg="${OUTPUT_DMG:-}"
team_id="${APPLE_TEAM_ID:-}"
apple_id="${APPLE_ID_USERNAME:-}"
apple_password="${APPLE_APP_SPECIFIC_PASSWORD:-}"
notary_key="${APPLE_NOTARY_KEY:-}"
notary_key_id="${APPLE_NOTARY_KEY_ID:-}"
notary_issuer="${APPLE_NOTARY_ISSUER:-}"
keychain_profile="${APPLE_NOTARY_PROFILE:-}"
sign_identity="${SIGN_IDENTITY:-}"
entitlements="${ENTITLEMENTS:-$script_dir/octarine-macos.entitlements}"
ad_hoc_mode=0

while [ $# -gt 0 ]; do
    case "$1" in
        --input)            input_dmg="$2"; shift 2 ;;
        --output)           output_dmg="$2"; shift 2 ;;
        --team)             team_id="$2"; shift 2 ;;
        --apple-id)         apple_id="$2"; shift 2 ;;
        --password)         apple_password="$2"; shift 2 ;;
        --key)              notary_key="$2"; shift 2 ;;
        --key-id)           notary_key_id="$2"; shift 2 ;;
        --issuer)           notary_issuer="$2"; shift 2 ;;
        --keychain-profile) keychain_profile="$2"; shift 2 ;;
        --identity)         sign_identity="$2"; shift 2 ;;
        --entitlements)     entitlements="$2"; shift 2 ;;
        --ad-hoc)           ad_hoc_mode=1; shift ;;
        -h|--help)
            sed -n '1,/^set -euo pipefail/p' "$0" | sed 's/^# \{0,1\}//'
            exit 0 ;;
        *) echo "octarine-macos-notarize: unknown arg '$1'" >&2; exit 2 ;;
    esac
done

if [ -z "$input_dmg" ] || [ -z "$output_dmg" ]; then
    echo "octarine-macos-notarize: missing required args (--input and --output)" >&2
    exit 2
fi

[ -f "$input_dmg" ] || { echo "octarine-macos-notarize: input .dmg not found at $input_dmg" >&2; exit 1; }

# Determine mode: free ad-hoc fallback when --ad-hoc is set or no Developer ID identity/team
# and no notarization credentials were supplied.
has_notary_creds=0
if [ -n "$notary_key" ] || [ -n "$keychain_profile" ] || [ -n "$apple_id" ]; then
    has_notary_creds=1
fi

if [ "$ad_hoc_mode" -eq 0 ] && [ -z "$sign_identity" ] && [ -z "$team_id" ] && [ "$has_notary_creds" -eq 0 ]; then
    ad_hoc_mode=1
fi

# Resolve Developer ID Application identity preserving organization and team name.
resolve_developer_id_identity() {
    local requested_team="$1"
    local identities=""
    identities="$(security find-identity -v -p codesigning 2>/dev/null || true)"
    if [ -n "$requested_team" ]; then
        printf '%s\n' "$identities" \
            | sed -n "s/.*\"\(Developer ID Application:.*(${requested_team})\)\".*/\1/p" \
            | head -n 1
    else
        printf '%s\n' "$identities" \
            | sed -n 's/.*"\(Developer ID Application:[^"]*\)".*/\1/p' \
            | head -n 1
    fi
}

notary_auth_args=()
if [ "$ad_hoc_mode" -eq 0 ]; then
    [ -f "$entitlements" ] || {
        echo "octarine-macos-notarize: entitlements file not found at $entitlements" >&2
        exit 1
    }

    if [ -z "$sign_identity" ]; then
        sign_identity="$(resolve_developer_id_identity "$team_id")"
        if [ -z "$sign_identity" ]; then
            echo "octarine-macos-notarize: could not find a 'Developer ID Application:' identity in keychain${team_id:+ for team $team_id}. Pass --identity explicitly or use --ad-hoc." >&2
            exit 1
        fi
    fi

    if [ -n "$notary_key" ] || [ -n "$notary_key_id" ] || [ -n "$notary_issuer" ]; then
        if [ -z "$notary_key" ] || [ -z "$notary_key_id" ] || [ -z "$notary_issuer" ]; then
            echo "octarine-macos-notarize: App Store Connect API key auth requires --key, --key-id, and --issuer" >&2
            exit 2
        fi
        [ -f "$notary_key" ] || { echo "octarine-macos-notarize: API key file not found at $notary_key" >&2; exit 1; }
        notary_auth_args=(--key "$notary_key" --key-id "$notary_key_id" --issuer "$notary_issuer")
    elif [ -n "$keychain_profile" ]; then
        notary_auth_args=(--keychain-profile "$keychain_profile")
    elif [ -n "$apple_id" ] && [ -n "$apple_password" ] && [ -n "$team_id" ]; then
        notary_auth_args=(--apple-id "$apple_id" --team-id "$team_id" --password "$apple_password")
    else
        echo "octarine-macos-notarize: Developer ID signing requires notarization credentials (--key/--key-id/--issuer, --keychain-profile, or --apple-id/--team/--password), or pass --ad-hoc." >&2
        exit 2
    fi
fi

# Inside-out codesign helper (replaces deprecated `codesign --deep`).
# Per Apple TN3127, entitlements apply to executables, frameworks, and app bundles, not bare .dylib/.so files.
sign_item() {
    local target="$1"
    local with_entitlements="${2:-1}"
    if [ "$ad_hoc_mode" -eq 1 ]; then
        codesign --force --sign - "$target"
    elif [ "$with_entitlements" -eq 1 ]; then
        codesign --force --options=runtime --timestamp \
            --entitlements "$entitlements" \
            --sign "$sign_identity" \
            "$target"
    else
        codesign --force --options=runtime --timestamp \
            --sign "$sign_identity" \
            "$target"
    fi
}

sign_app_inside_out() {
    local bundle="$1"
    local contents="$bundle/Contents"
    local item=""

    # 1. Sign nested shared libraries (.dylib, .so) deepest-first (no entitlements per Apple TN3127).
    if [ -d "$contents" ]; then
        while IFS= read -r item; do
            [ -n "$item" ] || continue
            sign_item "$item" 0
        done < <(find "$contents" -type f \( -name '*.dylib' -o -name '*.so' \) | awk '{ print length, $0 }' | sort -rn | cut -d' ' -f2-)

        # 2. Sign nested frameworks and helper app bundles deepest-first.
        while IFS= read -r item; do
            [ -n "$item" ] || continue
            sign_item "$item"
        done < <(find "$contents" -type d \( -name '*.framework' -o -name '*.app' -o -name '*.xpc' \) | awk '{ print length, $0 }' | sort -rn | cut -d' ' -f2-)

        # 3. Sign executables under Contents/MacOS (and any Mach-O helpers).
        if [ -d "$contents/MacOS" ]; then
            while IFS= read -r item; do
                [ -n "$item" ] || continue
                sign_item "$item"
            done < <(find "$contents/MacOS" -type f -perm -111 | sort)
        fi
    fi

    # 4. Sign the top-level .app bundle itself.
    sign_item "$bundle"
}

scratch="$(mktemp -d)"
mount_dir="$scratch/mount"
verify_mount="$scratch/verify_mount"
stage_dir="$scratch/stage"
dmg_stage="$scratch/dmg_stage"
mkdir -p "$mount_dir" "$verify_mount" "$stage_dir" "$dmg_stage"

cleanup() {
    hdiutil detach "$mount_dir" -quiet 2>/dev/null || true
    hdiutil detach "$verify_mount" -quiet 2>/dev/null || true
    rm -rf "$scratch"
}
trap cleanup EXIT

echo "==> Mounting $input_dmg"
hdiutil attach "$input_dmg" -mountpoint "$mount_dir" -nobrowse -quiet

app_src="$(find "$mount_dir" -maxdepth 2 -name '*.app' -print -quit)"
[ -n "$app_src" ] || { echo "octarine-macos-notarize: no .app inside $input_dmg" >&2; ls -la "$mount_dir"; exit 1; }
app_name="$(basename "$app_src")"
echo "==> Found app: $app_name"

# ditto preserves symlinks, extended attributes, and resource forks.
ditto "$app_src" "$stage_dir/$app_name"

# Preserve LICENSE if present inside .app/Contents/Resources/ or adjacent in the input .dmg.
license_src=""
if [ -f "$stage_dir/$app_name/Contents/Resources/LICENSE" ]; then
    license_src="$stage_dir/$app_name/Contents/Resources/LICENSE"
elif [ -f "$mount_dir/LICENSE" ]; then
    license_src="$mount_dir/LICENSE"
fi
if [ -n "$license_src" ]; then
    cp "$license_src" "$dmg_stage/LICENSE"
fi

hdiutil detach "$mount_dir" -quiet

app_path="$stage_dir/$app_name"

if [ "$ad_hoc_mode" -eq 1 ]; then
    echo "==> Ad-hoc signing $app_name inside-out"
else
    echo "==> Codesigning $app_name inside-out with identity: $sign_identity"
fi
sign_app_inside_out "$app_path"

echo "==> Verifying codesign on $app_name"
codesign --verify --strict --verbose=2 "$app_path"

# Stage a clean drag-installer folder: <AppName>.app, /Applications symlink, and optional LICENSE.
ditto "$app_path" "$dmg_stage/$app_name"
ln -s /Applications "$dmg_stage/Applications"

vol_name="$(basename "${output_dmg%.dmg}")"
echo "==> Building output .dmg: $output_dmg (volume: $vol_name)"
rm -f "$output_dmg"
hdiutil create "$output_dmg" \
    -volname "$vol_name" \
    -srcfolder "$dmg_stage" \
    -ov -format UDZO

echo "==> Verifying output .dmg layout via hdiutil"
hdiutil attach "$output_dmg" -mountpoint "$verify_mount" -nobrowse -readonly -quiet
if [ ! -d "$verify_mount/$app_name" ] || [ ! -L "$verify_mount/Applications" ]; then
    echo "octarine-macos-notarize: output .dmg layout verification failed (expected $app_name and Applications symlink at root)" >&2
    ls -la "$verify_mount" >&2
    exit 1
fi
echo "    Verified DMG root contains $app_name and Applications symlink."
hdiutil detach "$verify_mount" -quiet

if [ "$ad_hoc_mode" -eq 1 ]; then
    echo "PASS (ad-hoc): $output_dmg assembled and verified. Notarization, stapling, and spctl assessment skipped (no Developer ID identity supplied)."
    exit 0
fi

echo "==> Signing output .dmg with identity: $sign_identity"
codesign --force --timestamp --sign "$sign_identity" "$output_dmg"
codesign --verify --verbose=2 "$output_dmg"

echo "==> Submitting $output_dmg to notarytool (this can take several minutes)"
xcrun notarytool submit "$output_dmg" "${notary_auth_args[@]}" --wait

echo "==> Stapling notarization ticket to $output_dmg"
xcrun stapler staple "$output_dmg"
xcrun stapler validate "$output_dmg"

echo "==> Sanity check: spctl assessment on $output_dmg"
spctl --assess -vv --type open --context context:primary-signature "$output_dmg" || {
    echo "octarine-macos-notarize: spctl rejected $output_dmg - Gatekeeper would too" >&2
    exit 1
}

echo "PASS: $output_dmg is signed, notarized, stapled, and Gatekeeper-verified."
