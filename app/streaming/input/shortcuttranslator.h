#pragma once

#include <SDL_scancode.h>
#include <SDL_keycode.h>

#include <QString>

#include <array>
#include <cstdint>
#include <vector>

namespace SdsInput {

enum class OsKind
{
    MacOS,
    Linux,
    Windows,
    Unknown
};

enum class PointerAction
{
    ButtonDown,
    Wheel
};

struct HostKeyEvent
{
    short keyCode = 0;   // Virtual key code with 0x8000 flag already applied
    char action = 0;     // KEY_ACTION_DOWN or KEY_ACTION_UP
    char modifiers = 0;  // Strictly derived from virtual host modifiers | MODIFIER_EXTENDED
    char flags = 0;      // SS_KBE_FLAG_*
};

OsKind osFromString(const QString& name);
QString osToString(OsKind os);
QString osDisplayName(OsKind os);
OsKind localClientOs();

class ShortcutTranslator
{
public:
    ShortcutTranslator();

    void configure(OsKind clientOs, OsKind hostOs, bool enabled);

    OsKind clientOs() const { return m_ClientOs; }
    OsKind hostOs() const { return m_HostOs; }
    bool isEnabled() const { return m_Enabled; }
    bool isTerminalContext() const { return m_HostTerminal; }

    // True when idiomatic translation rules apply for this client/host OS pair
    bool isTranslationActive() const;

    void setHostTerminal(bool terminal);

    // Processes an SDL key press/release and appends host keyboard events to `out`.
    // Returns true if the translator consumed/handled the event; false if the caller
    // should handle it via the legacy raw keyboard path.
    bool processKeyEvent(SDL_Scancode scancode,
                         bool pressed,
                         bool repeat,
                         std::vector<HostKeyEvent>& out);

    // Ensures deferred modifiers (such as Cmd/Ctrl for Cmd+Click or Option for Option+Drag)
    // are synced onto the host before a mouse click or wheel scroll is sent.
    void prepareForPointerEvent(PointerAction action, std::vector<HostKeyEvent>& out);

    // Releases all virtual host keys and modifiers tracked as down, resetting state.
    void reset(std::vector<HostKeyEvent>& out);

    uint8_t hostModifierMask() const { return m_HostMods; }
    static char wireModifierMask(uint8_t hostMods);

    static bool mapScancodeToHostVk(SDL_Scancode scancode,
                                      short& rawVk,
                                      bool& extended,
                                      bool& nonNormalized);

private:
    enum ModBit : uint8_t
    {
        ModLShift = 1 << 0,
        ModRShift = 1 << 1,
        ModLCtrl  = 1 << 2,
        ModRCtrl  = 1 << 3,
        ModLAlt   = 1 << 4,
        ModRAlt   = 1 << 5,
        ModLMeta  = 1 << 6,
        ModRMeta  = 1 << 7
    };

    enum class HoldRemap
    {
        None,
        CmdToLAlt,    // macOS Cmd+Tab / Cmd+` held as LAlt until Cmd release
        LAltToLMeta   // Win/Linux Alt+Tab held as LMete/Cmd until LAlt release
    };

    struct ActiveKeyState
    {
        bool active = false;
        bool macroConsumed = false;
        short hostVk = 0;
        char flags = 0;
        bool extended = false;
    };

    struct HeldHostKey
    {
        short hostVk = 0;
        char flags = 0;
        bool extended = false;
    };

    static uint8_t modifierBitForScancode(SDL_Scancode scancode);
    uint8_t deferMaskForCurrentPair() const;

    void emitHostEvent(std::vector<HostKeyEvent>& out,
                       short rawVk,
                       char action,
                       bool extended,
                       char flags);
    void syncHostModifiers(uint8_t desiredMods, std::vector<HostKeyEvent>& out);
    void pressMappedKey(SDL_Scancode scancode,
                        short hostVk,
                        bool extended,
                        char flags,
                        uint8_t desiredMods,
                        std::vector<HostKeyEvent>& out);
    void tapMacroKey(short rawVk, bool extended, std::vector<HostKeyEvent>& out);
    void markMacroConsumed(SDL_Scancode scancode);

    bool handleMacToNonMacKeyDown(SDL_Scancode scancode, std::vector<HostKeyEvent>& out);
    bool handleNonMacToMacKeyDown(SDL_Scancode scancode, std::vector<HostKeyEvent>& out);
    bool handleWindowsToLinuxKeyDown(SDL_Scancode scancode, std::vector<HostKeyEvent>& out);

    OsKind m_ClientOs = OsKind::Unknown;
    OsKind m_HostOs = OsKind::Unknown;
    bool m_Enabled = true;
    bool m_HostTerminal = false;

    uint8_t m_PhysMods = 0;
    uint8_t m_DeferredMods = 0;
    uint8_t m_HostMods = 0;
    HoldRemap m_HoldRemap = HoldRemap::None;
    bool m_AltGrActive = false;

    std::array<ActiveKeyState, SDL_NUM_SCANCODES> m_ActiveKeys{};
    std::vector<HeldHostKey> m_HostKeysDown;
};

} // namespace SdsInput
