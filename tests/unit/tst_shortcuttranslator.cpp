#include "streaming/input/shortcuttranslator.h"
#include "tests.h"

#include <Limelight.h>
#include <QTest>

using namespace SdsInput;

namespace {

uint8_t modBitForVk(short vk)
{
    const short raw = static_cast<short>(vk & 0x7FFF);
    switch (raw) {
    case 0xA0: return 1 << 0; // LSHIFT
    case 0xA1: return 1 << 1; // RSHIFT
    case 0xA2: return 1 << 2; // LCONTROL
    case 0xA3: return 1 << 3; // RCONTROL
    case 0xA4: return 1 << 4; // LMENU
    case 0xA5: return 1 << 5; // RMENU
    case 0x5B: return 1 << 6; // LWIN
    case 0x5C: return 1 << 7; // RWIN
    default:   return 0;
    }
}

bool vkIsExtendedDefault(short rawVk)
{
    switch (rawVk) {
    case 0x21: case 0x22: case 0x23: case 0x24:
    case 0x25: case 0x26: case 0x27: case 0x28:
    case 0x2C: case 0x2D: case 0x2E:
    case 0x5B: case 0x5C: case 0x5D:
    case 0xA3: case 0xA5:
        return true;
    default:
        return false;
    }
}

struct WireTracker
{
    uint8_t activeModBits = 0;
    QList<short> heldNonModVks;

    void applyAndVerify(const HostKeyEvent& ev)
    {
        QVERIFY((ev.keyCode & 0x8000) != 0);
        const short rawVk = static_cast<short>(ev.keyCode & 0x7FFF);
        const uint8_t bit = modBitForVk(ev.keyCode);

        if (bit != 0) {
            if (ev.action == KEY_ACTION_DOWN) {
                activeModBits |= bit;
            }
            else {
                QCOMPARE(ev.action, static_cast<char>(KEY_ACTION_UP));
                activeModBits &= ~bit;
            }
        }
        else {
            if (ev.action == KEY_ACTION_DOWN) {
                heldNonModVks.append(rawVk);
            }
            else {
                QCOMPARE(ev.action, static_cast<char>(KEY_ACTION_UP));
                QVERIFY2(heldNonModVks.removeOne(rawVk),
                         qPrintable(QStringLiteral("Released unpressed VK 0x%1").arg(rawVk, 0, 16)));
            }
        }

        // Strict Sunshine synthetic_modifiers invariant: wire modifiers must match active host mods!
        const char expectedMods = static_cast<char>(
                    ShortcutTranslator::wireModifierMask(activeModBits) |
                    (vkIsExtendedDefault(rawVk) ? MODIFIER_EXTENDED : 0));
        QCOMPARE(ev.modifiers, expectedMods);
    }
};

struct Step
{
    SDL_Scancode sc;
    bool down;
};

void runSequence(ShortcutTranslator& tr, WireTracker& wire, std::initializer_list<Step> steps, std::vector<HostKeyEvent>& all)
{
    all.clear();
    for (const Step& s : steps) {
        std::vector<HostKeyEvent> stepOut;
        QVERIFY(tr.processKeyEvent(s.sc, s.down, false, stepOut));
        for (const HostKeyEvent& ev : stepOut) {
            wire.applyAndVerify(ev);
            all.push_back(ev);
        }
    }
}

bool hasKeyDownWithMods(const std::vector<HostKeyEvent>& evs, short rawVk, char expectedBaseMods)
{
    for (const HostKeyEvent& ev : evs) {
        if ((ev.keyCode & 0x7FFF) == rawVk && ev.action == KEY_ACTION_DOWN &&
            (ev.modifiers & (MODIFIER_SHIFT | MODIFIER_CTRL | MODIFIER_ALT | MODIFIER_META)) == expectedBaseMods) {
            return true;
        }
    }
    return false;
}

} // namespace

class TestShortcutTranslator : public QObject
{
    Q_OBJECT

private slots:
    void sameOsAndUnknownAreInactive()
    {
        ShortcutTranslator tr;
        tr.configure(OsKind::MacOS, OsKind::MacOS, true);
        QVERIFY(!tr.isTranslationActive());

        tr.configure(OsKind::Linux, OsKind::Linux, true);
        QVERIFY(!tr.isTranslationActive());

        tr.configure(OsKind::Windows, OsKind::Windows, true);
        QVERIFY(!tr.isTranslationActive());

        tr.configure(OsKind::MacOS, OsKind::Unknown, true);
        QVERIFY(!tr.isTranslationActive());

        tr.configure(OsKind::MacOS, OsKind::Linux, false);
        QVERIFY(!tr.isTranslationActive());
    }

