# Unit tests for the secure-desktop-stream client hardening.
# Built and run by tools/run-client-tests.sh in the secure-desktop-stream repository.

QT += testlib network gui qml quick quickcontrols2
CONFIG += console c++17 testcase
CONFIG -= app_bundle
TEMPLATE = app
TARGET = moonlight-unit-tests

APP_DIR = $$clean_path($$PWD/../../app)
SOURCE_ROOT = $$clean_path($$PWD/../..)

INCLUDEPATH += $$APP_DIR
INCLUDEPATH += $$SOURCE_ROOT/moonlight-common-c/moonlight-common-c/src
INCLUDEPATH += $$SOURCE_ROOT/qmdnsengine/qmdnsengine/src/include $$SOURCE_ROOT/qmdnsengine
QMDNSE_DIR = $$SOURCE_ROOT/qmdnsengine/qmdnsengine/src

# Test-only seams in the app sources compiled into this binary (e.g. failing lossless
# receive-buffer allocations); never defined for the app itself.
DEFINES += SDS_LOSSLESS_TEST_HOOKS

CONFIG += link_pkgconfig
PKGCONFIG += openssl sdl2

HEADERS += \
    tests.h \
    testcerts.h

RESOURCES += unit_data.qrc

SOURCES += \
    main.cpp \
    testcerts.cpp \
    tst_boxart.cpp \
    tst_certpinning.cpp \
    tst_cnsa2pqc.cpp \
    tst_keymapping.cpp \
    tst_shortcutconflicts.cpp \
    tst_shortcuttranslator.cpp \
    tst_lanpolicy.cpp \
    tst_sourcepolicy.cpp \
    tst_nvhttp.cpp \
    tst_pairing.cpp \
    tst_updatemanager.cpp \
    tst_preferences.cpp \
    tst_qmlsafety.cpp \
    tst_startuphardening.cpp \
    tst_streamsessionmanager.cpp \
    test_adaptiverefinement.cpp \
    test_connectionframestats.cpp \
    test_lossless_codec.cpp \
    test_packed444.cpp \
    $$APP_DIR/backend/boxartmanager.cpp \
    $$APP_DIR/backend/computermanager.cpp \
    $$APP_DIR/backend/nvcomputer.cpp \
    $$APP_DIR/backend/updatemanager.cpp \
    $$APP_DIR/backend/nvapp.cpp \
    $$APP_DIR/backend/nvhttp.cpp \
    $$APP_DIR/backend/nvpairingmanager.cpp \
    $$APP_DIR/backend/nvaddress.cpp \
    $$APP_DIR/backend/certpinning.cpp \
    $$APP_DIR/backend/cnsa2pqc.cpp \
    $$APP_DIR/backend/lanpolicy.cpp \
    $$APP_DIR/backend/wakeplan.cpp \
    $$APP_DIR/backend/identitymanager.cpp \
    $$QMDNSE_DIR/src/abstractserver.cpp \
    $$QMDNSE_DIR/src/bitmap.cpp \
    $$QMDNSE_DIR/src/browser.cpp \
    $$QMDNSE_DIR/src/cache.cpp \
    $$QMDNSE_DIR/src/dns.cpp \
    $$QMDNSE_DIR/src/hostname.cpp \
    $$QMDNSE_DIR/src/mdns.cpp \
    $$QMDNSE_DIR/src/message.cpp \
    $$QMDNSE_DIR/src/prober.cpp \
    $$QMDNSE_DIR/src/provider.cpp \
    $$QMDNSE_DIR/src/query.cpp \
    $$QMDNSE_DIR/src/record.cpp \
    $$QMDNSE_DIR/src/resolver.cpp \
    $$QMDNSE_DIR/src/server.cpp \
    $$QMDNSE_DIR/src/service.cpp \
    $$APP_DIR/gui/qmlnetworkpolicy.cpp \
    $$APP_DIR/backend/processmetrics.cpp \
    $$APP_DIR/backend/streamsessionmanager.cpp \
    $$APP_DIR/backend/streamwindowlaunch.cpp \
    $$APP_DIR/settings/streamingpreferences.cpp \
    $$APP_DIR/path.cpp \
    $$APP_DIR/startuphardening.cpp \
    $$APP_DIR/streaming/input/keymapping.cpp \
    $$APP_DIR/streaming/input/shortcutconflicts.cpp \
    $$APP_DIR/streaming/input/shortcuttranslator.cpp \
    $$APP_DIR/streaming/bandwidth.cpp \
    $$APP_DIR/streaming/video/adaptiverefinement.cpp \
    $$APP_DIR/streaming/video/adaptiverefinement_codec.cpp \
    $$APP_DIR/streaming/video/lossless_client.cpp \
    $$APP_DIR/streaming/video/lossless_codec.cpp \
    $$APP_DIR/streaming/video/lossless_cursor.cpp \
    $$APP_DIR/streaming/video/lossless_hash.cpp \
    $$APP_DIR/streaming/video/packed444.cpp \
    $$APP_DIR/streaming/video/packed444_layout.cpp

