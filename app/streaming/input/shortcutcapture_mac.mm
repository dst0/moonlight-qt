#include "shortcutcapture.h"

#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <Carbon/Carbon.h>

#include <QElapsedTimer>
#include <QSet>
#include <QVector>

#include <atomic>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <time.h>
#include <unistd.h>

namespace SdsInput {

namespace {

constexpr int kMaxInterceptRules = 64;
constexpr int kRingCapacity = 128; // Must be power of 2
constexpr quint64 kTimeoutWindowNs = 10ULL * 1000000000ULL;

constexpr quint32 kNormalizedCarbonMask =
        kCarbonCmdKeyMask | kCarbonShiftKeyMask | kCarbonOptionKeyMask | kCarbonControlKeyMask;

struct CompactRule
{
    int keyCode = -1;
    quint32 carbonMods = 0;
};

struct TapQueuedKey
{
    uint16_t macKeyCode = 0;
    quint32 carbonMods = 0;
    bool pressed = false;
    bool repeat = false;
    uint32_t timestampMs = 0;
};

// Pure table converting macOS HIToolbox virtual keycodes (CGKeyCode) to SDL_Scancode.
// Zero allocations, safe inside lock-free CGEventTap callback or main thread drain.
SDL_Scancode macKeyCodeToSdlScancode(uint16_t keyCode)
{
    switch (keyCode) {
    case 0x00: return SDL_SCANCODE_A;
    case 0x01: return SDL_SCANCODE_S;
    case 0x02: return SDL_SCANCODE_D;
    case 0x03: return SDL_SCANCODE_F;
    case 0x04: return SDL_SCANCODE_H;
    case 0x05: return SDL_SCANCODE_G;
    case 0x06: return SDL_SCANCODE_Z;
    case 0x07: return SDL_SCANCODE_X;
    case 0x08: return SDL_SCANCODE_C;
    case 0x09: return SDL_SCANCODE_V;
    case 0x0B: return SDL_SCANCODE_B;
    case 0x0C: return SDL_SCANCODE_Q;
    case 0x0D: return SDL_SCANCODE_W;
    case 0x0E: return SDL_SCANCODE_E;
    case 0x0F: return SDL_SCANCODE_R;
    case 0x10: return SDL_SCANCODE_Y;
    case 0x11: return SDL_SCANCODE_T;
    case 0x12: return SDL_SCANCODE_1;
    case 0x13: return SDL_SCANCODE_2;
    case 0x14: return SDL_SCANCODE_3;
    case 0x15: return SDL_SCANCODE_4;
    case 0x16: return SDL_SCANCODE_6;
    case 0x17: return SDL_SCANCODE_5;
    case 0x18: return SDL_SCANCODE_EQUALS;
    case 0x19: return SDL_SCANCODE_9;
    case 0x1A: return SDL_SCANCODE_7;
    case 0x1B: return SDL_SCANCODE_MINUS;
    case 0x1C: return SDL_SCANCODE_8;
    case 0x1D: return SDL_SCANCODE_0;
    case 0x1E: return SDL_SCANCODE_RIGHTBRACKET;
    case 0x1F: return SDL_SCANCODE_O;
    case 0x20: return SDL_SCANCODE_U;
    case 0x21: return SDL_SCANCODE_LEFTBRACKET;
    case 0x22: return SDL_SCANCODE_I;
    case 0x23: return SDL_SCANCODE_P;
    case 0x24: return SDL_SCANCODE_RETURN;
    case 0x25: return SDL_SCANCODE_L;
    case 0x26: return SDL_SCANCODE_J;
    case 0x27: return SDL_SCANCODE_APOSTROPHE;
    case 0x28: return SDL_SCANCODE_K;
    case 0x29: return SDL_SCANCODE_SEMICOLON;
    case 0x2A: return SDL_SCANCODE_BACKSLASH;
    case 0x2B: return SDL_SCANCODE_COMMA;
    case 0x2C: return SDL_SCANCODE_SLASH;
    case 0x2D: return SDL_SCANCODE_N;
    case 0x2E: return SDL_SCANCODE_M;
    case 0x2F: return SDL_SCANCODE_PERIOD;
    case 0x30: return SDL_SCANCODE_TAB;
    case 0x31: return SDL_SCANCODE_SPACE;
    case 0x32: return SDL_SCANCODE_GRAVE;
    case 0x33: return SDL_SCANCODE_BACKSPACE;
    case 0x35: return SDL_SCANCODE_ESCAPE;
    case 0x60: return SDL_SCANCODE_F5;
    case 0x61: return SDL_SCANCODE_F6;
    case 0x62: return SDL_SCANCODE_F7;
    case 0x63: return SDL_SCANCODE_F3;
    case 0x64: return SDL_SCANCODE_F8;
    case 0x65: return SDL_SCANCODE_F9;
    case 0x67: return SDL_SCANCODE_F11;
    case 0x6D: return SDL_SCANCODE_F10;
    case 0x6F: return SDL_SCANCODE_F12;
    case 0x73: return SDL_SCANCODE_HOME;
    case 0x74: return SDL_SCANCODE_PAGEUP;
    case 0x75: return SDL_SCANCODE_DELETE;
    case 0x76: return SDL_SCANCODE_F4;
    case 0x77: return SDL_SCANCODE_END;
    case 0x78: return SDL_SCANCODE_F2;
    case 0x79: return SDL_SCANCODE_PAGEDOWN;
    case 0x7A: return SDL_SCANCODE_F1;
    case 0x7B: return SDL_SCANCODE_LEFT;
    case 0x7C: return SDL_SCANCODE_RIGHT;
    case 0x7D: return SDL_SCANCODE_DOWN;
    case 0x7E: return SDL_SCANCODE_UP;
    default:   return SDL_SCANCODE_UNKNOWN;
    }
}

quint32 cgFlagsToCarbonMask(CGEventFlags flags)
{
    quint32 out = 0;
    if (flags & kCGEventFlagMaskCommand) {
        out |= kCarbonCmdKeyMask;
    }
    if (flags & kCGEventFlagMaskShift) {
        out |= kCarbonShiftKeyMask;
    }
    if (flags & kCGEventFlagMaskAlternate) {
        out |= kCarbonOptionKeyMask;
    }
    if (flags & kCGEventFlagMaskControl) {
        out |= kCarbonControlKeyMask;
    }
    return out;
}

uint16_t carbonMaskToSdlMod(quint32 mods)
{
    uint16_t out = 0;
    if (mods & kCarbonCmdKeyMask) {
        out |= KMOD_LGUI;
    }
    if (mods & kCarbonShiftKeyMask) {
        out |= KMOD_LSHIFT;
    }
    if (mods & kCarbonOptionKeyMask) {
        out |= KMOD_LALT;
    }
    if (mods & kCarbonControlKeyMask) {
        out |= KMOD_LCTRL;
    }
    return out;
}

bool shouldSuppressMenuItem(NSMenuItem* item)
{
    if (!item) {
        return false;
    }
    NSString* keyEq = [[item keyEquivalent] lowercaseString];
    if (!keyEq || [keyEq length] == 0) {
        return false;
    }
    const NSEventModifierFlags mods = [item keyEquivalentModifierMask];
    if ((mods & NSEventModifierFlagCommand) == 0) {
        return false;
    }
    if ([keyEq isEqualToString:@"q"] ||
        [keyEq isEqualToString:@"h"] ||
        [keyEq isEqualToString:@"w"] ||
        [keyEq isEqualToString:@"m"] ||
        [keyEq isEqualToString:@","]) {
        return true;
    }
    if ([keyEq isEqualToString:@"f"] && (mods & NSEventModifierFlagControl) != 0) {
        return true;
    }
    return false;
}

struct StashedMenuItem
{
    NSMenuItem* item = nil; // Retained
    NSString* savedKeyEquivalent = nil; // Retained copy
    NSEventModifierFlags savedMods = 0;
};

} // namespace

// Shared atomic state accessed exclusively by the lock-free CGEventTap callback
// and mutated safely from the main thread via double-buffered rules + SPSC ring.
struct TapSharedState
{
    std::atomic<bool> active{false};
    std::atomic<bool> permanentlyDisabled{false};
    std::atomic<bool> timeoutNoticePending{false};
    std::atomic<bool> stopRequested{false};

