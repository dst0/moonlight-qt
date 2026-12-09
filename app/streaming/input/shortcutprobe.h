#pragma once

#include "streaming/input/shortcutconflicts.h"

namespace SdsInput {

PlatformShortcutSnapshot probePlatformShortcuts();

bool requestMacAccessibilityPermission();
bool openMacKeyboardShortcutsSettings();
bool openWindowsKeyboardSettings();

} // namespace SdsInput
