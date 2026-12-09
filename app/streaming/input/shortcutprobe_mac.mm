#include "shortcutprobe.h"

#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <Carbon/Carbon.h>
#import <Security/Security.h>

#include <QHash>
#include <QThread>

namespace SdsInput {

namespace {

constexpr quint32 kInterestCarbonModMask =
        kCarbonCmdKeyMask | kCarbonShiftKeyMask | kCarbonOptionKeyMask | kCarbonControlKeyMask;

bool menuHasProtectedShortcut(NSMenu* menu)
{
    if (!menu) {
        return false;
    }
    for (NSMenuItem* item in [menu itemArray]) {
        if (item.hasSubmenu && menuHasProtectedShortcut(item.submenu)) {
            return true;
        }
        NSString* keyEq = [[item keyEquivalent] lowercaseString];
        if (!keyEq || [keyEq length] == 0) {
            continue;
        }
        NSEventModifierFlags mods = [item keyEquivalentModifierMask];
        if ((mods & NSEventModifierFlagCommand) != 0) {
            if ([keyEq isEqualToString:@"q"] ||
                [keyEq isEqualToString:@"h"] ||
                [keyEq isEqualToString:@"w"] ||
                [keyEq isEqualToString:@"m"]) {
                return true;
            }
        }
    }
    return false;
}

bool queryAdHocSigned()
{
    SecCodeRef code = nullptr;
    if (SecCodeCopySelf(kSecCSDefaultFlags, &code) != errSecSuccess || !code) {
        return false;
    }
    CFDictionaryRef info = nullptr;
    bool adHoc = false;
    if (SecCodeCopySigningInformation(code, kSecCSSigningInformation, &info) == errSecSuccess && info) {
        CFNumberRef flagsNum = (CFNumberRef)CFDictionaryGetValue(info, kSecCodeInfoFlags);
        uint32_t flags = 0;
        if (flagsNum && CFGetTypeID(flagsNum) == CFNumberGetTypeID() &&
            CFNumberGetValue(flagsNum, kCFNumberSInt32Type, &flags)) {
            adHoc = (flags & kSecCodeSignatureAdhoc) != 0;
        }
        CFRelease(info);
    }
    CFRelease(code);
    return adHoc;
}

QHash<quint64, int> readSymbolicIdsFromPrefs()
{
    QHash<quint64, int> idByChord;
    CFPropertyListRef prop = CFPreferencesCopyAppValue(CFSTR("AppleSymbolicHotKeys"),
                                                       CFSTR("com.apple.symbolichotkeys"));
    if (!prop) {
        return idByChord;
    }
    if (CFGetTypeID(prop) == CFDictionaryGetTypeID()) {
        NSDictionary* dict = (NSDictionary*)prop;
        for (id rawKey in dict) {
            if (![rawKey isKindOfClass:[NSString class]]) {
                continue;
            }
            const int hkId = [(NSString*)rawKey intValue];
            id entryObj = [dict objectForKey:rawKey];
            if (![entryObj isKindOfClass:[NSDictionary class]]) {
                continue;
            }
            id valueObj = [(NSDictionary*)entryObj objectForKey:@"value"];
            if (![valueObj isKindOfClass:[NSDictionary class]]) {
                continue;
            }
            id paramsObj = [(NSDictionary*)valueObj objectForKey:@"parameters"];
            if (![paramsObj isKindOfClass:[NSArray class]] || [(NSArray*)paramsObj count] < 3) {
                continue;
            }
            NSArray* params = (NSArray*)paramsObj;
            const int keyCode = [[params objectAtIndex:1] intValue];
            // AppleSymbolicHotKeys plist stores NSEventModifierFlags (1<<17..20), whereas
            // CopySymbolicHotKeys() returns Carbon modifier bits (1<<8,9,11,12).
            const quint64 rawFlags = [[params objectAtIndex:2] unsignedLongLongValue];
            quint32 carbonMods = 0;
            if (rawFlags & NSEventModifierFlagCommand) carbonMods |= kCarbonCmdKeyMask;
            if (rawFlags & NSEventModifierFlagShift)   carbonMods |= kCarbonShiftKeyMask;
            if (rawFlags & NSEventModifierFlagOption)  carbonMods |= kCarbonOptionKeyMask;
            if (rawFlags & NSEventModifierFlagControl) carbonMods |= kCarbonControlKeyMask;
            const quint64 chordKey = (static_cast<quint64>(carbonMods) << 32) | static_cast<quint32>(keyCode);
            idByChord.insert(chordKey, hkId);
        }
    }
    CFRelease(prop);
    return idByChord;
}

int inferDefaultMacSymbolicId(int keyCode, quint32 mods)
{
    if (mods == kCarbonControlKeyMask) {
        switch (keyCode) {
        case 0x7B: return 79; // Ctrl+Left (Move Left a Space)
        case 0x7C: return 81; // Ctrl+Right (Move Right a Space)
        case 0x7E: return 32; // Ctrl+Up (Mission Control)
        case 0x7D: return 33; // Ctrl+Down (App Windows)
        case 0x31: return 60; // Ctrl+Space (Input Source)
        default: break;
        }
    }
    if (mods == (kCarbonControlKeyMask | kCarbonShiftKeyMask)) {
        switch (keyCode) {
        case 0x7B: return 80; // Ctrl+Shift+Left
        case 0x7C: return 82; // Ctrl+Shift+Right
        case 0x7E: return 34; // Ctrl+Shift+Up
        case 0x7D: return 35; // Ctrl+Shift+Down
        default: break;
        }
    }
    if (mods == kCarbonCmdKeyMask) {
        if (keyCode == 0x31) return 64; // Cmd+Space (Spotlight)
        if (keyCode == 0x32) return 27; // Cmd+` (Window cycle)
    }
    if (mods == (kCarbonCmdKeyMask | kCarbonShiftKeyMask)) {
        if (keyCode == 0x14) return 28;  // Cmd+Shift+3
        if (keyCode == 0x15) return 30;  // Cmd+Shift+4
        if (keyCode == 0x17) return 184; // Cmd+Shift+5
    }
    if (mods == (kCarbonCmdKeyMask | kCarbonControlKeyMask | kCarbonShiftKeyMask)) {
        if (keyCode == 0x14) return 29; // Cmd+Ctrl+Shift+3
        if (keyCode == 0x15) return 31; // Cmd+Ctrl+Shift+4
    }
    if (mods == (kCarbonCmdKeyMask | kCarbonOptionKeyMask) && keyCode == 0x02) {
        return 52; // Cmd+Opt+D (Dock hiding)
    }
    return -1;
}

QList<MacSymbolicHotkeyEntry> querySymbolicHotkeys()
{
    QList<MacSymbolicHotkeyEntry> entries;
    const QHash<quint64, int> prefIds = readSymbolicIdsFromPrefs();

    CFArrayRef hotKeys = nullptr;
    if (CopySymbolicHotKeys(&hotKeys) != noErr || !hotKeys) {
        return entries;
    }

    const CFIndex count = CFArrayGetCount(hotKeys);
    for (CFIndex i = 0; i < count; ++i) {
        CFTypeRef elem = CFArrayGetValueAtIndex(hotKeys, i);
        if (!elem || CFGetTypeID(elem) != CFDictionaryGetTypeID()) {
            continue;
        }
        CFDictionaryRef dict = (CFDictionaryRef)elem;
        CFBooleanRef enabledRef = (CFBooleanRef)CFDictionaryGetValue(dict, kHISymbolicHotKeyEnabled);
        if (!enabledRef || !CFBooleanGetValue(enabledRef)) {
            continue;
        }

        CFNumberRef keyRef = (CFNumberRef)CFDictionaryGetValue(dict, kHISymbolicHotKeyCode);
        CFNumberRef modsRef = (CFNumberRef)CFDictionaryGetValue(dict, kHISymbolicHotKeyModifiers);
        int keyCode = -1;
        SInt32 rawMods = 0;
        if (keyRef && CFGetTypeID(keyRef) == CFNumberGetTypeID()) {
            CFNumberGetValue(keyRef, kCFNumberIntType, &keyCode);
        }
        if (modsRef && CFGetTypeID(modsRef) == CFNumberGetTypeID()) {
            CFNumberGetValue(modsRef, kCFNumberSInt32Type, &rawMods);
        }
        // Drop unbound (0xFFFF) and non-standard virtual keycodes
        if (keyCode < 0 || keyCode >= 0x80) {
            continue;
        }
        // On macOS 15+, bit 0x20000 on regular keys (not F-keys or arrows) indicates Fn/Globe,
        // e.g. Globe+Ctrl+C Window Centering, which does not collide with Ctrl+C.
        const bool isArrowOrFnKey = (keyCode >= 0x60);
        if (!isArrowOrFnKey && (static_cast<quint32>(rawMods) & 0x20000u) != 0) {
            continue;
        }

        const quint32 mods = static_cast<quint32>(rawMods) & kInterestCarbonModMask;
        if (mods == 0) {
            continue;
        }

        const quint64 chordKey = (static_cast<quint64>(mods) << 32) | static_cast<quint32>(keyCode);
        int hkId = prefIds.value(chordKey, -1);
        if (hkId < 0) {
            hkId = inferDefaultMacSymbolicId(keyCode, mods);
        }
        if (hkId < 0) {
            continue;
        }

        // Avoid duplicate entries with identical ID & chord
        bool dup = false;
        for (const MacSymbolicHotkeyEntry& existing : entries) {
            if (existing.hotkeyId == hkId &&
                existing.carbonKeyCode == keyCode &&
                existing.carbonModifiers == mods) {
                dup = true;
                break;
            }
        }
        if (dup) {
            continue;
        }

        MacSymbolicHotkeyEntry item;
        item.hotkeyId = hkId;
        item.carbonKeyCode = keyCode;
        item.carbonModifiers = mods;
        item.enabled = true;
        entries.append(std::move(item));
    }

    CFRelease(hotKeys);
    return entries;
}

} // namespace

PlatformShortcutSnapshot probePlatformShortcuts()
{
    PlatformShortcutSnapshot snap;
    snap.clientOs = OsKind::MacOS;

    @autoreleasepool {
        snap.macAccessibilityGranted = AXIsProcessTrusted();
        snap.macSecureEventInput = IsSecureEventInputEnabled();
        snap.macAdHocSigned = queryAdHocSigned();
        snap.macSymbolicHotkeys = querySymbolicHotkeys();

        if ([NSThread isMainThread] && NSApp != nil && [NSApp mainMenu] != nil) {
            snap.macMainMenuHasQuitOrHide = menuHasProtectedShortcut([NSApp mainMenu]);
        }
        else {
            snap.macMainMenuHasQuitOrHide = true;
        }
    }

    return snap;
}

bool requestMacAccessibilityPermission()
{
    @autoreleasepool {
        NSDictionary* opts = [NSDictionary dictionaryWithObject:[NSNumber numberWithBool:YES]
                                                         forKey:(id)kAXTrustedCheckOptionPrompt];
        const bool trusted = AXIsProcessTrustedWithOptions((CFDictionaryRef)opts);
        if (!trusted) {
            NSURL* url = [NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility"];
            [[NSWorkspace sharedWorkspace] openURL:url];
        }
        return trusted;
    }
}

bool openMacKeyboardShortcutsSettings()
{
    @autoreleasepool {
        NSURL* primary = [NSURL URLWithString:@"x-apple.systempreferences:com.apple.Keyboard-Settings.extension"];
        if ([[NSWorkspace sharedWorkspace] openURL:primary]) {
            return true;
        }
        NSURL* fallback = [NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.keyboard?Shortcuts"];
        return [[NSWorkspace sharedWorkspace] openURL:fallback];
    }
}

bool openWindowsKeyboardSettings()
{
    return false;
}

} // namespace SdsInput