    // Double-buffered immutable rule tables
    CompactRule rules[2][kMaxInterceptRules] = {};
    std::atomic<int> ruleCount[2] = {{0}, {0}};
    std::atomic<int> activeRuleBank{0};

    // 256-bit swallowed keyDown mask owned exclusively by the tap callback thread
    // (or reset when tap is stopped)
    uint64_t swallowedMask[4] = {0, 0, 0, 0};

    // Timeout circuit breaker (up to 3 timeouts in 10 seconds), owned by tap callback thread
    quint64 timeoutTimestampsNs[3] = {0, 0, 0};
    int timeoutIdx = 0;

    // Lock-free SPSC ring buffer (producer: tap callback, consumer: SDL main thread)
    TapQueuedKey ring[kRingCapacity] = {};
    std::atomic<uint32_t> writePos{0};
    std::atomic<uint32_t> readPos{0};

    int wakePipeFds[2] = {-1, -1};
    CFMachPortRef tapPort = nullptr;
    CFRunLoopRef tapRunLoop = nullptr;

    void setSwallowed(uint16_t keyCode, bool down)
    {
        if (keyCode >= 256) {
            return;
        }
        const int word = keyCode >> 6;
        const uint64_t bit = 1ULL << (keyCode & 63);
        if (down) {
            swallowedMask[word] |= bit;
        }
        else {
            swallowedMask[word] &= ~bit;
        }
    }

    bool isSwallowed(uint16_t keyCode) const
    {
        if (keyCode >= 256) {
            return false;
        }
        const int word = keyCode >> 6;
        const uint64_t bit = 1ULL << (keyCode & 63);
        return (swallowedMask[word] & bit) != 0;
    }

