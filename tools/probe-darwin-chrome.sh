#!/bin/sh
# Read-only native SDK and installed Google Chrome evidence; never open profiles.
set -eu
umask 077
if [ "$(uname -s)" != Darwin ]; then
    echo 'Native Darwin is required; no macOS result was measured.' >&2
    exit 4
fi
if [ "$#" -ne 1 ]; then
    echo 'Usage: probe-darwin-chrome.sh NEW_EVIDENCE_DIRECTORY' >&2
    exit 2
fi
# Refuse existing destinations so unrelated evidence cannot be overwritten.
mkdir "$1"
out=$(cd "$1" && pwd -P)
exec >"$out/probe.log" 2>&1
echo 'Scope: metadata and SDK API availability only; no browser launch/profile/Keychain item access.'
date -u '+observed_at=%Y-%m-%dT%H:%M:%SZ'
uname -srm
sw_vers
printf 'sdk_path=%s\n' "$(xcrun --sdk macosx --show-sdk-path)"
printf 'sdk_version=%s\n' "$(xcrun --sdk macosx --show-sdk-version)"
xcrun --sdk macosx clang --version
echo 'Compiling C17 Security.framework API availability probe'
cat >"$out/sdk-probe.c" <<'C'
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#include <stdio.h>
int main(void) {
    /* Link the normal API but do not query any keychain or item. */
    OSStatus (*volatile query_api)(CFDictionaryRef, CFTypeRef *) = SecItemCopyMatching;
    OSStatus (*volatile add_api)(CFDictionaryRef, CFTypeRef *) = SecItemAdd;
    OSStatus (*volatile delete_api)(CFDictionaryRef) = SecItemDelete;
    if (!query_api || !add_api || !delete_api) return 1;
    printf("Security.framework API symbols available; certificate_type=%lu key_type=%lu\n",
           (unsigned long)SecCertificateGetTypeID(), (unsigned long)SecKeyGetTypeID());
    puts("No Keychain item query/add/delete was called; this is not authorization proof.");
    return 0;
}
C
xcrun --sdk macosx clang -std=c17 -Wall -Wextra -Werror \
    "$out/sdk-probe.c" -framework Security -framework CoreFoundation -o "$out/sdk-probe"
file "$out/sdk-probe"
otool -L "$out/sdk-probe"
"$out/sdk-probe"
app='/Applications/Google Chrome.app'
binary="$app/Contents/MacOS/Google Chrome"
plist="$app/Contents/Info.plist"
printf 'chrome_app=%s\nchrome_binary=%s\n' "$app" "$binary"
if [ ! -f "$binary" ] || [ ! -f "$plist" ]; then
    echo 'BLOCKER: actual Google Chrome is absent at its default installed path.'
    echo 'No Chromium substitution, installation, or browser download was performed.'
    exit 3
fi
/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' "$plist"
/usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' "$plist"
/usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' "$plist"
test "$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' "$plist")" = com.google.Chrome
file "$binary"
shasum -a 256 "$binary"
codesign --display --verbose=4 "$app"
verification_status=0
if codesign --verify --deep --strict --verbose=2 "$app"; then
    echo 'strict_signature_verification=accepted'
else
    verification_status=$?
    printf 'strict_signature_verification=not_accepted status=%s\n' "$verification_status"
fi
# Read-only policy assessment; neither changes trust nor approves an application.
# Collect it independently even if strict resource verification failed.
if spctl --assess --type execute --verbose=4 "$app"; then
    echo 'gatekeeper_assessment=accepted'
else
    status=$?
    printf 'gatekeeper_assessment=not_accepted status=%s\n' "$status"
    exit "$status"
fi
if [ "$verification_status" -ne 0 ]; then
    echo 'BLOCKER: strict signature verification failed; no app changes were attempted.'
    exit "$verification_status"
fi
echo 'PASS: native SDK/Security symbols and installed actual Chrome identity/signature/trust metadata only.'
