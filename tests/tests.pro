QT += testlib
QT -= gui

CONFIG += console c++17 testcase
CONFIG -= app_bundle

TEMPLATE = app
TARGET = konos-tests
INCLUDEPATH += ../src

SOURCES += \
    tst_konos.cpp \
    ../src/updatemanifest.cpp \
    ../src/versioncmp.cpp \
    ../src/subtitleparse.cpp

HEADERS += \
    ../src/updatemanifest.h \
    ../src/versioncmp.h \
    ../src/subtitleparse.h