    bool pushKey(const TapQueuedKey& k)
    {
        const uint32_t w = writePos.load(std::memory_order_relaxed);
        const uint32_t r = readPos.load(std::memory_order_acquire);
        if (w - r >= kRingCapacity) {
            return false;
        }
        ring[w & (kRingCapacity - 1)] = k;
        writePos.store(w + 1, std::memory_order_release);

        if (wakePipeFds[1] >= 0) {
            const uint8_t b = 1;
            if (::write(wakePipeFds[1], &b, 1) < 0) {
                // Non-blocking pipe may already be full/notified
            }
        }
        return true;
    }

    bool popKey(TapQueuedKey& out)
    {
        const uint32_t r = readPos.load(std::memory_order_relaxed);
        const uint32_t w = writePos.load(std::memory_order_acquire);
        if (r == w) {
            return false;
        }
        out = ring[r & (kRingCapacity - 1)];
        readPos.store(r + 1, std::memory_order_release);
        return true;
    }
};

static void releaseSwallowedKeys(TapSharedState* st)
{
    const uint32_t nowMs = static_cast<uint32_t>(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000ULL);
    for (int word = 0; word < 4; ++word) {
        uint64_t bits = st->swallowedMask[word];
        if (bits == 0) {
            continue;
        }
        st->swallowedMask[word] = 0;
        while (bits != 0) {
            const int bit = __builtin_ctzll(bits);
            bits &= (bits - 1);
            TapQueuedKey k;
            k.macKeyCode = static_cast<uint16_t>((word << 6) + bit);
            k.carbonMods = 0;
            k.pressed = false;
            k.repeat = false;
            k.timestampMs = nowMs;
            st->pushKey(k);
        }
    }
}

static CGEventRef shortcutEventTapCallback(CGEventTapProxy /*proxy*/,
                                           CGEventType type,
                                           CGEventRef event,
                                           void* userInfo)
{
    TapSharedState* st = static_cast<TapSharedState*>(userInfo);
    if (!st) {
        return event;
    }

    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
        if (!st->active.load(std::memory_order_acquire) ||
            st->permanentlyDisabled.load(std::memory_order_acquire)) {
            st->swallowedMask[0] = 0;
            st->swallowedMask[1] = 0;
            st->swallowedMask[2] = 0;
            st->swallowedMask[3] = 0;
            return event;
        }
        releaseSwallowedKeys(st);
        const quint64 nowNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        const quint64 oldest = st->timeoutTimestampsNs[st->timeoutIdx];
        st->timeoutTimestampsNs[st->timeoutIdx] = nowNs;
        st->timeoutIdx = (st->timeoutIdx + 1) % 3;

        if (oldest != 0 && (nowNs - oldest) < kTimeoutWindowNs) {
            st->active.store(false, std::memory_order_release);
            st->permanentlyDisabled.store(true, std::memory_order_release);
            st->timeoutNoticePending.store(true, std::memory_order_release);
            if (st->tapPort) {
                CGEventTapEnable(st->tapPort, false);
            }
        }
        else if (st->tapPort) {
            CGEventTapEnable(st->tapPort, true);
        }
        return event;
    }

    if (!st->active.load(std::memory_order_acquire)) {
        if (st->swallowedMask[0] | st->swallowedMask[1] | st->swallowedMask[2] | st->swallowedMask[3]) {
            st->swallowedMask[0] = 0;
            st->swallowedMask[1] = 0;
            st->swallowedMask[2] = 0;
            st->swallowedMask[3] = 0;
        }
        return event;
    }

    if (type != kCGEventKeyDown && type != kCGEventKeyUp) {
        return event;
    }

