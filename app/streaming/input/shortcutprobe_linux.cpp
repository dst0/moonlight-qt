#include "shortcutprobe.h"

#include "utils.h"

#include <QGuiApplication>
#include <cstring>

#if defined(Q_OS_LINUX) && defined(HAS_WAYLAND)
#include <wayland-client.h>
#endif

namespace SdsInput {

namespace {

#if defined(Q_OS_LINUX) && defined(HAS_WAYLAND)
void registryGlobalHandler(void* data,
                           struct wl_registry* registry,
                           uint32_t name,
                           const char* interface,
                           uint32_t version)
{
    Q_UNUSED(registry);
    Q_UNUSED(name);
    Q_UNUSED(version);
    if (interface && std::strcmp(interface, "zwp_keyboard_shortcuts_inhibit_manager_v1") == 0) {
        *static_cast<bool*>(data) = true;
    }
}

void registryGlobalRemoveHandler(void* data, struct wl_registry* registry, uint32_t name)
{
    Q_UNUSED(data);
    Q_UNUSED(registry);
    Q_UNUSED(name);
}

bool probeWaylandShortcutsInhibit()
{
    struct wl_display* display = wl_display_connect(nullptr);
    if (!display) {
        return false;
    }
    bool found = false;
    struct wl_registry* registry = wl_display_get_registry(display);
    if (registry) {
        static const struct wl_registry_listener listener = {
            registryGlobalHandler,
            registryGlobalRemoveHandler,
        };
        wl_registry_add_listener(registry, &listener, &found);
        wl_display_roundtrip(display);
        wl_registry_destroy(registry);
    }
    wl_display_disconnect(display);
    return found;
}
#endif

} // namespace

PlatformShortcutSnapshot probePlatformShortcuts()
{
    PlatformShortcutSnapshot snap;
    snap.clientOs = localClientOs();

#if defined(Q_OS_LINUX)
    snap.linuxDesktop = qEnvironmentVariable("XDG_CURRENT_DESKTOP").trimmed();
    snap.linuxWayland = WMUtils::isRunningWayland();
    snap.linuxXWayland = snap.linuxWayland && QGuiApplication::platformName() == QLatin1String("xcb");
#ifdef HAS_WAYLAND
    if (snap.linuxWayland && !snap.linuxXWayland) {
        snap.linuxShortcutsInhibitAvailable = probeWaylandShortcutsInhibit();
    }
#endif
#endif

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
    return false;
}

} // namespace SdsInput
