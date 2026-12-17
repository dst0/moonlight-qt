# Standalone D3D11 GPU compute parity test (no OpenSSL/FFmpeg/SDL2 dependencies).
QT += testlib
QT -= gui
CONFIG += console c++17 testcase release
CONFIG -= app_bundle debug_and_release
TEMPLATE = app
TARGET = tests-d3d11
DESTDIR = .

APP_DIR = $$clean_path($$PWD/../../app)
UNIT_DIR = $$clean_path($$PWD/../unit)

INCLUDEPATH += $$APP_DIR $$UNIT_DIR

win32: LIBS += -ld3d11 -ld3dcompiler -ldxgi

HEADERS += \
    $$UNIT_DIR/test_d3d11_lossless.h \
    $$UNIT_DIR/test_d3d11_ycocgr.h \
    $$APP_DIR/streaming/video/lossless_codec.h \
    $$APP_DIR/streaming/video/lossless_d3d11_hlsl.h \
    $$APP_DIR/streaming/video/lossless_hash.h \
    $$APP_DIR/streaming/video/packed444_layout.h \
    $$APP_DIR/streaming/video/packed444_d3d11_hlsl.h

SOURCES += \
    main.cpp \
    $$UNIT_DIR/test_d3d11_lossless.cpp \
    $$UNIT_DIR/test_d3d11_ycocgr.cpp \
    $$APP_DIR/streaming/video/lossless_codec.cpp \
    $$APP_DIR/streaming/video/lossless_hash.cpp \
    $$APP_DIR/streaming/video/packed444_layout.cpp