    const int64_t rawKey = CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode);
    if (rawKey < 0 || rawKey >= 256) {
        return event;
    }
    const uint16_t keyCode = static_cast<uint16_t>(rawKey);
    const CGEventFlags flags = CGEventGetFlags(event);
    const quint32 carbonMods = cgFlagsToCarbonMask(flags) & kNormalizedCarbonMask;

    // Hardcoded immutable passthrough: Ctrl+Alt+Shift+* (Moonlight escape/control combos)
    // and Cmd+Option+Esc (macOS Force Quit) are NEVER swallowed.
    if ((carbonMods & (kCarbonControlKeyMask | kCarbonOptionKeyMask | kCarbonShiftKeyMask)) ==
        (kCarbonControlKeyMask | kCarbonOptionKeyMask | kCarbonShiftKeyMask)) {
        return event;
    }
    if (keyCode == 0x35 &&
        (carbonMods & (kCarbonCmdKeyMask | kCarbonOptionKeyMask)) == (kCarbonCmdKeyMask | kCarbonOptionKeyMask)) {
        return event;
    }

    if (type == kCGEventKeyUp) {
        if (!st->isSwallowed(keyCode)) {
            return event;
        }
        st->setSwallowed(keyCode, false);
        TapQueuedKey k;
        k.macKeyCode = keyCode;
        k.carbonMods = carbonMods;
        k.pressed = false;
        k.repeat = false;
        k.timestampMs = static_cast<uint32_t>(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000ULL);
        st->pushKey(k);
        return nullptr;
    }

    const bool isRepeat = CGEventGetIntegerValueField(event, kCGKeyboardEventAutorepeat) != 0;
    if (isRepeat && st->isSwallowed(keyCode)) {
        return nullptr;
    }

    const int bank = st->activeRuleBank.load(std::memory_order_acquire);
    const int count = st->ruleCount[bank].load(std::memory_order_acquire);
    bool matched = false;
    for (int i = 0; i < count; ++i) {
        const CompactRule& rule = st->rules[bank][i];
        if (rule.keyCode == static_cast<int>(keyCode) && rule.carbonMods == carbonMods) {
            matched = true;
            break;
        }
    }
    if (!matched) {
        return event;
    }

    // Must be mappable to SDL_Scancode so the key never drops into a black hole
    if (macKeyCodeToSdlScancode(keyCode) == SDL_SCANCODE_UNKNOWN) {
        return event;
    }

    st->setSwallowed(keyCode, true);
    TapQueuedKey k;
    k.macKeyCode = keyCode;
    k.carbonMods = carbonMods;
    k.pressed = true;
    k.repeat = isRepeat;
    k.timestampMs = static_cast<uint32_t>(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000ULL);
    st->pushKey(k);
    return nullptr;
}

static void* tapThreadEntry(void* arg)
{
    pthread_setname_np("SdsShortcutTap");
    (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    TapSharedState* st = static_cast<TapSharedState*>(arg);
    if (!st) {
        return nullptr;
    }

    const CGEventMask mask = CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventKeyUp);
    CFMachPortRef port = CGEventTapCreate(kCGHIDEventTap,
                                          kCGHeadInsertEventTap,
                                          kCGEventTapOptionDefault,
                                          mask,
                                          shortcutEventTapCallback,
                                          st);
    if (!port) {
        port = CGEventTapCreate(kCGSessionEventTap,
                                kCGHeadInsertEventTap,
                                kCGEventTapOptionDefault,
                                mask,
                                shortcutEventTapCallback,
                                st);
    }
    if (!port) {
        return nullptr;
    }

    CFRunLoopSourceRef source = CFMachPortCreateRunLoopSource(kCFAllocatorDefault, port, 0);
    if (!source) {
        CFRelease(port);
        return nullptr;
    }

    CFRunLoopRef rl = CFRunLoopGetCurrent();
    st->tapPort = port;
    st->tapRunLoop = rl;

    CFRunLoopAddSource(rl, source, kCFRunLoopCommonModes);
    CGEventTapEnable(port, st->active.load(std::memory_order_acquire));

    while (!st->stopRequested.load(std::memory_order_acquire)) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.25, false);
    }

    CGEventTapEnable(port, false);
    CFRunLoopRemoveSource(rl, source, kCFRunLoopCommonModes);
    CFRelease(source);
    CFRelease(port);
    st->tapPort = nullptr;
    st->tapRunLoop = nullptr;
    return nullptr;
}

static void* wakeThreadEntry(void* arg)
{
    pthread_setname_np("SdsShortcutWake");
    (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    TapSharedState* st = static_cast<TapSharedState*>(arg);
    if (!st || st->wakePipeFds[0] < 0) {
        return nullptr;
    }

    struct pollfd pfd = {};
    pfd.fd = st->wakePipeFds[0];
    pfd.events = POLLIN;

    while (!st->stopRequested.load(std::memory_order_acquire)) {
        const int rc = ::poll(&pfd, 1, 250);
        if (rc <= 0) {
            continue;
        }
        if (pfd.revents & POLLIN) {
            uint8_t buf[64];
            while (::read(st->wakePipeFds[0], buf, sizeof(buf)) > 0) {
            }
            if (!st->stopRequested.load(std::memory_order_acquire)) {
                SDL_Event ev = {};
                ev.type = SDL_USEREVENT;
                ev.user.code = SDL_CODE_SHORTCUT_TAP_DRAIN;
                SDL_PushEvent(&ev);
            }
        }
        if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) {
            break;
        }
    }
    return nullptr;
}

class ShortcutCaptureManager::Impl
{
public:
    Impl()
        : m_TapState(new TapSharedState())
    {
        m_Timer.start();
        if (::pipe(m_TapState->wakePipeFds) == 0) {
            ::fcntl(m_TapState->wakePipeFds[0], F_SETFL, O_NONBLOCK);
            ::fcntl(m_TapState->wakePipeFds[1], F_SETFL, O_NONBLOCK);
        }
        startThreadsIfPossible();
        installRuntimeObservers();
    }

    ~Impl()
    {
        suspendCapture();
        removeRuntimeObservers();
        stopThreads();
        if (m_TapState->wakePipeFds[0] >= 0) {
            ::close(m_TapState->wakePipeFds[0]);
        }
        if (m_TapState->wakePipeFds[1] >= 0) {
            ::close(m_TapState->wakePipeFds[1]);
        }
        delete m_TapState;
    }