    void macToLinuxGuiAndTerminalMatrix()
    {
        ShortcutTranslator tr;
        tr.configure(OsKind::MacOS, OsKind::Linux, true);
        WireTracker wire;

        // Bare Cmd tap -> suppressed
        std::vector<HostKeyEvent> evs;
        runSequence(tr, wire, {{SDL_SCANCODE_LGUI, true}, {SDL_SCANCODE_LGUI, false}}, evs);
        QVERIFY(evs.empty());
        QCOMPARE(wire.activeModBits, uint8_t(0));
        QVERIFY(wire.heldNonModVks.isEmpty());

        // Physical Ctrl+C passes straight through even while translation is active
        runSequence(tr, wire, {
            {SDL_SCANCODE_LCTRL, true}, {SDL_SCANCODE_C, true}, {SDL_SCANCODE_C, false}, {SDL_SCANCODE_LCTRL, false}
        }, evs);
        QVERIFY(hasKeyDownWithMods(evs, 0x43, MODIFIER_CTRL));

        // GUI Cmd+C -> Ctrl+C ; Terminal Cmd+C -> Ctrl+Shift+C
        tr.setHostTerminal(false);
        runSequence(tr, wire, {
            {SDL_SCANCODE_LGUI, true}, {SDL_SCANCODE_C, true}, {SDL_SCANCODE_C, false}, {SDL_SCANCODE_LGUI, false}
        }, evs);
        QVERIFY(hasKeyDownWithMods(evs, 0x43, MODIFIER_CTRL));

        tr.setHostTerminal(true);
        runSequence(tr, wire, {
            {SDL_SCANCODE_LGUI, true}, {SDL_SCANCODE_C, true}, {SDL_SCANCODE_C, false}, {SDL_SCANCODE_LGUI, false}
        }, evs);
        QVERIFY(hasKeyDownWithMods(evs, 0x43, MODIFIER_CTRL | MODIFIER_SHIFT));

        // Terminal Cmd+V/A/T/W/N/F -> Ctrl+Shift+<key>
        for (SDL_Scancode sc : {SDL_SCANCODE_V, SDL_SCANCODE_A, SDL_SCANCODE_T, SDL_SCANCODE_W, SDL_SCANCODE_N, SDL_SCANCODE_F}) {
            runSequence(tr, wire, {{SDL_SCANCODE_LGUI, true}, {sc, true}, {sc, false}, {SDL_SCANCODE_LGUI, false}}, evs);
            const short expectedVk = static_cast<short>(0x41 + (sc - SDL_SCANCODE_A));
            QVERIFY(hasKeyDownWithMods(evs, expectedVk, MODIFIER_CTRL | MODIFIER_SHIFT));
        }

        // Terminal Cmd+= -> Ctrl+Shift+=
        runSequence(tr, wire, {
            {SDL_SCANCODE_LGUI, true}, {SDL_SCANCODE_EQUALS, true}, {SDL_SCANCODE_EQUALS, false}, {SDL_SCANCODE_LGUI, false}
        }, evs);
        QVERIFY(hasKeyDownWithMods(evs, 0xBB, MODIFIER_CTRL | MODIFIER_SHIFT));

        // Navigation: Cmd+Left -> Home (ZERO Ctrl!), Option+Left -> Ctrl+Left (ZERO Alt!)
        tr.setHostTerminal(false);
        runSequence(tr, wire, {
            {SDL_SCANCODE_LGUI, true}, {SDL_SCANCODE_LEFT, true}, {SDL_SCANCODE_LEFT, false}, {SDL_SCANCODE_LGUI, false}
        }, evs);
        QVERIFY(hasKeyDownWithMods(evs, 0x24, 0));

        runSequence(tr, wire, {
            {SDL_SCANCODE_LALT, true}, {SDL_SCANCODE_LEFT, true}, {SDL_SCANCODE_LEFT, false}, {SDL_SCANCODE_LALT, false}
        }, evs);
        QVERIFY(hasKeyDownWithMods(evs, 0x25, MODIFIER_CTRL));

        // Option+Up -> Alt+Up (IDE move line)
        runSequence(tr, wire, {
            {SDL_SCANCODE_LALT, true}, {SDL_SCANCODE_UP, true}, {SDL_SCANCODE_UP, false}, {SDL_SCANCODE_LALT, false}
        }, evs);
        QVERIFY(hasKeyDownWithMods(evs, 0x26, MODIFIER_ALT));

        // Cmd+Up / Cmd+Shift+Down -> Ctrl+Home / Ctrl+Shift+End
        runSequence(tr, wire, {
            {SDL_SCANCODE_LGUI, true}, {SDL_SCANCODE_UP, true}, {SDL_SCANCODE_UP, false}, {SDL_SCANCODE_LGUI, false}
        }, evs);
        QVERIFY(hasKeyDownWithMods(evs, 0x24, MODIFIER_CTRL));

        runSequence(tr, wire, {
            {SDL_SCANCODE_LGUI, true}, {SDL_SCANCODE_LSHIFT, true}, {SDL_SCANCODE_DOWN, true},
            {SDL_SCANCODE_DOWN, false}, {SDL_SCANCODE_LSHIFT, false}, {SDL_SCANCODE_LGUI, false}
        }, evs);
        QVERIFY(hasKeyDownWithMods(evs, 0x23, MODIFIER_CTRL | MODIFIER_SHIFT));

        // Cmd+Q -> Alt+F4 ; Cmd+Ctrl+F -> F11 ; Cmd+Opt+F -> GUI Ctrl+H / Terminal Ctrl+Shift+F
        runSequence(tr, wire, {
            {SDL_SCANCODE_LGUI, true}, {SDL_SCANCODE_Q, true}, {SDL_SCANCODE_Q, false}, {SDL_SCANCODE_LGUI, false}
        }, evs);
        QVERIFY(hasKeyDownWithMods(evs, 0x73, MODIFIER_ALT));

        runSequence(tr, wire, {
            {SDL_SCANCODE_LGUI, true}, {SDL_SCANCODE_LCTRL, true}, {SDL_SCANCODE_F, true},
            {SDL_SCANCODE_F, false}, {SDL_SCANCODE_LCTRL, false}, {SDL_SCANCODE_LGUI, false}
        }, evs);
        QVERIFY(hasKeyDownWithMods(evs, 0x7A, 0));

        runSequence(tr, wire, {
            {SDL_SCANCODE_LGUI, true}, {SDL_SCANCODE_LALT, true}, {SDL_SCANCODE_F, true},
            {SDL_SCANCODE_F, false}, {SDL_SCANCODE_LALT, false}, {SDL_SCANCODE_LGUI, false}
        }, evs);
        QVERIFY(hasKeyDownWithMods(evs, 0x48, MODIFIER_CTRL));

        // Line delete macros: GUI Cmd+Backspace -> Shift+Home, Backspace ; Linux Terminal -> Ctrl+U
        runSequence(tr, wire, {
            {SDL_SCANCODE_LGUI, true}, {SDL_SCANCODE_BACKSPACE, true}, {SDL_SCANCODE_BACKSPACE, false}, {SDL_SCANCODE_LGUI, false}
        }, evs);
        QVERIFY(hasKeyDownWithMods(evs, 0x24, MODIFIER_SHIFT));
        QVERIFY(hasKeyDownWithMods(evs, 0x08, 0));
        QCOMPARE(wire.activeModBits, uint8_t(0));
        QVERIFY(wire.heldNonModVks.isEmpty());

        tr.setHostTerminal(true);
        runSequence(tr, wire, {
            {SDL_SCANCODE_LGUI, true}, {SDL_SCANCODE_BACKSPACE, true}, {SDL_SCANCODE_BACKSPACE, false}, {SDL_SCANCODE_LGUI, false}
        }, evs);
        QVERIFY(hasKeyDownWithMods(evs, 0x55, MODIFIER_CTRL));

        // Option+Delete Linux Terminal -> Alt+D
        runSequence(tr, wire, {
            {SDL_SCANCODE_LALT, true}, {SDL_SCANCODE_DELETE, true}, {SDL_SCANCODE_DELETE, false}, {SDL_SCANCODE_LALT, false}
        }, evs);
        QVERIFY(hasKeyDownWithMods(evs, 0x44, MODIFIER_ALT));

        QCOMPARE(wire.activeModBits, uint8_t(0));
        QVERIFY(wire.heldNonModVks.isEmpty());
    }