HEADERS += \
    $$APP_DIR/backend/boxartmanager.h \
    $$APP_DIR/backend/computermanager.h \
    $$APP_DIR/backend/nvcomputer.h \
    $$APP_DIR/backend/updatemanager.h \
    $$APP_DIR/backend/nvhttp.h \
    $$APP_DIR/backend/nvpairingmanager.h \
    $$QMDNSE_DIR/include/qmdnsengine/abstractserver.h \
    $$QMDNSE_DIR/include/qmdnsengine/bitmap.h \
    $$QMDNSE_DIR/include/qmdnsengine/browser.h \
    $$QMDNSE_DIR/include/qmdnsengine/cache.h \
    $$QMDNSE_DIR/include/qmdnsengine/dns.h \
    $$QMDNSE_DIR/include/qmdnsengine/hostname.h \
    $$QMDNSE_DIR/include/qmdnsengine/mdns.h \
    $$QMDNSE_DIR/include/qmdnsengine/message.h \
    $$QMDNSE_DIR/include/qmdnsengine/prober.h \
    $$QMDNSE_DIR/include/qmdnsengine/provider.h \
    $$QMDNSE_DIR/include/qmdnsengine/query.h \
    $$QMDNSE_DIR/include/qmdnsengine/record.h \
    $$QMDNSE_DIR/include/qmdnsengine/resolver.h \
    $$QMDNSE_DIR/include/qmdnsengine/server.h \
    $$QMDNSE_DIR/include/qmdnsengine/service.h \
    $$QMDNSE_DIR/src/bitmap_p.h \
    $$QMDNSE_DIR/src/browser_p.h \
    $$QMDNSE_DIR/src/cache_p.h \
    $$QMDNSE_DIR/src/hostname_p.h \
    $$QMDNSE_DIR/src/message_p.h \
    $$QMDNSE_DIR/src/prober_p.h \
    $$QMDNSE_DIR/src/provider_p.h \
    $$QMDNSE_DIR/src/query_p.h \
    $$QMDNSE_DIR/src/record_p.h \
    $$QMDNSE_DIR/src/resolver_p.h \
    $$QMDNSE_DIR/src/server_p.h \
    $$QMDNSE_DIR/src/service_p.h \
    $$APP_DIR/gui/qmlnetworkpolicy.h \
    $$APP_DIR/backend/processmetrics.h \
    $$APP_DIR/backend/streamsessionmanager.h \
    $$APP_DIR/backend/streamwindowlaunch.h \
    $$APP_DIR/backend/windowactivation.h \
    $$APP_DIR/settings/streamingpreferences.h \
    $$APP_DIR/streaming/bandwidth.h \
    $$APP_DIR/streaming/macfullscreenhints.h \
    $$APP_DIR/streaming/input/shortcutconflicts.h \
    $$APP_DIR/streaming/input/shortcuttranslator.h \
    $$APP_DIR/streaming/sessionquitfilter.h \
    $$APP_DIR/streaming/video/adaptiverefinement.h \
    $$APP_DIR/streaming/video/adaptiverefinement_codec.h \
    $$APP_DIR/streaming/video/lossless_client.h \
    $$APP_DIR/streaming/video/lossless_codec.h \
    $$APP_DIR/streaming/video/lossless_cursor.h \
    $$APP_DIR/streaming/video/lossless_hash.h \
    $$APP_DIR/streaming/video/packed444.h \
    $$APP_DIR/streaming/video/packed444_layout.h