    void startThreadsIfPossible()
    {
        if (m_ThreadsStarted) {
            return;
        }
        if (!AXIsProcessTrusted()) {
            return;
        }
        m_TapState->stopRequested.store(false, std::memory_order_release);
        pthread_attr_t attr;
        const bool hasAttr = (::pthread_attr_init(&attr) == 0);
        if (hasAttr) {
            ::pthread_attr_set_qos_class_np(&attr, QOS_CLASS_USER_INTERACTIVE, 0);
        }
        const pthread_attr_t* attrPtr = hasAttr ? &attr : nullptr;
        if (::pthread_create(&m_WakeThread, attrPtr, wakeThreadEntry, m_TapState) == 0) {
            m_WakeThreadRunning = true;
        }
        if (::pthread_create(&m_TapThread, attrPtr, tapThreadEntry, m_TapState) == 0) {
            m_TapThreadRunning = true;
        }
        if (hasAttr) {
            ::pthread_attr_destroy(&attr);
        }
        m_ThreadsStarted = true;
    }

    void stopThreads()
    {
        if (!m_ThreadsStarted) {
            return;
        }
        m_TapState->active.store(false, std::memory_order_release);
        m_TapState->stopRequested.store(true, std::memory_order_release);
        if (m_TapState->tapRunLoop) {
            CFRunLoopStop(m_TapState->tapRunLoop);
        }
        if (m_TapState->wakePipeFds[1] >= 0) {
            const uint8_t b = 1;
            if (::write(m_TapState->wakePipeFds[1], &b, 1) < 0) {
            }
        }
        if (m_TapThreadRunning) {
            ::pthread_join(m_TapThread, nullptr);
            m_TapThreadRunning = false;
        }
        if (m_WakeThreadRunning) {
            ::pthread_join(m_WakeThread, nullptr);
            m_WakeThreadRunning = false;
        }
        m_ThreadsStarted = false;
    }

    void configure(OsKind /*clientOs*/,
                   OsKind hostOs,
                   StreamingPreferences::ShortcutTranslationMode translationMode,
                   StreamingPreferences::CaptureSysKeysMode captureSysKeysMode,
                   bool menuSuppressionEnabled,
                   bool captureCmdSpaceEnabled,
                   const QVector<TapInterceptRule>& tapRules,
                   std::function<void(const RuntimeConflictNotification&)> onRuntimeConflict,
                   std::function<void(const QString&)> onWarningToast)
    {
        m_HostOs = hostOs;
        m_TranslationMode = translationMode;
        m_CaptureSysKeysMode = captureSysKeysMode;
        m_MenuSuppressionWanted = menuSuppressionEnabled;
        m_CaptureCmdSpaceWanted = captureCmdSpaceEnabled;
        m_OnRuntimeConflict = std::move(onRuntimeConflict);
        m_OnWarningToast = std::move(onWarningToast);

        // Update double-buffered intercept rules atomically
        const int nextBank = 1 - m_TapState->activeRuleBank.load(std::memory_order_acquire);
        int n = 0;
        for (const TapInterceptRule& rule : tapRules) {
            if (n >= kMaxInterceptRules) {
                break;
            }
            if (rule.macKeyCode >= 0 && rule.carbonModifiers != 0) {
                m_TapState->rules[nextBank][n].keyCode = rule.macKeyCode;
                m_TapState->rules[nextBank][n].carbonMods = rule.carbonModifiers & kNormalizedCarbonMask;
                ++n;
            }
        }
        m_TapState->ruleCount[nextBank].store(n, std::memory_order_release);
        m_TapState->activeRuleBank.store(nextBank, std::memory_order_release);
        m_HasTapRules = (n > 0);

        if (m_HasTapRules && !m_ThreadsStarted && AXIsProcessTrusted()) {
            startThreadsIfPossible();
        }
        applyEffectiveCaptureState();
    }

    void setCaptureState(bool windowFocused, bool captureActive, bool modalDialogOpen)
    {
        m_WindowFocused = windowFocused;
        m_CaptureActive = captureActive;
        m_ModalDialogOpen = modalDialogOpen;
        applyEffectiveCaptureState();
    }

    void suspendCapture()
    {
        m_TapState->active.store(false, std::memory_order_release);
        if (m_TapState->tapPort) {
            CGEventTapEnable(m_TapState->tapPort, false);
        }
        restoreAppMenuShortcuts();
        updateLatencyActivity(false);
    }

    void noteKeyEvent(const SDL_KeyboardEvent* event, bool wasSpecialCombo)
    {
        if (!event) {
            return;
        }
        if (wasSpecialCombo) {
            m_LastSpecialComboMs = m_Timer.elapsed();
            return;
        }
        if (event->state == SDL_PRESSED && !event->repeat) {
            const SDL_Scancode sc = event->keysym.scancode;
            if (sc == SDL_SCANCODE_LCTRL || sc == SDL_SCANCODE_RCTRL ||
                sc == SDL_SCANCODE_LALT  || sc == SDL_SCANCODE_RALT ||
                sc == SDL_SCANCODE_LGUI  || sc == SDL_SCANCODE_RGUI) {
                m_LastModifierDownMs = m_Timer.elapsed();
                m_LastModifierScancode = sc;
                m_SawNonModifierAfterMod = false;
            }
            else {
                m_SawNonModifierAfterMod = true;
            }
        }
    }