    void midChordOutOfOrderAndFocusFlipConsistency()
    {
        ShortcutTranslator tr;
        tr.configure(OsKind::MacOS, OsKind::Linux, true);
        WireTracker wire;

        // Mid-chord: Cmd down -> Left (Home) -> C (Ctrl+C), then out-of-order release (Cmd up BEFORE C up),
        // plus focus_context flip mid-hold! Must still release C cleanly with 0 stuck keys.
        std::vector<HostKeyEvent> evs;
        runSequence(tr, wire, {
            {SDL_SCANCODE_LGUI, true},
            {SDL_SCANCODE_LEFT, true},
            {SDL_SCANCODE_LEFT, false},
            {SDL_SCANCODE_C, true}
        }, evs);
        QVERIFY(hasKeyDownWithMods(evs, 0x24, 0));
        QVERIFY(hasKeyDownWithMods(evs, 0x43, MODIFIER_CTRL));

        tr.setHostTerminal(true);
        runSequence(tr, wire, {
            {SDL_SCANCODE_LGUI, false},
            {SDL_SCANCODE_C, false}
        }, evs);
        QCOMPARE(wire.activeModBits, uint8_t(0));
        QVERIFY(wire.heldNonModVks.isEmpty());
    }

    void holdRemapCmdTabAndPointerFlush()
    {
        ShortcutTranslator tr;
        tr.configure(OsKind::MacOS, OsKind::Windows, true);
        WireTracker wire;

        // HoldRemap: Cmd+Tab holds Alt across multiple Tab taps until Cmd released
        std::vector<HostKeyEvent> evs;
        runSequence(tr, wire, {
            {SDL_SCANCODE_LGUI, true},
            {SDL_SCANCODE_TAB, true},
            {SDL_SCANCODE_TAB, false},
            {SDL_SCANCODE_TAB, true},
            {SDL_SCANCODE_TAB, false}
        }, evs);
        QVERIFY((wire.activeModBits & (1 << 4)) != 0); // LAlt still held for switcher!
        QVERIFY(hasKeyDownWithMods(evs, 0x09, MODIFIER_ALT));

        runSequence(tr, wire, {{SDL_SCANCODE_LGUI, false}}, evs);
        QCOMPARE(wire.activeModBits, uint8_t(0));
        QVERIFY(wire.heldNonModVks.isEmpty());

        // Pointer flush: Cmd+Click -> Ctrl flushed onto host
        runSequence(tr, wire, {{SDL_SCANCODE_LGUI, true}}, evs);
        std::vector<HostKeyEvent> ptrOut;
        tr.prepareForPointerEvent(PointerAction::ButtonDown, ptrOut);
        for (const HostKeyEvent& ev : ptrOut) {
            wire.applyAndVerify(ev);
        }
        QVERIFY((wire.activeModBits & (1 << 2)) != 0); // LControl active for click
        runSequence(tr, wire, {{SDL_SCANCODE_LGUI, false}}, evs);
        QCOMPARE(wire.activeModBits, uint8_t(0));
    }

