#include "shortcutprobe.h"

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <shellapi.h>

namespace SdsInput {

namespace {

bool readRegistryDword(HKEY root, const wchar_t* subkey, const wchar_t* valueName, DWORD& outVal)
{
    DWORD size = sizeof(DWORD);
    DWORD type = 0;
    const LONG rc = RegGetValueW(root, subkey, valueName, RRF_RT_REG_DWORD, &type, &outVal, &size);
    return rc == ERROR_SUCCESS;
}

bool readRegistryStringDword(HKEY root, const wchar_t* subkey, const wchar_t* valueName, DWORD& outVal)
{
    wchar_t buf[32] = {};
    DWORD size = sizeof(buf);
    DWORD type = 0;
    const LONG rc = RegGetValueW(root, subkey, valueName, RRF_RT_REG_SZ, &type, buf, &size);
    if (rc != ERROR_SUCCESS) {
        return false;
    }
    outVal = static_cast<DWORD>(_wtoi(buf));
    return true;
}

} // namespace

PlatformShortcutSnapshot probePlatformShortcuts()
{
    PlatformShortcutSnapshot snap;
    snap.clientOs = OsKind::Windows;

    DWORD stickyFlags = 0;
    if (readRegistryStringDword(HKEY_CURRENT_USER, L"Control Panel\\Accessibility\\StickyKeys", L"Flags", stickyFlags)) {
        // Bit 0x04 = SKF_HOTKEYACTIVE (5x Shift hotkey enabled)
        snap.winStickyKeysPrompt = (stickyFlags & 0x04) != 0;
    }

    DWORD snipping = 0;
    if (readRegistryDword(HKEY_CURRENT_USER, L"Control Panel\\Keyboard", L"PrintScreenKeyForSnippingEnabled", snipping)) {
        snap.winPrintScreenSnipping = (snipping != 0);
    }

    DWORD gameBar = 0;
    if (readRegistryDword(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\GameDVR", L"AppCaptureEnabled", gameBar)) {
        snap.winGameBarEnabled = (gameBar != 0);
    }

    return snap;
}

bool requestMacAccessibilityPermission()
{
    return false;
}

bool openMacKeyboardShortcutsSettings()
{
    return false;
}

bool openWindowsKeyboardSettings()
{
    const INT_PTR rc = reinterpret_cast<INT_PTR>(
                ShellExecuteW(nullptr, L"open", L"ms-settings:easeofaccess-keyboard", nullptr, nullptr, SW_SHOWNORMAL));
    return rc > 32;
}

} // namespace SdsInput