    void pollStatus()
    {
        if (m_TapState->timeoutNoticePending.exchange(false, std::memory_order_acq_rel)) {
            if (m_OnWarningToast) {
                m_OnWarningToast(QStringLiteral("Focused shortcut tap disabled after repeated timeouts"));
            }
        }
        drainPendingRuntimeHijacks();
    }

    void drainCapturedKeyEvents(std::vector<SDL_KeyboardEvent>& outEvents)
    {
        TapQueuedKey k;
        while (m_TapState->popKey(k)) {
            const SDL_Scancode sc = macKeyCodeToSdlScancode(k.macKeyCode);
            if (sc == SDL_SCANCODE_UNKNOWN) {
                continue;
            }
            SDL_KeyboardEvent ev = {};
            ev.type = k.pressed ? SDL_KEYDOWN : SDL_KEYUP;
            ev.timestamp = k.timestampMs;
            ev.state = k.pressed ? SDL_PRESSED : SDL_RELEASED;
            ev.repeat = k.repeat ? 1 : 0;
            ev.keysym.scancode = sc;
            ev.keysym.sym = SDL_GetKeyFromScancode(sc);
            ev.keysym.mod = carbonMaskToSdlMod(k.carbonMods);
            outEvents.push_back(ev);
        }
    }

    bool isTapActive() const
    {
        return m_TapState->active.load(std::memory_order_acquire) &&
               !m_TapState->permanentlyDisabled.load(std::memory_order_acquire) &&
               m_TapState->tapPort != nullptr;
    }

    bool isMenuSuppressionActive() const
    {
        return !m_StashedMenuItems.isEmpty();
    }

private:
    void applyEffectiveCaptureState()
    {
        const bool inputActive = m_WindowFocused && m_CaptureActive && !m_ModalDialogOpen;
        updateLatencyActivity(inputActive);

        const bool translationOn = (m_TranslationMode != StreamingPreferences::STM_OFF);
        const bool allowMenuSuppression =
                m_MenuSuppressionWanted &&
                translationOn &&
                inputActive;

        if (allowMenuSuppression) {
            suppressAppMenuShortcuts();
        }
        else {
            restoreAppMenuShortcuts();
        }

        const bool allowTap =
                m_HasTapRules &&
                inputActive &&
                !m_TapState->permanentlyDisabled.load(std::memory_order_acquire) &&
                m_TapState->tapPort != nullptr;

        m_TapState->active.store(allowTap, std::memory_order_release);
        if (m_TapState->tapPort) {
            CGEventTapEnable(m_TapState->tapPort, allowTap);
        }
    }

    void updateLatencyActivity(bool active)
    {
        if (![NSThread isMainThread]) {
            return;
        }
        if (active) {
            if (m_LatencyActivity == nil) {
                @autoreleasepool {
                    m_LatencyActivity = [[[NSProcessInfo processInfo]
                        beginActivityWithOptions:(NSActivityUserInteractive | NSActivityLatencyCritical)
                        reason:@"Secure Desktop Stream active input"] retain];
                }
            }
        }
        else if (m_LatencyActivity != nil) {
            @autoreleasepool {
                [[NSProcessInfo processInfo] endActivity:m_LatencyActivity];
                [m_LatencyActivity release];
                m_LatencyActivity = nil;
            }
        }
    }

    void walkAndSuppressMenu(NSMenu* menu)
    {
        if (!menu) {
            return;
        }
        for (NSMenuItem* item in [menu itemArray]) {
            if (item.hasSubmenu) {
                walkAndSuppressMenu(item.submenu);
            }
            if (shouldSuppressMenuItem(item)) {
                StashedMenuItem stash;
                stash.item = [item retain];
                stash.savedKeyEquivalent = [[item keyEquivalent] copy];
                stash.savedMods = [item keyEquivalentModifierMask];
                m_StashedMenuItems.append(stash);
                [item setKeyEquivalent:@""];
            }
        }
    }

    void suppressAppMenuShortcuts()
    {
        if (!m_StashedMenuItems.isEmpty() || ![NSThread isMainThread]) {
            return;
        }
        if (NSApp == nil || [NSApp mainMenu] == nil) {
            return;
        }
        @autoreleasepool {
            walkAndSuppressMenu([NSApp mainMenu]);
        }
    }