    void windowsAndLinuxToMacOsMatrixAndAltGr()
    {
        ShortcutTranslator tr;
        tr.configure(OsKind::Windows, OsKind::MacOS, true);
        WireTracker wire;

        // GUI Ctrl+C -> Cmd+C (LWIN), Ctrl+Y -> Cmd+Shift+Z, Ctrl+H -> Cmd+Opt+F, Home -> Cmd+Left
        std::vector<HostKeyEvent> evs;
        runSequence(tr, wire, {
            {SDL_SCANCODE_LCTRL, true}, {SDL_SCANCODE_C, true}, {SDL_SCANCODE_C, false}, {SDL_SCANCODE_LCTRL, false}
        }, evs);
        QVERIFY(hasKeyDownWithMods(evs, 0x43, MODIFIER_META));

        runSequence(tr, wire, {
            {SDL_SCANCODE_LCTRL, true}, {SDL_SCANCODE_Y, true}, {SDL_SCANCODE_Y, false}, {SDL_SCANCODE_LCTRL, false}
        }, evs);
        QVERIFY(hasKeyDownWithMods(evs, 0x5A, MODIFIER_META | MODIFIER_SHIFT));

        runSequence(tr, wire, {
            {SDL_SCANCODE_LCTRL, true}, {SDL_SCANCODE_H, true}, {SDL_SCANCODE_H, false}, {SDL_SCANCODE_LCTRL, false}
        }, evs);
        QVERIFY(hasKeyDownWithMods(evs, 0x46, MODIFIER_META | MODIFIER_ALT));

        runSequence(tr, wire, {{SDL_SCANCODE_HOME, true}, {SDL_SCANCODE_HOME, false}}, evs);
        QVERIFY(hasKeyDownWithMods(evs, 0x25, MODIFIER_META));

        // Terminal: Ctrl+C -> SIGINT Ctrl+C, Ctrl+Shift+C -> Cmd+C, Home -> Ctrl+A, Ctrl+V Win -> Cmd+V
        tr.setHostTerminal(true);
        runSequence(tr, wire, {
            {SDL_SCANCODE_LCTRL, true}, {SDL_SCANCODE_C, true}, {SDL_SCANCODE_C, false}, {SDL_SCANCODE_LCTRL, false}
        }, evs);
        QVERIFY(hasKeyDownWithMods(evs, 0x43, MODIFIER_CTRL));

        runSequence(tr, wire, {
            {SDL_SCANCODE_LCTRL, true}, {SDL_SCANCODE_LSHIFT, true}, {SDL_SCANCODE_C, true},
            {SDL_SCANCODE_C, false}, {SDL_SCANCODE_LSHIFT, false}, {SDL_SCANCODE_LCTRL, false}
        }, evs);
        QVERIFY(hasKeyDownWithMods(evs, 0x43, MODIFIER_META));

        runSequence(tr, wire, {{SDL_SCANCODE_HOME, true}, {SDL_SCANCODE_HOME, false}}, evs);
        QVERIFY(hasKeyDownWithMods(evs, 0x41, MODIFIER_CTRL));

        runSequence(tr, wire, {
            {SDL_SCANCODE_LCTRL, true}, {SDL_SCANCODE_V, true}, {SDL_SCANCODE_V, false}, {SDL_SCANCODE_LCTRL, false}
        }, evs);
        QVERIFY(hasKeyDownWithMods(evs, 0x56, MODIFIER_META));

        // Linux client -> macOS Terminal: Ctrl+V stays raw Ctrl+V
        tr.configure(OsKind::Linux, OsKind::MacOS, true);
        tr.setHostTerminal(true);
        runSequence(tr, wire, {
            {SDL_SCANCODE_LCTRL, true}, {SDL_SCANCODE_V, true}, {SDL_SCANCODE_V, false}, {SDL_SCANCODE_LCTRL, false}
        }, evs);
        QVERIFY(hasKeyDownWithMods(evs, 0x56, MODIFIER_CTRL));

        // Windows AltGr guard: LCTRL + RALT passes through raw without turning LCTRL into Cmd!
        tr.configure(OsKind::Windows, OsKind::MacOS, true);
        tr.setHostTerminal(false);
        runSequence(tr, wire, {
            {SDL_SCANCODE_LCTRL, true}, {SDL_SCANCODE_RALT, true}, {SDL_SCANCODE_Q, true},
            {SDL_SCANCODE_Q, false}, {SDL_SCANCODE_RALT, false}, {SDL_SCANCODE_LCTRL, false}
        }, evs);
        QVERIFY(hasKeyDownWithMods(evs, 0x51, MODIFIER_CTRL | MODIFIER_ALT));

        QCOMPARE(wire.activeModBits, uint8_t(0));
        QVERIFY(wire.heldNonModVks.isEmpty());
    }

    void resetReleasesAllHeldKeysAndMods()
    {
        ShortcutTranslator tr;
        tr.configure(OsKind::MacOS, OsKind::Linux, true);
        WireTracker wire;

        std::vector<HostKeyEvent> evs;
        runSequence(tr, wire, {
            {SDL_SCANCODE_LGUI, true}, {SDL_SCANCODE_TAB, true}, {SDL_SCANCODE_A, true}
        }, evs);
        QVERIFY(wire.activeModBits != 0 || !wire.heldNonModVks.isEmpty());

        std::vector<HostKeyEvent> resetOut;
        tr.reset(resetOut);
        for (const HostKeyEvent& ev : resetOut) {
            wire.applyAndVerify(ev);
        }
        QCOMPARE(wire.activeModBits, uint8_t(0));
        QVERIFY(wire.heldNonModVks.isEmpty());
    }
};

int runShortcutTranslatorTests(int argc, char** argv)
{
    TestShortcutTranslator test;
    return QTest::qExec(&test, argc, argv);
}

#include "tst_shortcuttranslator.moc"