macx {
    PKGCONFIG += SDL2_ttf
    HEADERS += \
        test_metal_refinement.h \
        test_metal_ycocgr.h \
        $$APP_DIR/streaming/streamutils.h \
        $$APP_DIR/streaming/video/clientgpumetrics.h \
        $$APP_DIR/streaming/video/lossless_metal.h \
        $$APP_DIR/streaming/video/lossless_render_slots.h \
        $$APP_DIR/streaming/video/lossless_renderer.h \
        $$APP_DIR/streaming/video/overlaymanager.h
    SOURCES += \
        tst_keychain.cpp \
        test_metal_refinement.mm \
        test_metal_ycocgr.mm \
        $$APP_DIR/backend/keychain_mac.cpp \
        $$APP_DIR/backend/windowactivation_mac.mm \
        $$APP_DIR/streaming/streamutils.cpp \
        $$APP_DIR/streaming/video/clientgpumetrics.cpp \
        $$APP_DIR/streaming/video/lossless_metal.mm \
        $$APP_DIR/streaming/video/overlaymanager.cpp
    exists($$PWD/../../../sunshine/src/sds/lossless_gpu_metal.mm) {
        DEFINES += SDS_HAVE_SUNSHINE_METAL_SHADER
        HEADERS += test_metal_lossless.h
        SOURCES += test_metal_lossless.mm
    }
    LIBS += -framework Security -framework CoreFoundation -framework Metal -framework Foundation -framework Cocoa -framework QuartzCore -framework CoreGraphics
} else {
    SOURCES += $$APP_DIR/backend/windowactivation.cpp
}
linux:!android {
    HEADERS += test_vulkan_lossless.h
    SOURCES += test_vulkan_lossless.cpp
    LIBS += -ldl
}
win32:!winrt {
    contains(QT_ARCH, x86_64) {
        exists($$SOURCE_ROOT/libs/windows/lib/x64): LIBS += -L$$SOURCE_ROOT/libs/windows/lib/x64
        exists($$SOURCE_ROOT/libs/windows/include/x64/SDL2): INCLUDEPATH += $$SOURCE_ROOT/libs/windows/include/x64 $$SOURCE_ROOT/libs/windows/include/x64/SDL2
    }
    contains(QT_ARCH, arm64) {
        exists($$SOURCE_ROOT/libs/windows/lib/arm64): LIBS += -L$$SOURCE_ROOT/libs/windows/lib/arm64
        exists($$SOURCE_ROOT/libs/windows/include/arm64/SDL2): INCLUDEPATH += $$SOURCE_ROOT/libs/windows/include/arm64 $$SOURCE_ROOT/libs/windows/include/arm64/SDL2
    }
    HEADERS += \
        test_d3d11_lossless.h \
        test_d3d11_ycocgr.h \
        $$APP_DIR/streaming/video/lossless_d3d11_hlsl.h \
        $$APP_DIR/streaming/video/packed444_d3d11_hlsl.h
    SOURCES += \
        test_d3d11_lossless.cpp \
        test_d3d11_ycocgr.cpp
    LIBS += -ld3d11 -ld3dcompiler -ldxgi -lshell32 -luser32 -lSDL2
}