    void restoreAppMenuShortcuts()
    {
        if (m_StashedMenuItems.isEmpty() || ![NSThread isMainThread]) {
            return;
        }
        @autoreleasepool {
            for (const StashedMenuItem& stash : m_StashedMenuItems) {
                if (stash.item) {
                    [stash.item setKeyEquivalent:(stash.savedKeyEquivalent ? stash.savedKeyEquivalent : @"")];
                    [stash.item setKeyEquivalentModifierMask:stash.savedMods];
                    [stash.item release];
                }
                if (stash.savedKeyEquivalent) {
                    [stash.savedKeyEquivalent release];
                }
            }
            m_StashedMenuItems.clear();
        }
    }

    void installRuntimeObservers()
    {
        @autoreleasepool {
            NSNotificationCenter* wsCenter = [[NSWorkspace sharedWorkspace] notificationCenter];
            m_SpaceObserver = [[wsCenter addObserverForName:NSWorkspaceActiveSpaceDidChangeNotification
                                                     object:nil
                                                      queue:nil
                                                 usingBlock:^(NSNotification* /*note*/) {
                m_ObservedSpaceHijack.store(true, std::memory_order_release);
            }] retain];

            m_DeactivateObserver = [[wsCenter addObserverForName:NSWorkspaceDidDeactivateApplicationNotification
                                                          object:nil
                                                           queue:nil
                                                      usingBlock:^(NSNotification* /*note*/) {
                m_ObservedDeactivate.store(true, std::memory_order_release);
            }] retain];

            NSNotificationCenter* defCenter = [NSNotificationCenter defaultCenter];
            m_HideObserver = [[defCenter addObserverForName:NSApplicationDidHideNotification
                                                     object:NSApp
                                                      queue:nil
                                                 usingBlock:^(NSNotification* /*note*/) {
                m_ObservedHide.store(true, std::memory_order_release);
            }] retain];

            NSDistributedNotificationCenter* distCenter = [NSDistributedNotificationCenter defaultCenter];
            m_TisObserver = [[distCenter addObserverForName:(NSString*)kTISNotifySelectedKeyboardInputSourceChanged
                                                     object:nil
                                                      queue:nil
                                                 usingBlock:^(NSNotification* /*note*/) {
                m_ObservedInputSource.store(true, std::memory_order_release);
            }] retain];
        }
    }

    void removeRuntimeObservers()
    {
        @autoreleasepool {
            NSNotificationCenter* wsCenter = [[NSWorkspace sharedWorkspace] notificationCenter];
            if (m_SpaceObserver) {
                [wsCenter removeObserver:m_SpaceObserver];
                [m_SpaceObserver release];
                m_SpaceObserver = nil;
            }
            if (m_DeactivateObserver) {
                [wsCenter removeObserver:m_DeactivateObserver];
                [m_DeactivateObserver release];
                m_DeactivateObserver = nil;
            }
            NSNotificationCenter* defCenter = [NSNotificationCenter defaultCenter];
            if (m_HideObserver) {
                [defCenter removeObserver:m_HideObserver];
                [m_HideObserver release];
                m_HideObserver = nil;
            }
            if (m_TisObserver) {
                [[NSDistributedNotificationCenter defaultCenter] removeObserver:m_TisObserver];
                [m_TisObserver release];
                m_TisObserver = nil;
            }
        }
    }

    void reportRuntimeOnce(const QString& conflictId, const QString& toast)
    {
        if (m_ReportedIds.contains(conflictId)) {
            return;
        }
        m_ReportedIds.insert(conflictId);
        if (m_OnRuntimeConflict) {
            m_OnRuntimeConflict({conflictId, toast});
        }
    }

    void drainPendingRuntimeHijacks()
    {
        const qint64 now = m_Timer.elapsed();
        const bool recentMod = (m_LastModifierDownMs > 0) && ((now - m_LastModifierDownMs) < 1500);
        const bool recentSpecial = (m_LastSpecialComboMs > 0) && ((now - m_LastSpecialComboMs) < 1000);

        if (m_ObservedSpaceHijack.exchange(false, std::memory_order_acq_rel) &&
            recentMod && !recentSpecial &&
            (m_LastModifierScancode == SDL_SCANCODE_LCTRL || m_LastModifierScancode == SDL_SCANCODE_RCTRL)) {
            reportRuntimeOnce(QStringLiteral("macos.sym_79"),
                              QStringLiteral("macOS Spaces/Mission Control intercepted Ctrl+Arrow (fix in Settings -> Shortcuts)"));
        }

        if (m_ObservedHide.exchange(false, std::memory_order_acq_rel) &&
            recentMod && !recentSpecial &&
            (m_LastModifierScancode == SDL_SCANCODE_LGUI || m_LastModifierScancode == SDL_SCANCODE_RGUI)) {
            reportRuntimeOnce(QStringLiteral("macos.app_menu_quit_hide"),
                              QStringLiteral("macOS intercepted Cmd+H (enable Menu Suppression in Settings -> Shortcuts)"));
        }

        if (m_ObservedInputSource.exchange(false, std::memory_order_acq_rel) &&
            recentMod && !recentSpecial &&
            (m_LastModifierScancode == SDL_SCANCODE_LCTRL || m_LastModifierScancode == SDL_SCANCODE_RCTRL)) {
            reportRuntimeOnce(QStringLiteral("macos.sym_60"),
                              QStringLiteral("macOS switched Input Source locally (enable Focused Capture in Settings)"));
        }

        if (m_ObservedDeactivate.exchange(false, std::memory_order_acq_rel) &&
            m_CaptureCmdSpaceWanted &&
            recentMod && !recentSpecial && !m_SawNonModifierAfterMod) {
            @autoreleasepool {
                NSString* frontId = [[[NSWorkspace sharedWorkspace] frontmostApplication] bundleIdentifier];
                if (frontId &&
                    ([frontId isEqualToString:@"com.apple.Spotlight"] ||
                     [frontId isEqualToString:@"com.runningwithcrayons.Alfred"] ||
                     [frontId isEqualToString:@"com.raycast.macos"])) {
                    reportRuntimeOnce(QStringLiteral("macos.spotlight"),
                                      QStringLiteral("Spotlight/launcher intercepted shortcut locally"));
                }
            }
        }
    }

