/* Standalone native Security API integration, never a browser-key test. */
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static int status_ok(OSStatus status, const char *operation) {
    printf("%s status=%d\n", operation, (int)status);
    return status == errSecSuccess;
}

int main(int argc, char **argv) {
    struct stat st;
    if (argc != 2 || argv[1][0] != '/' || !strrchr(argv[1], '/') ||
        strcmp(strrchr(argv[1], '/'), "/synthetic-fixture.keychain") != 0 ||
        lstat(argv[1], &st) == 0) {
        fputs("A new absolute synthetic-fixture.keychain path is required.\n", stderr);
        return 2;
    }
    CFArrayRef before = NULL, after = NULL, search = NULL;
    SecKeychainRef default_before = NULL, default_after = NULL, owned = NULL;
    CFMutableDictionaryRef add = NULL, query = NULL;
    CFDataRef data = NULL;
    CFTypeRef result = NULL;
    int failed = 1;
    OSStatus default_status = errSecNoDefaultKeychain;
    const char password[] = "SYNTHETIC-KEYCHAIN-PASSWORD-NOT-AN-ACCOUNT";
    const UInt8 value[] = "SYNTHETIC-ROUNDTRIP-NOT-A-BROWSER-SECRET";
    if (!status_ok(SecKeychainCopySearchList(&before), "snapshot-search-list")) goto cleanup;
    default_status = SecKeychainCopyDefault(&default_before);
    if (default_status != errSecSuccess && default_status != errSecNoDefaultKeychain) goto cleanup;
    /* Noninteractive creation of a private, test-owned keychain only. */
    if (!status_ok(SecKeychainCreate(argv[1], sizeof(password) - 1, password, false, NULL, &owned),
                   "create-private-fixture")) goto cleanup;
    if (!status_ok(SecKeychainCopySearchList(&after), "check-search-list")) goto cleanup;
    if (!CFEqual(before, after)) {
        fputs("FAIL: private creation changed search list; no restoration/overwrite attempted.\n", stderr);
        goto cleanup;
    }
    CFRelease(after);
    after = NULL;
    puts("PASS private creation leaves search list unchanged");
    search = CFArrayCreate(NULL, (const void **)&owned, 1, &kCFTypeArrayCallBacks);
    data = CFDataCreate(NULL, value, sizeof(value) - 1);
    add = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
                                    &kCFTypeDictionaryValueCallBacks);
    query = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
                                      &kCFTypeDictionaryValueCallBacks);
    if (!search || !data || !add || !query) goto cleanup;
    CFDictionarySetValue(add, kSecClass, kSecClassGenericPassword);
    CFDictionarySetValue(add, kSecAttrService, CFSTR("org.seshpeek.synthetic-api-fixture"));
    CFDictionarySetValue(add, kSecAttrAccount, CFSTR("synthetic-not-a-real-account"));
    CFDictionarySetValue(add, kSecUseKeychain, owned);
    CFDictionarySetValue(add, kSecValueData, data);
    CFDictionarySetValue(add, kSecUseAuthenticationUI, kSecUseAuthenticationUIFail);
    if (!status_ok(SecItemAdd(add, NULL), "add-owned-synthetic-item")) goto cleanup;
    CFDictionarySetValue(query, kSecClass, kSecClassGenericPassword);
    CFDictionarySetValue(query, kSecAttrService, CFSTR("org.seshpeek.synthetic-api-fixture"));
    CFDictionarySetValue(query, kSecAttrAccount, CFSTR("synthetic-not-a-real-account"));
    CFDictionarySetValue(query, kSecMatchSearchList, search);
    CFDictionarySetValue(query, kSecReturnData, kCFBooleanTrue);
    CFDictionarySetValue(query, kSecMatchLimit, kSecMatchLimitOne);
    CFDictionarySetValue(query, kSecUseAuthenticationUI, kSecUseAuthenticationUIFail);
    if (!status_ok(SecItemCopyMatching(query, &result), "read-owned-synthetic-item")) goto cleanup;
    if (!result || CFGetTypeID(result) != CFDataGetTypeID() || !CFEqual(result, data)) goto cleanup;
    puts("PASS normal noninteractive synthetic item round-trip");
    CFRelease(result);
    result = NULL;
    CFDictionaryRemoveValue(query, kSecReturnData);
    CFDictionaryRemoveValue(query, kSecMatchLimit);
    if (!status_ok(SecItemDelete(query), "delete-owned-synthetic-item")) goto cleanup;
    if (SecItemCopyMatching(query, NULL) != errSecItemNotFound) goto cleanup;
    puts("PASS deleted fixture item is absent in owned keychain");
    failed = 0;
cleanup:
    if (result) CFRelease(result);
    if (query) CFRelease(query);
    if (add) CFRelease(add);
    if (data) CFRelease(data);
    if (search) CFRelease(search);
    if (owned) {
        if (!status_ok(SecKeychainDelete(owned), "delete-private-fixture")) failed = 1;
        CFRelease(owned);
    }
    if (after) CFRelease(after);
    after = NULL;
    if (!status_ok(SecKeychainCopySearchList(&after), "final-search-list") ||
        !before || !after || !CFEqual(before, after)) failed = 1;
    OSStatus final_default_status = SecKeychainCopyDefault(&default_after);
    if (final_default_status != default_status ||
        (default_before && (!default_after || !CFEqual(default_before, default_after)))) failed = 1;
    if (after) CFRelease(after);
    if (before) CFRelease(before);
    if (default_before) CFRelease(default_before);
    if (default_after) CFRelease(default_after);
    if (!failed) puts("PASS default/search-list unchanged; private fixture removed; no browser-key proof");
    return failed;
}
