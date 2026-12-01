# Standalone Vulkan GPU compute parity test (no OpenSSL/FFmpeg/SDL2 dependencies).
QT += testlib
QT -= gui
CONFIG += console c++17 testcase
CONFIG -= app_bundle
TEMPLATE = app
TARGET = tests-vulkan

APP_DIR = $$clean_path($$PWD/../../app)
UNIT_DIR = $$clean_path($$PWD/../unit)

INCLUDEPATH += $$APP_DIR $$UNIT_DIR

LIBS += -ldl

HEADERS += \
    $$UNIT_DIR/test_vulkan_lossless.h \
    $$APP_DIR/streaming/video/lossless_codec.h \
    $$APP_DIR/streaming/video/lossless_hash.h

SOURCES += \
    main.cpp \
    $$UNIT_DIR/test_vulkan_lossless.cpp \
    $$APP_DIR/streaming/video/lossless_codec.cpp \
    $$APP_DIR/streaming/video/lossless_hash.cpp