    TapSharedState* m_TapState = nullptr;
    pthread_t m_TapThread = nullptr;
    pthread_t m_WakeThread = nullptr;
    bool m_ThreadsStarted = false;
    bool m_TapThreadRunning = false;
    bool m_WakeThreadRunning = false;

    OsKind m_HostOs = OsKind::Unknown;
    StreamingPreferences::ShortcutTranslationMode m_TranslationMode = StreamingPreferences::STM_AUTO;
    StreamingPreferences::CaptureSysKeysMode m_CaptureSysKeysMode = StreamingPreferences::CSK_OFF;
    bool m_MenuSuppressionWanted = true;
    bool m_CaptureCmdSpaceWanted = false;
    bool m_HasTapRules = false;
    bool m_WindowFocused = false;
    bool m_CaptureActive = false;
    bool m_ModalDialogOpen = false;

    QVector<StashedMenuItem> m_StashedMenuItems;

    QElapsedTimer m_Timer;
    qint64 m_LastModifierDownMs = -1;
    qint64 m_LastSpecialComboMs = -1;
    SDL_Scancode m_LastModifierScancode = SDL_SCANCODE_UNKNOWN;
    bool m_SawNonModifierAfterMod = false;

    std::atomic<bool> m_ObservedSpaceHijack{false};
    std::atomic<bool> m_ObservedHide{false};
    std::atomic<bool> m_ObservedInputSource{false};
    std::atomic<bool> m_ObservedDeactivate{false};

    id m_SpaceObserver = nil;
    id m_DeactivateObserver = nil;
    id m_HideObserver = nil;
    id m_TisObserver = nil;
    id m_LatencyActivity = nil;

    QSet<QString> m_ReportedIds;
    std::function<void(const RuntimeConflictNotification&)> m_OnRuntimeConflict;
    std::function<void(const QString&)> m_OnWarningToast;
};

ShortcutCaptureManager::ShortcutCaptureManager()
    : m_Impl(std::make_unique<Impl>())
{
}

ShortcutCaptureManager::~ShortcutCaptureManager() = default;

void ShortcutCaptureManager::configure(OsKind clientOs,
                                       OsKind hostOs,
                                       StreamingPreferences::ShortcutTranslationMode translationMode,
                                       StreamingPreferences::CaptureSysKeysMode captureSysKeysMode,
                                       bool menuSuppressionEnabled,
                                       bool captureCmdSpaceEnabled,
                                       const QVector<TapInterceptRule>& tapRules,
                                       std::function<void(const RuntimeConflictNotification&)> onRuntimeConflict,
                                       std::function<void(const QString&)> onWarningToast)
{
    m_Impl->configure(clientOs,
                      hostOs,
                      translationMode,
                      captureSysKeysMode,
                      menuSuppressionEnabled,
                      captureCmdSpaceEnabled,
                      tapRules,
                      std::move(onRuntimeConflict),
                      std::move(onWarningToast));
}

void ShortcutCaptureManager::setCaptureState(bool windowFocused, bool captureActive, bool modalDialogOpen)
{
    m_Impl->setCaptureState(windowFocused, captureActive, modalDialogOpen);
}

void ShortcutCaptureManager::suspendCapture()
{
    m_Impl->suspendCapture();
}

void ShortcutCaptureManager::noteKeyEvent(const SDL_KeyboardEvent* event, bool wasSpecialCombo)
{
    m_Impl->noteKeyEvent(event, wasSpecialCombo);
}

void ShortcutCaptureManager::pollStatus()
{
    m_Impl->pollStatus();
}

void ShortcutCaptureManager::drainCapturedKeyEvents(std::vector<SDL_KeyboardEvent>& outEvents)
{
    m_Impl->drainCapturedKeyEvents(outEvents);
}

bool ShortcutCaptureManager::isTapActive() const
{
    return m_Impl->isTapActive();
}

bool ShortcutCaptureManager::isMenuSuppressionActive() const
{
    return m_Impl->isMenuSuppressionActive();
}

} // namespace SdsInput
