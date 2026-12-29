/*
 * locale.c — Select the UI language at app launch from the system preferred
 * languages and per-app language overrides.
 *
 * Returns: 0 = English (default), 1 = Simplified Chinese, 2 = Traditional Chinese,
 * 3 = Japanese, 4 = Korean.
 *
 * CFBundleCopyLocalizationsForPreferences lets macOS choose among the bundle's
 * en / zh-Hans / zh-Hant / ja / ko localizations using the preferred-language
 * list. It also respects the per-app language setting in System Settings >
 * Language & Region > Applications (stored as AppleLanguages in the app's
 * preferences domain).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <string.h>

enum {
    HM_LANG_EN = 0,
    HM_LANG_ZH_HANS = 1,
    HM_LANG_ZH_HANT = 2,
    HM_LANG_JA = 3,
    HM_LANG_KO = 4,
};

static int hm_lang_from_identifier(const char *id) {
    if (strncmp(id, "zh", 2) == 0) {
        if (strstr(id, "Hant") || strstr(id, "-TW") || strstr(id, "-HK") || strstr(id, "-MO"))
            return HM_LANG_ZH_HANT;
        if (strstr(id, "Hans") || strstr(id, "-CN") || strstr(id, "-SG"))
            return HM_LANG_ZH_HANS;
        return HM_LANG_ZH_HANS;
    }
    if (strncmp(id, "ja", 2) == 0) return HM_LANG_JA;
    if (strncmp(id, "ko", 2) == 0) return HM_LANG_KO;
    if (strncmp(id, "en", 2) == 0) return HM_LANG_EN;
    return -1;
}

int hm_detect_language(void) {
    int result = HM_LANG_EN;

    /* Per-app language override (System Settings > Language & Region > Applications) */
    CFPropertyListRef appLangs = CFPreferencesCopyAppValue(
        CFSTR("AppleLanguages"), kCFPreferencesCurrentApplication);
    CFArrayRef prefs = NULL;
    if (appLangs) {
        if (CFGetTypeID(appLangs) == CFArrayGetTypeID()) {
            prefs = (CFArrayRef)appLangs; /* take ownership of this reference */
        } else {
            CFRelease(appLangs);
        }
    }
    if (!prefs) {
        prefs = CFLocaleCopyPreferredLanguages();
    }
    if (!prefs) return result;

    CFBundleRef bundle = CFBundleGetMainBundle();
    if (bundle) {
        CFArrayRef available = CFBundleCopyBundleLocalizations(bundle);
        if (available) {
            CFArrayRef localizations = CFBundleCopyLocalizationsForPreferences(available, prefs);
            if (localizations) {
                CFIndex count = CFArrayGetCount(localizations);
                if (count > 0) {
                    CFStringRef s = (CFStringRef)CFArrayGetValueAtIndex(localizations, 0);
                    char buf[64];
                    if (CFStringGetCString(s, buf, sizeof buf, kCFStringEncodingUTF8)) {
                        int code = hm_lang_from_identifier(buf);
                        if (code >= 0) result = code;
                    }
                }
                CFRelease(localizations);
            }
            CFRelease(available);
        }
    } else if (CFArrayGetCount(prefs) > 0) {
        CFStringRef s = (CFStringRef)CFArrayGetValueAtIndex(prefs, 0);
        char buf[64];
        if (CFStringGetCString(s, buf, sizeof buf, kCFStringEncodingUTF8)) {
            int code = hm_lang_from_identifier(buf);
            if (code >= 0) result = code;
        }
    }

    CFRelease(prefs);
    return result;
}
