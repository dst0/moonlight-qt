#include "shortcuttranslator.h"

#include <Limelight.h>
#include <QtGlobal>

#include <algorithm>

namespace SdsInput {

namespace {

constexpr uint8_t kShiftMask = 0x03; // ModLShift | ModRShift
constexpr uint8_t kCtrlMask  = 0x0C; // ModLCtrl  | ModRCtrl
constexpr uint8_t kAltMask   = 0x30; // ModLAlt   | ModRAlt
constexpr uint8_t kMetaMask  = 0xC0; // ModLMeta  | ModRMeta

constexpr short kVkBackspace = 0x08;
constexpr short kVkTab       = 0x09;
constexpr short kVkReturn    = 0x0D;
constexpr short kVkPause     = 0x13;
constexpr short kVkCapsLock  = 0x14;
constexpr short kVkEscape    = 0x1B;
constexpr short kVkSpace     = 0x20;
constexpr short kVkPageUp    = 0x21;
constexpr short kVkPageDown  = 0x22;
constexpr short kVkEnd       = 0x23;
constexpr short kVkHome      = 0x24;
constexpr short kVkLeft      = 0x25;
constexpr short kVkUp        = 0x26;
constexpr short kVkRight     = 0x27;
constexpr short kVkDown      = 0x28;
constexpr short kVkDelete    = 0x2E;
constexpr short kVk0         = 0x30;
constexpr short kVkA         = 0x41;
constexpr short kVkLWin      = 0x5B;
constexpr short kVkRWin      = 0x5C;
constexpr short kVkNumPad0   = 0x60;
constexpr short kVkF1        = 0x70;
constexpr short kVkF4        = 0x73;
constexpr short kVkF11       = 0x7A;
constexpr short kVkF13       = 0x7C;
constexpr short kVkLShift    = 0xA0;
constexpr short kVkRShift    = 0xA1;
constexpr short kVkLControl  = 0xA2;
constexpr short kVkRControl  = 0xA3;
constexpr short kVkLMenu     = 0xA4;
constexpr short kVkRMenu     = 0xA5;
constexpr short kVkOemPlus   = 0xBB; // '=' / '+'
constexpr short kVkOemMinus  = 0xBD; // '-' / '_'
constexpr short kVkOemGrave  = 0xC0; // '`' / '~'
constexpr short kVkOemLBrack = 0xDB; // '[' / '{'
constexpr short kVkOemRBrack = 0xDD; // ']' / '}'

struct ModBitSpec
{
    uint8_t bit;
    short rawVk;
    bool extended;
};

constexpr ModBitSpec kModBitSpecs[8] = {
    {1 << 0, kVkLShift,   false},
    {1 << 1, kVkRShift,   false},
    {1 << 2, kVkLControl, false},
    {1 << 3, kVkRControl, true},
    {1 << 4, kVkLMenu,    false},
    {1 << 5, kVkRMenu,    true},
    {1 << 6, kVkLWin,     true},
    {1 << 7, kVkRWin,     true},
};

} // namespace

OsKind osFromString(const QString& name)
{
    const QString lower = name.trimmed().toLower();
    if (lower == QLatin1String("macos") || lower == QLatin1String("darwin")) {
        return OsKind::MacOS;
    }
    if (lower == QLatin1String("linux")) {
        return OsKind::Linux;
    }
    if (lower == QLatin1String("windows") || lower == QLatin1String("win32")) {
        return OsKind::Windows;
    }
    return OsKind::Unknown;
}

QString osToString(OsKind os)
{
    switch (os) {
    case OsKind::MacOS:
        return QStringLiteral("macos");
    case OsKind::Linux:
        return QStringLiteral("linux");
    case OsKind::Windows:
        return QStringLiteral("windows");
    case OsKind::Unknown:
    default:
        return QStringLiteral("unknown");
    }
}

QString osDisplayName(OsKind os)
{
    switch (os) {
    case OsKind::MacOS:
        return QStringLiteral("macOS");
    case OsKind::Linux:
        return QStringLiteral("Linux");
    case OsKind::Windows:
        return QStringLiteral("Windows");
    case OsKind::Unknown:
    default:
        return QStringLiteral("Unknown");
    }
}

OsKind localClientOs()
{
#if defined(Q_OS_DARWIN)
    return OsKind::MacOS;
#elif defined(Q_OS_WIN32)
    return OsKind::Windows;
#elif defined(Q_OS_LINUX)
    return OsKind::Linux;
#else
    return OsKind::Unknown;
#endif
}

ShortcutTranslator::ShortcutTranslator()
    : m_ClientOs(localClientOs())
{
}

void ShortcutTranslator::configure(OsKind clientOs, OsKind hostOs, bool enabled)
{
    m_ClientOs = clientOs;
    m_HostOs = hostOs;
    m_Enabled = enabled;
}

bool ShortcutTranslator::isTranslationActive() const
{
    if (!m_Enabled || m_ClientOs == OsKind::Unknown || m_HostOs == OsKind::Unknown) {
        return false;
    }
    return m_ClientOs != m_HostOs;
}

void ShortcutTranslator::setHostTerminal(bool terminal)
{
    m_HostTerminal = terminal;
}

char ShortcutTranslator::wireModifierMask(uint8_t hostMods)
{
    char mods = 0;
    if (hostMods & kShiftMask) {
        mods |= MODIFIER_SHIFT;
    }
    if (hostMods & kCtrlMask) {
        mods |= MODIFIER_CTRL;
    }
    if (hostMods & kAltMask) {
        mods |= MODIFIER_ALT;
    }
    if (hostMods & kMetaMask) {
        mods |= MODIFIER_META;
    }
    return mods;
}

uint8_t ShortcutTranslator::modifierBitForScancode(SDL_Scancode scancode)
{
    switch (scancode) {
    case SDL_SCANCODE_LSHIFT: return ModLShift;
    case SDL_SCANCODE_RSHIFT: return ModRShift;
    case SDL_SCANCODE_LCTRL:  return ModLCtrl;
    case SDL_SCANCODE_RCTRL:  return ModRCtrl;
    case SDL_SCANCODE_LALT:   return ModLAlt;
    case SDL_SCANCODE_RALT:   return ModRAlt;
    case SDL_SCANCODE_LGUI:   return ModLMeta;
    case SDL_SCANCODE_RGUI:   return ModRMeta;
    default:                  return 0;
    }
}

uint8_t ShortcutTranslator::deferMaskForCurrentPair() const
{
    if (m_ClientOs == OsKind::MacOS &&
        (m_HostOs == OsKind::Linux || m_HostOs == OsKind::Windows)) {
        return kMetaMask | kAltMask;
    }
    if ((m_ClientOs == OsKind::Windows || m_ClientOs == OsKind::Linux) &&
        m_HostOs == OsKind::MacOS) {
        return kCtrlMask | ModLAlt;
    }
    return 0;
}

bool ShortcutTranslator::mapScancodeToHostVk(SDL_Scancode scancode,
                                               short& rawVk,
                                               bool& extended,
                                               bool& nonNormalized)
{
    rawVk = 0;
    extended = false;
    nonNormalized = false;

    if (scancode >= SDL_SCANCODE_1 && scancode <= SDL_SCANCODE_9) {
        rawVk = static_cast<short>((scancode - SDL_SCANCODE_1) + kVk0 + 1);
        return true;
    }
    if (scancode >= SDL_SCANCODE_A && scancode <= SDL_SCANCODE_Z) {
        rawVk = static_cast<short>((scancode - SDL_SCANCODE_A) + kVkA);
        return true;
    }
    if (scancode >= SDL_SCANCODE_F1 && scancode <= SDL_SCANCODE_F12) {
        rawVk = static_cast<short>((scancode - SDL_SCANCODE_F1) + kVkF1);
        return true;
    }
    if (scancode >= SDL_SCANCODE_F13 && scancode <= SDL_SCANCODE_F24) {
        rawVk = static_cast<short>((scancode - SDL_SCANCODE_F13) + kVkF13);
        return true;
    }
    if (scancode >= SDL_SCANCODE_KP_1 && scancode <= SDL_SCANCODE_KP_9) {
        rawVk = static_cast<short>((scancode - SDL_SCANCODE_KP_1) + kVkNumPad0 + 1);
        return true;
    }

    switch (scancode) {
    case SDL_SCANCODE_BACKSPACE:    rawVk = kVkBackspace; return true;
    case SDL_SCANCODE_TAB:          rawVk = kVkTab; return true;
    case SDL_SCANCODE_CLEAR:        rawVk = 0x0C; return true;
    case SDL_SCANCODE_KP_ENTER:     extended = true; [[fallthrough]];
    case SDL_SCANCODE_RETURN:       rawVk = kVkReturn; return true;
    case SDL_SCANCODE_PAUSE:        rawVk = kVkPause; return true;
    case SDL_SCANCODE_CAPSLOCK:     rawVk = kVkCapsLock; return true;
    case SDL_SCANCODE_ESCAPE:       rawVk = kVkEscape; return true;
    case SDL_SCANCODE_SPACE:        rawVk = kVkSpace; return true;
    case SDL_SCANCODE_PAGEUP:       rawVk = kVkPageUp; extended = true; return true;
    case SDL_SCANCODE_PAGEDOWN:     rawVk = kVkPageDown; extended = true; return true;
    case SDL_SCANCODE_END:          rawVk = kVkEnd; extended = true; return true;
    case SDL_SCANCODE_HOME:         rawVk = kVkHome; extended = true; return true;
    case SDL_SCANCODE_LEFT:         rawVk = kVkLeft; extended = true; return true;
    case SDL_SCANCODE_UP:           rawVk = kVkUp; extended = true; return true;
    case SDL_SCANCODE_RIGHT:        rawVk = kVkRight; extended = true; return true;
    case SDL_SCANCODE_DOWN:         rawVk = kVkDown; extended = true; return true;
    case SDL_SCANCODE_SELECT:       rawVk = 0x29; return true;
    case SDL_SCANCODE_EXECUTE:      rawVk = 0x2B; return true;
    case SDL_SCANCODE_PRINTSCREEN:  rawVk = 0x2C; extended = true; return true;
    case SDL_SCANCODE_INSERT:       rawVk = 0x2D; extended = true; return true;
    case SDL_SCANCODE_DELETE:       rawVk = kVkDelete; extended = true; return true;
    case SDL_SCANCODE_HELP:         rawVk = 0x2F; return true;
    case SDL_SCANCODE_KP_0:         rawVk = kVkNumPad0; return true;
    case SDL_SCANCODE_0:            rawVk = kVk0; return true;
    case SDL_SCANCODE_KP_MULTIPLY:  rawVk = 0x6A; return true;
    case SDL_SCANCODE_KP_PLUS:      rawVk = 0x6B; return true;
    case SDL_SCANCODE_KP_COMMA:     rawVk = 0x6C; return true;
    case SDL_SCANCODE_KP_MINUS:     rawVk = 0x6D; return true;
    case SDL_SCANCODE_KP_PERIOD:    rawVk = 0x6E; return true;
    case SDL_SCANCODE_KP_DIVIDE:    rawVk = 0x6F; extended = true; return true;
    case SDL_SCANCODE_NUMLOCKCLEAR: rawVk = 0x90; return true;
    case SDL_SCANCODE_SCROLLLOCK:   rawVk = 0x91; return true;
    case SDL_SCANCODE_LSHIFT:       rawVk = kVkLShift; return true;
    case SDL_SCANCODE_RSHIFT:       rawVk = kVkRShift; return true;
    case SDL_SCANCODE_LCTRL:        rawVk = kVkLControl; return true;
    case SDL_SCANCODE_RCTRL:        rawVk = kVkRControl; extended = true; return true;
    case SDL_SCANCODE_LALT:         rawVk = kVkLMenu; return true;
    case SDL_SCANCODE_RALT:         rawVk = kVkRMenu; extended = true; return true;
    case SDL_SCANCODE_LGUI:         rawVk = kVkLWin; extended = true; return true;
    case SDL_SCANCODE_RGUI:         rawVk = kVkRWin; extended = true; return true;
    case SDL_SCANCODE_APPLICATION:  rawVk = 0x5D; extended = true; return true;
    case SDL_SCANCODE_AC_BACK:      rawVk = 0xA6; extended = true; return true;
    case SDL_SCANCODE_AC_FORWARD:   rawVk = 0xA7; extended = true; return true;
    case SDL_SCANCODE_AC_REFRESH:   rawVk = 0xA8; extended = true; return true;
    case SDL_SCANCODE_AC_STOP:      rawVk = 0xA9; extended = true; return true;
    case SDL_SCANCODE_AC_SEARCH:    rawVk = 0xAA; extended = true; return true;
    case SDL_SCANCODE_AC_BOOKMARKS: rawVk = 0xAB; extended = true; return true;
    case SDL_SCANCODE_AC_HOME:      rawVk = 0xAC; extended = true; return true;
    case SDL_SCANCODE_SEMICOLON:    rawVk = 0xBA; return true;
    case SDL_SCANCODE_EQUALS:       rawVk = kVkOemPlus; return true;
    case SDL_SCANCODE_COMMA:        rawVk = 0xBC; return true;
    case SDL_SCANCODE_MINUS:        rawVk = kVkOemMinus; return true;
    case SDL_SCANCODE_PERIOD:       rawVk = 0xBE; return true;
    case SDL_SCANCODE_SLASH:        rawVk = 0xBF; return true;
    case SDL_SCANCODE_GRAVE:        rawVk = kVkOemGrave; return true;
    case SDL_SCANCODE_LEFTBRACKET:  rawVk = kVkOemLBrack; return true;
    case SDL_SCANCODE_INTERNATIONAL3:
        nonNormalized = true;
        [[fallthrough]];
    case SDL_SCANCODE_BACKSLASH:    rawVk = 0xDC; return true;
    case SDL_SCANCODE_RIGHTBRACKET: rawVk = kVkOemRBrack; return true;
    case SDL_SCANCODE_APOSTROPHE:   rawVk = 0xDE; return true;
    case SDL_SCANCODE_INTERNATIONAL1:
        nonNormalized = true;
        [[fallthrough]];
    case SDL_SCANCODE_NONUSBACKSLASH:
        rawVk = 0xE2; return true;
    case SDL_SCANCODE_LANG1:        rawVk = 0x1C; return true;
    case SDL_SCANCODE_LANG2:        rawVk = 0x1D; return true;
    default:
        return false;
    }
}

void ShortcutTranslator::emitHostEvent(std::vector<HostKeyEvent>& out,
                                       short rawVk,
                                       char action,
                                       bool extended,
                                       char flags)
{
    HostKeyEvent ev;
    ev.keyCode = static_cast<short>(rawVk | 0x8000);
    ev.action = action;
    ev.modifiers = static_cast<char>(wireModifierMask(m_HostMods) | (extended ? MODIFIER_EXTENDED : 0));
    ev.flags = flags;
    out.push_back(ev);
}

void ShortcutTranslator::syncHostModifiers(uint8_t desiredMods, std::vector<HostKeyEvent>& out)
{
    // First release any virtual modifier bits not desired
    for (const ModBitSpec& spec : kModBitSpecs) {
        if ((m_HostMods & spec.bit) != 0 && (desiredMods & spec.bit) == 0) {
            m_HostMods = static_cast<uint8_t>(m_HostMods & ~spec.bit);
            emitHostEvent(out, spec.rawVk, KEY_ACTION_UP, spec.extended, 0);
        }
    }
    // Then press any newly desired virtual modifier bits
    for (const ModBitSpec& spec : kModBitSpecs) {
        if ((m_HostMods & spec.bit) == 0 && (desiredMods & spec.bit) != 0) {
            m_HostMods = static_cast<uint8_t>(m_HostMods | spec.bit);
            emitHostEvent(out, spec.rawVk, KEY_ACTION_DOWN, spec.extended, 0);
        }
    }
}

void ShortcutTranslator::pressMappedKey(SDL_Scancode scancode,
                                        short hostVk,
                                        bool extended,
                                        char flags,
                                        uint8_t desiredMods,
                                        std::vector<HostKeyEvent>& out)
{
    syncHostModifiers(desiredMods, out);
    if (scancode >= 0 && scancode < SDL_NUM_SCANCODES) {
        ActiveKeyState& st = m_ActiveKeys[static_cast<size_t>(scancode)];
        st.active = true;
        st.macroConsumed = false;
        st.hostVk = hostVk;
        st.flags = flags;
        st.extended = extended;
    }
    m_HostKeysDown.push_back({hostVk, flags, extended});
    emitHostEvent(out, hostVk, KEY_ACTION_DOWN, extended, flags);
}

void ShortcutTranslator::tapMacroKey(short rawVk, bool extended, std::vector<HostKeyEvent>& out)
{
    emitHostEvent(out, rawVk, KEY_ACTION_DOWN, extended, 0);
    emitHostEvent(out, rawVk, KEY_ACTION_UP, extended, 0);
}

void ShortcutTranslator::markMacroConsumed(SDL_Scancode scancode)
{
    if (scancode >= 0 && scancode < SDL_NUM_SCANCODES) {
        ActiveKeyState& st = m_ActiveKeys[static_cast<size_t>(scancode)];
        st.active = true;
        st.macroConsumed = true;
        st.hostVk = 0;
        st.flags = 0;
        st.extended = false;
    }
}

bool ShortcutTranslator::processKeyEvent(SDL_Scancode scancode,
                                         bool pressed,
                                         bool repeat,
                                         std::vector<HostKeyEvent>& out)
{
    if (!isTranslationActive()) {
        return false;
    }
    if (repeat && pressed) {
        return true;
    }
    if (scancode < 0 || scancode >= SDL_NUM_SCANCODES) {
        return false;
    }

    const uint8_t modBit = modifierBitForScancode(scancode);
    const uint8_t deferMask = deferMaskForCurrentPair();

    // ---- Modifier press / release ----
    if (modBit != 0) {
        if (pressed) {
            m_PhysMods = static_cast<uint8_t>(m_PhysMods | modBit);

            // Windows -> macOS AltGr guard: LCTRL followed by RALT is AltGr
            if (m_ClientOs == OsKind::Windows && m_HostOs == OsKind::MacOS &&
                (scancode == SDL_SCANCODE_RALT && (m_PhysMods & ModLCtrl) != 0)) {
                m_AltGrActive = true;
                m_DeferredMods = static_cast<uint8_t>(m_DeferredMods & ~ModLCtrl);
                syncHostModifiers(m_PhysMods, out);
                return true;
            }

            if ((deferMask & modBit) != 0 && !m_AltGrActive) {
                m_DeferredMods = static_cast<uint8_t>(m_DeferredMods | modBit);
            }
            else {
                uint8_t target = static_cast<uint8_t>((m_HostMods | modBit));
                syncHostModifiers(target, out);
            }
            return true;
        }
        else {
            m_PhysMods = static_cast<uint8_t>(m_PhysMods & ~modBit);
            m_DeferredMods = static_cast<uint8_t>(m_DeferredMods & ~modBit);

            if (m_HoldRemap == HoldRemap::CmdToLAlt && (m_PhysMods & kMetaMask) == 0) {
                m_HoldRemap = HoldRemap::None;
            }
            if (m_HoldRemap == HoldRemap::LAltToLMeta && (m_PhysMods & ModLAlt) == 0) {
                m_HoldRemap = HoldRemap::None;
            }

            if (m_AltGrActive && (m_PhysMods & (ModLCtrl | ModRAlt)) == 0) {
                m_AltGrActive = false;
            }

            // Compute desired host modifiers still backed by physical modifiers
            uint8_t desired = static_cast<uint8_t>(m_PhysMods & ~deferMask);
            if (m_AltGrActive) {
                desired = m_PhysMods;
            }
            if (m_HoldRemap == HoldRemap::CmdToLAlt && (m_PhysMods & kMetaMask) != 0) {
                desired = static_cast<uint8_t>(desired | ModLAlt);
            }
            else if (m_HoldRemap == HoldRemap::LAltToLMeta && (m_PhysMods & ModLAlt) != 0) {
                desired = static_cast<uint8_t>(desired | ModLMeta);
            }
            else {
                // Keep any active host modifier bits only if the host key(s) held down still rely on
                // an undropped physical modifier; once deferred physical mods release, drop their target bits.
                if (m_ClientOs == OsKind::MacOS &&
                    (m_HostOs == OsKind::Linux || m_HostOs == OsKind::Windows)) {
                    if ((m_HostMods & ModLCtrl) != 0 && (m_PhysMods & (kMetaMask | kAltMask)) != 0 && !m_HostKeysDown.empty()) {
                        desired = static_cast<uint8_t>(desired | ModLCtrl);
                    }
                    if ((m_HostMods & kAltMask) != 0 && (m_PhysMods & kAltMask) != 0) {
                        desired = static_cast<uint8_t>(desired | (m_HostMods & kAltMask & m_PhysMods));
                    }
                }
                else if ((m_ClientOs == OsKind::Windows || m_ClientOs == OsKind::Linux) &&
                         m_HostOs == OsKind::MacOS) {
                    if ((m_HostMods & ModLMeta) != 0 && (m_PhysMods & (kCtrlMask | ModLAlt)) != 0 && !m_HostKeysDown.empty()) {
                        desired = static_cast<uint8_t>(desired | ModLMeta);
                    }
                    if ((m_HostMods & kCtrlMask) != 0 && (m_PhysMods & kCtrlMask) != 0 && !m_HostKeysDown.empty()) {
                        desired = static_cast<uint8_t>(desired | (m_HostMods & kCtrlMask & m_PhysMods));
                    }
                    if ((m_HostMods & ModLAlt) != 0 && (m_PhysMods & (kCtrlMask | ModLAlt)) != 0 && !m_HostKeysDown.empty()) {
                        desired = static_cast<uint8_t>(desired | ModLAlt);
                    }
                }
            }

            syncHostModifiers(desired, out);
            return true;
        }
    }

    // ---- Non-modifier key release ----
    if (!pressed) {
        ActiveKeyState& st = m_ActiveKeys[static_cast<size_t>(scancode)];
        if (!st.active) {
            return false;
        }
        const ActiveKeyState copy = st;
        st = ActiveKeyState{};
        if (copy.macroConsumed) {
            return true;
        }
        // Remove matching entry from m_HostKeysDown
        for (size_t i = 0; i < m_HostKeysDown.size(); ++i) {
            if (m_HostKeysDown[i].hostVk == copy.hostVk &&
                m_HostKeysDown[i].flags == copy.flags &&
                m_HostKeysDown[i].extended == copy.extended) {
                m_HostKeysDown.erase(m_HostKeysDown.begin() + static_cast<ptrdiff_t>(i));
                break;
            }
        }
        emitHostEvent(out, copy.hostVk, KEY_ACTION_UP, copy.extended, copy.flags);
        return true;
    }

    // ---- Non-modifier key press ----
    if (m_ActiveKeys[static_cast<size_t>(scancode)].active) {
        return true;
    }

    if (m_AltGrActive) {
        short rawVk = 0;
        bool ext = false;
        bool nonNorm = false;
        if (!mapScancodeToHostVk(scancode, rawVk, ext, nonNorm)) {
            return false;
        }
        pressMappedKey(scancode, rawVk, ext, nonNorm ? SS_KBE_FLAG_NON_NORMALIZED : 0, m_PhysMods, out);
        return true;
    }

    if (m_ClientOs == OsKind::MacOS &&
        (m_HostOs == OsKind::Linux || m_HostOs == OsKind::Windows)) {
        return handleMacToNonMacKeyDown(scancode, out);
    }
    if ((m_ClientOs == OsKind::Windows || m_ClientOs == OsKind::Linux) &&
        m_HostOs == OsKind::MacOS) {
        return handleNonMacToMacKeyDown(scancode, out);
    }
    if (m_ClientOs == OsKind::Windows && m_HostOs == OsKind::Linux) {
        return handleWindowsToLinuxKeyDown(scancode, out);
    }

    // Fallback passthrough for remaining cross-OS combinations (e.g. Linux -> Windows)
    short rawVk = 0;
    bool ext = false;
    bool nonNorm = false;
    if (!mapScancodeToHostVk(scancode, rawVk, ext, nonNorm)) {
        return false;
    }
    pressMappedKey(scancode, rawVk, ext, nonNorm ? SS_KBE_FLAG_NON_NORMALIZED : 0, m_PhysMods, out);
    return true;
}

bool ShortcutTranslator::handleWindowsToLinuxKeyDown(SDL_Scancode scancode, std::vector<HostKeyEvent>& out)
{
    if (m_HostTerminal &&
        scancode == SDL_SCANCODE_INSERT &&
        (m_PhysMods & kShiftMask) != 0 &&
        (m_PhysMods & (kCtrlMask | kAltMask | kMetaMask)) == 0) {
        pressMappedKey(scancode, kVkA + ('V' - 'A'), false, 0, ModLCtrl | (m_PhysMods & kShiftMask), out);
        return true;
    }
    short rawVk = 0;
    bool ext = false;
    bool nonNorm = false;
    if (!mapScancodeToHostVk(scancode, rawVk, ext, nonNorm)) {
        return false;
    }
    pressMappedKey(scancode, rawVk, ext, nonNorm ? SS_KBE_FLAG_NON_NORMALIZED : 0, m_PhysMods, out);
    return true;
}

bool ShortcutTranslator::handleMacToNonMacKeyDown(SDL_Scancode scancode, std::vector<HostKeyEvent>& out)
{
    const bool hasCmd   = (m_PhysMods & kMetaMask) != 0;
    const bool hasOpt   = (m_PhysMods & kAltMask) != 0;
    const bool hasCtrl  = (m_PhysMods & kCtrlMask) != 0;
    const uint8_t shiftMask = static_cast<uint8_t>(m_PhysMods & kShiftMask);
    const uint8_t ctrlPassthroughMask = static_cast<uint8_t>(m_PhysMods & kCtrlMask);

    // 1. Cmd + Ctrl combinations (e.g. Cmd+Ctrl+F -> F11 fullscreen)
    if (hasCmd && hasCtrl) {
        if (scancode == SDL_SCANCODE_F && !hasOpt && shiftMask == 0) {
            pressMappedKey(scancode, kVkF11, false, 0, 0, out);
            return true;
        }
        short rawVk = 0;
        bool ext = false;
        bool nonNorm = false;
        if (!mapScancodeToHostVk(scancode, rawVk, ext, nonNorm)) {
            return false;
        }
        const uint8_t desired = static_cast<uint8_t>(ctrlPassthroughMask | shiftMask | (m_PhysMods & kAltMask));
        pressMappedKey(scancode, rawVk, ext, nonNorm ? SS_KBE_FLAG_NON_NORMALIZED : 0, desired, out);
        return true;
    }

    // 2. Cmd + <key> (without physical Ctrl)
    if (hasCmd && !hasCtrl) {
        // Line deletion
        if (scancode == SDL_SCANCODE_BACKSPACE && !hasOpt && shiftMask == 0) {
            if (m_HostOs == OsKind::Linux && m_HostTerminal) {
                pressMappedKey(scancode, kVkA + ('U' - 'A'), false, 0, ModLCtrl, out);
                return true;
            }
            // GUI / Windows Terminal macro: Shift+Home, Backspace
            syncHostModifiers(ModLShift, out);
            tapMacroKey(kVkHome, true, out);
            syncHostModifiers(0, out);
            tapMacroKey(kVkBackspace, false, out);
            markMacroConsumed(scancode);
            return true;
        }
        if (scancode == SDL_SCANCODE_DELETE && !hasOpt && shiftMask == 0) {
            if (m_HostOs == OsKind::Linux && m_HostTerminal) {
                pressMappedKey(scancode, kVkA + ('K' - 'A'), false, 0, ModLCtrl, out);
                return true;
            }
            // GUI / Windows Terminal macro: Shift+End, Delete
            syncHostModifiers(ModLShift, out);
            tapMacroKey(kVkEnd, true, out);
            syncHostModifiers(0, out);
            tapMacroKey(kVkDelete, true, out);
            markMacroConsumed(scancode);
            return true;
        }

        // Cmd+Space (when captured & delivered): tap VK_LWIN
        if (scancode == SDL_SCANCODE_SPACE && !hasOpt && shiftMask == 0) {
            syncHostModifiers(0, out);
            tapMacroKey(kVkLWin, true, out);
            markMacroConsumed(scancode);
            return true;
        }

        // Cmd+Tab / Cmd+Shift+Tab -> HoldRemap Alt+Tab
        if (scancode == SDL_SCANCODE_TAB && !hasOpt) {
            m_HoldRemap = HoldRemap::CmdToLAlt;
            const uint8_t desired = static_cast<uint8_t>(ModLAlt | shiftMask);
            pressMappedKey(scancode, kVkTab, false, 0, desired, out);
            return true;
        }

        // Cmd+` -> Linux: HoldRemap Alt+` ; Windows: HoldRemap Alt+Tab
        if (scancode == SDL_SCANCODE_GRAVE && !hasOpt) {
            m_HoldRemap = HoldRemap::CmdToLAlt;
            const uint8_t desired = static_cast<uint8_t>(ModLAlt | shiftMask);
            const short targetVk = (m_HostOs == OsKind::Linux) ? kVkOemGrave : kVkTab;
            pressMappedKey(scancode, targetVk, false, 0, desired, out);
            return true;
        }

        // Cmd+Q -> Alt+F4
        if (scancode == SDL_SCANCODE_Q && !hasOpt && shiftMask == 0) {
            pressMappedKey(scancode, kVkF4, false, 0, ModLAlt, out);
            return true;
        }

        // Line / Document navigation (Ctrl/Meta synced OFF for Home/End!)
        if (scancode == SDL_SCANCODE_LEFT && !hasOpt) {
            pressMappedKey(scancode, kVkHome, true, 0, shiftMask, out);
            return true;
        }
        if (scancode == SDL_SCANCODE_RIGHT && !hasOpt) {
            pressMappedKey(scancode, kVkEnd, true, 0, shiftMask, out);
            return true;
        }
        if (scancode == SDL_SCANCODE_UP && !hasOpt) {
            pressMappedKey(scancode, kVkHome, true, 0, static_cast<uint8_t>(ModLCtrl | shiftMask), out);
            return true;
        }
        if (scancode == SDL_SCANCODE_DOWN && !hasOpt) {
            pressMappedKey(scancode, kVkEnd, true, 0, static_cast<uint8_t>(ModLCtrl | shiftMask), out);
            return true;
        }

        // Find & Replace: Cmd+Opt+F -> GUI Ctrl+H, Terminal Ctrl+Shift+F
        if (scancode == SDL_SCANCODE_F && hasOpt && shiftMask == 0) {
            if (m_HostTerminal) {
                pressMappedKey(scancode, kVkA + ('F' - 'A'), false, 0, ModLCtrl | ModLShift, out);
            }
            else {
                pressMappedKey(scancode, kVkA + ('H' - 'A'), false, 0, ModLCtrl, out);
            }
            return true;
        }

        // Tab cycling: Cmd+Shift+[ / ] -> Ctrl+Shift+Tab / Ctrl+Tab
        if (scancode == SDL_SCANCODE_LEFTBRACKET && shiftMask != 0 && !hasOpt) {
            pressMappedKey(scancode, kVkTab, false, 0, ModLCtrl | ModLShift, out);
            return true;
        }
        if (scancode == SDL_SCANCODE_RIGHTBRACKET && shiftMask != 0 && !hasOpt) {
            pressMappedKey(scancode, kVkTab, false, 0, ModLCtrl, out);
            return true;
        }

        // Clipboard & Terminal-shifted letters: C, V, A, T, W, N, F
        if (scancode == SDL_SCANCODE_V) {
            if (shiftMask != 0 || m_HostTerminal) {
                pressMappedKey(scancode, kVkA + ('V' - 'A'), false, 0, ModLCtrl | ModLShift, out);
                return true;
            }
        }
        if (scancode == SDL_SCANCODE_C && !hasOpt && m_HostTerminal && shiftMask == 0) {
            pressMappedKey(scancode, kVkA + ('C' - 'A'), false, 0, ModLCtrl | ModLShift, out);
            return true;
        }
        if (!hasOpt && m_HostTerminal &&
            (scancode == SDL_SCANCODE_A || scancode == SDL_SCANCODE_T ||
             scancode == SDL_SCANCODE_W || scancode == SDL_SCANCODE_N ||
             scancode == SDL_SCANCODE_F)) {
            const short vk = static_cast<short>(kVkA + (scancode - SDL_SCANCODE_A));
            pressMappedKey(scancode, vk, false, 0, ModLCtrl | ModLShift, out);
            return true;
        }

        // Terminal Zoom In on Linux: Cmd+= -> Ctrl+Shift+=
        if (!hasOpt && m_HostOs == OsKind::Linux && m_HostTerminal && scancode == SDL_SCANCODE_EQUALS) {
            pressMappedKey(scancode, kVkOemPlus, false, 0, ModLCtrl | ModLShift, out);
            return true;
        }

        // General Cmd+<key> -> Ctrl+<key> (preserving Shift and Option)
        short rawVk = 0;
        bool ext = false;
        bool nonNorm = false;
        if (!mapScancodeToHostVk(scancode, rawVk, ext, nonNorm)) {
            return false;
        }
        const uint8_t desired = static_cast<uint8_t>(ModLCtrl | shiftMask | (m_PhysMods & kAltMask));
        pressMappedKey(scancode, rawVk, ext, nonNorm ? SS_KBE_FLAG_NON_NORMALIZED : 0, desired, out);
        return true;
    }

    // 3. Option + <key> (without Cmd or Ctrl)
    if (hasOpt && !hasCtrl) {
        if (scancode == SDL_SCANCODE_LEFT) {
            pressMappedKey(scancode, kVkLeft, true, 0, static_cast<uint8_t>(ModLCtrl | shiftMask), out);
            return true;
        }
        if (scancode == SDL_SCANCODE_RIGHT) {
            pressMappedKey(scancode, kVkRight, true, 0, static_cast<uint8_t>(ModLCtrl | shiftMask), out);
            return true;
        }
        if (scancode == SDL_SCANCODE_UP || scancode == SDL_SCANCODE_DOWN) {
            const short vk = (scancode == SDL_SCANCODE_UP) ? kVkUp : kVkDown;
            const uint8_t desired = static_cast<uint8_t>((m_PhysMods & kAltMask) | shiftMask);
            pressMappedKey(scancode, vk, true, 0, desired, out);
            return true;
        }
        if (scancode == SDL_SCANCODE_BACKSPACE) {
            if (m_HostOs == OsKind::Linux && m_HostTerminal) {
                pressMappedKey(scancode, kVkBackspace, false, 0, static_cast<uint8_t>(ModLAlt | shiftMask), out);
            }
            else {
                pressMappedKey(scancode, kVkBackspace, false, 0, static_cast<uint8_t>(ModLCtrl | shiftMask), out);
            }
            return true;
        }
        if (scancode == SDL_SCANCODE_DELETE) {
            if (m_HostOs == OsKind::Linux && m_HostTerminal) {
                pressMappedKey(scancode, kVkA + ('D' - 'A'), false, 0, static_cast<uint8_t>(ModLAlt | shiftMask), out);
            }
            else {
                pressMappedKey(scancode, kVkDelete, true, 0, static_cast<uint8_t>(ModLCtrl | shiftMask), out);
            }
            return true;
        }

        // Non-navigation Option+<key>: flush physical Alt so Alt+Enter, Option typing work
        short rawVk = 0;
        bool ext = false;
        bool nonNorm = false;
        if (!mapScancodeToHostVk(scancode, rawVk, ext, nonNorm)) {
            return false;
        }
        pressMappedKey(scancode, rawVk, ext, nonNorm ? SS_KBE_FLAG_NON_NORMALIZED : 0, m_PhysMods, out);
        return true;
    }

    // 4. Plain key or physical Ctrl/Shift+<key>
    short rawVk = 0;
    bool ext = false;
    bool nonNorm = false;
    if (!mapScancodeToHostVk(scancode, rawVk, ext, nonNorm)) {
        return false;
    }
    const uint8_t desired = static_cast<uint8_t>(ctrlPassthroughMask | shiftMask);
    pressMappedKey(scancode, rawVk, ext, nonNorm ? SS_KBE_FLAG_NON_NORMALIZED : 0, desired, out);
    return true;
}

bool ShortcutTranslator::handleNonMacToMacKeyDown(SDL_Scancode scancode, std::vector<HostKeyEvent>& out)
{
    const bool hasCtrl  = (m_PhysMods & kCtrlMask) != 0;
    const bool hasLAlt  = (m_PhysMods & ModLAlt) != 0;
    const bool hasMeta  = (m_PhysMods & kMetaMask) != 0;
    const uint8_t shiftMask = static_cast<uint8_t>(m_PhysMods & kShiftMask);
    const uint8_t raltMask  = static_cast<uint8_t>(m_PhysMods & ModRAlt);

    // 1. Standalone Home / End (no Ctrl/Alt/Meta)
    if (!hasCtrl && !hasLAlt && !hasMeta &&
        (scancode == SDL_SCANCODE_HOME || scancode == SDL_SCANCODE_END)) {
        if (m_HostTerminal) {
            const short vk = static_cast<short>(kVkA + ((scancode == SDL_SCANCODE_HOME) ? 0 : ('E' - 'A')));
            pressMappedKey(scancode, vk, false, 0, ModLCtrl, out);
        }
        else {
            const short vk = (scancode == SDL_SCANCODE_HOME) ? kVkLeft : kVkRight;
            pressMappedKey(scancode, vk, true, 0, static_cast<uint8_t>(ModLMeta | shiftMask), out);
        }
        return true;
    }

    // 2. Ctrl + <key> (without LAlt or Meta)
    if (hasCtrl && !hasLAlt && !hasMeta) {
        // Word navigation & word deletion
        if (scancode == SDL_SCANCODE_LEFT) {
            pressMappedKey(scancode, kVkLeft, true, 0, static_cast<uint8_t>(ModLAlt | shiftMask), out);
            return true;
        }
        if (scancode == SDL_SCANCODE_RIGHT) {
            pressMappedKey(scancode, kVkRight, true, 0, static_cast<uint8_t>(ModLAlt | shiftMask), out);
            return true;
        }
        if (scancode == SDL_SCANCODE_BACKSPACE) {
            pressMappedKey(scancode, kVkBackspace, false, 0, static_cast<uint8_t>(ModLAlt | shiftMask), out);
            return true;
        }
        if (scancode == SDL_SCANCODE_DELETE) {
            pressMappedKey(scancode, kVkDelete, true, 0, static_cast<uint8_t>(ModLAlt | shiftMask), out);
            return true;
        }

        // Ctrl+Home / Ctrl+End -> GUI: Cmd+Up/Down; Terminal: raw Home/End
        if (scancode == SDL_SCANCODE_HOME || scancode == SDL_SCANCODE_END) {
            if (m_HostTerminal) {
                const short vk = (scancode == SDL_SCANCODE_HOME) ? kVkHome : kVkEnd;
                pressMappedKey(scancode, vk, true, 0, shiftMask, out);
            }
            else {
                const short vk = (scancode == SDL_SCANCODE_HOME) ? kVkUp : kVkDown;
                pressMappedKey(scancode, vk, true, 0, static_cast<uint8_t>(ModLMeta | shiftMask), out);
            }
            return true;
        }

        // Tab cycling
        if (scancode == SDL_SCANCODE_TAB) {
            pressMappedKey(scancode, kVkTab, false, 0, static_cast<uint8_t>(ModLCtrl | shiftMask), out);
            return true;
        }
        if (scancode == SDL_SCANCODE_PAGEUP || scancode == SDL_SCANCODE_PAGEDOWN) {
            const short vk = (scancode == SDL_SCANCODE_PAGEUP) ? kVkOemLBrack : kVkOemRBrack;
            pressMappedKey(scancode, vk, false, 0, ModLMeta | ModLShift, out);
            return true;
        }

        // Terminal vs GUI rules for Ctrl+C/V/Shift+{C,V,T,W,N,F}/Y/H/=/0/-
        if (scancode == SDL_SCANCODE_C) {
            if (m_HostTerminal) {
                if (shiftMask != 0) {
                    pressMappedKey(scancode, kVkA + ('C' - 'A'), false, 0, ModLMeta, out);
                }
                else {
                    // Terminal SIGINT stays physical Ctrl+C!
                    pressMappedKey(scancode, kVkA + ('C' - 'A'), false, 0, ModLCtrl, out);
                }
            }
            else {
                pressMappedKey(scancode, kVkA + ('C' - 'A'), false, 0, static_cast<uint8_t>(ModLMeta | shiftMask), out);
            }
            return true;
        }

        if (scancode == SDL_SCANCODE_V) {
            if (m_HostTerminal) {
                if (shiftMask != 0 || m_ClientOs == OsKind::Windows) {
                    pressMappedKey(scancode, kVkA + ('V' - 'A'), false, 0, ModLMeta, out);
                }
                else {
                    pressMappedKey(scancode, kVkA + ('V' - 'A'), false, 0, ModLCtrl, out);
                }
            }
            else {
                pressMappedKey(scancode, kVkA + ('V' - 'A'), false, 0, static_cast<uint8_t>(ModLMeta | shiftMask), out);
            }
            return true;
        }

        if (scancode == SDL_SCANCODE_Y && shiftMask == 0) {
            if (m_HostTerminal) {
                pressMappedKey(scancode, kVkA + ('Y' - 'A'), false, 0, ModLCtrl, out);
            }
            else {
                // Redo on macOS is Cmd+Shift+Z
                pressMappedKey(scancode, kVkA + ('Z' - 'A'), false, 0, ModLMeta | ModLShift, out);
            }
            return true;
        }

        if (scancode == SDL_SCANCODE_H && shiftMask == 0) {
            if (m_HostTerminal) {
                pressMappedKey(scancode, kVkA + ('H' - 'A'), false, 0, ModLCtrl, out);
            }
            else {
                // Find & Replace is Cmd+Opt+F (never Cmd+H which hides app!)
                pressMappedKey(scancode, kVkA + ('F' - 'A'), false, 0, ModLMeta | ModLAlt, out);
            }
            return true;
        }

        if (m_HostTerminal && shiftMask != 0 &&
            (scancode == SDL_SCANCODE_T || scancode == SDL_SCANCODE_W ||
             scancode == SDL_SCANCODE_N || scancode == SDL_SCANCODE_F)) {
            const short vk = static_cast<short>(kVkA + (scancode - SDL_SCANCODE_A));
            pressMappedKey(scancode, vk, false, 0, ModLMeta, out);
            return true;
        }

        if (scancode == SDL_SCANCODE_EQUALS || scancode == SDL_SCANCODE_MINUS || scancode == SDL_SCANCODE_0) {
            short rawVk = 0;
            bool ext = false;
            bool nonNorm = false;
            mapScancodeToHostVk(scancode, rawVk, ext, nonNorm);
            pressMappedKey(scancode, rawVk, ext, 0, static_cast<uint8_t>(ModLMeta | shiftMask), out);
            return true;
        }

        // General Ctrl+<key>
        short rawVk = 0;
        bool ext = false;
        bool nonNorm = false;
        if (!mapScancodeToHostVk(scancode, rawVk, ext, nonNorm)) {
            return false;
        }
        if (m_HostTerminal) {
            const uint8_t desired = static_cast<uint8_t>(ModLCtrl | shiftMask | raltMask);
            pressMappedKey(scancode, rawVk, ext, nonNorm ? SS_KBE_FLAG_NON_NORMALIZED : 0, desired, out);
        }
        else {
            const uint8_t desired = static_cast<uint8_t>(ModLMeta | shiftMask | raltMask);
            pressMappedKey(scancode, rawVk, ext, nonNorm ? SS_KBE_FLAG_NON_NORMALIZED : 0, desired, out);
        }
        return true;
    }

    // 3. LAlt + <key> (without Ctrl or Meta)
    if (!hasCtrl && hasLAlt && !hasMeta) {
        if (scancode == SDL_SCANCODE_TAB) {
            m_HoldRemap = HoldRemap::LAltToLMeta;
            pressMappedKey(scancode, kVkTab, false, 0, static_cast<uint8_t>(ModLMeta | shiftMask), out);
            return true;
        }
        if (scancode == SDL_SCANCODE_F4 && shiftMask == 0) {
            pressMappedKey(scancode, kVkA + ('Q' - 'A'), false, 0, ModLMeta, out);
            return true;
        }
        if (scancode == SDL_SCANCODE_LEFT || scancode == SDL_SCANCODE_RIGHT) {
            if (m_HostTerminal) {
                const short vk = (scancode == SDL_SCANCODE_LEFT) ? kVkLeft : kVkRight;
                pressMappedKey(scancode, vk, true, 0, static_cast<uint8_t>(ModLAlt | shiftMask), out);
            }
            else {
                const short vk = (scancode == SDL_SCANCODE_LEFT) ? kVkOemLBrack : kVkOemRBrack;
                pressMappedKey(scancode, vk, false, 0, static_cast<uint8_t>(ModLMeta | shiftMask), out);
            }
            return true;
        }

        short rawVk = 0;
        bool ext = false;
        bool nonNorm = false;
        if (!mapScancodeToHostVk(scancode, rawVk, ext, nonNorm)) {
            return false;
        }
        pressMappedKey(scancode, rawVk, ext, nonNorm ? SS_KBE_FLAG_NON_NORMALIZED : 0, m_PhysMods, out);
        return true;
    }

    // 4. Plain key or Ctrl+Alt / Meta combinations: flush physical mods and pass through
    short rawVk = 0;
    bool ext = false;
    bool nonNorm = false;
    if (!mapScancodeToHostVk(scancode, rawVk, ext, nonNorm)) {
        return false;
    }
    pressMappedKey(scancode, rawVk, ext, nonNorm ? SS_KBE_FLAG_NON_NORMALIZED : 0, m_PhysMods, out);
    return true;
}

void ShortcutTranslator::prepareForPointerEvent(PointerAction action, std::vector<HostKeyEvent>& out)
{
    Q_UNUSED(action);
    if (!isTranslationActive() || m_AltGrActive) {
        return;
    }

    if (m_ClientOs == OsKind::MacOS &&
        (m_HostOs == OsKind::Linux || m_HostOs == OsKind::Windows)) {
        uint8_t desired = static_cast<uint8_t>(m_PhysMods & ~kMetaMask);
        if ((m_PhysMods & kMetaMask) != 0) {
            desired = static_cast<uint8_t>(desired | ModLCtrl);
        }
        syncHostModifiers(desired, out);
    }
    else if ((m_ClientOs == OsKind::Windows || m_ClientOs == OsKind::Linux) &&
             m_HostOs == OsKind::MacOS) {
        uint8_t desired = static_cast<uint8_t>(m_PhysMods & ~kCtrlMask);
        if ((m_PhysMods & kCtrlMask) != 0) {
            desired = static_cast<uint8_t>(desired | ModLMeta);
        }
        syncHostModifiers(desired, out);
    }
}

void ShortcutTranslator::reset(std::vector<HostKeyEvent>& out)
{
    for (auto it = m_HostKeysDown.rbegin(); it != m_HostKeysDown.rend(); ++it) {
        emitHostEvent(out, it->hostVk, KEY_ACTION_UP, it->extended, it->flags);
    }
    m_HostKeysDown.clear();
    syncHostModifiers(0, out);
    m_ActiveKeys.fill(ActiveKeyState{});
    m_PhysMods = 0;
    m_DeferredMods = 0;
    m_HostMods = 0;
    m_HoldRemap = HoldRemap::None;
    m_AltGrActive = false;
}

} // namespace SdsInput
