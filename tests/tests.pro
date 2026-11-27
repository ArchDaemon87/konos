QT += testlib
QT -= gui

CONFIG += console c++17 testcase
CONFIG -= app_bundle

TEMPLATE = app
TARGET = konos-tests
INCLUDEPATH += ../src

SOURCES += \
    tst_konos.cpp \
    ../src/versioncmp.cpp \
    ../src/subtitleparse.cpp

HEADERS += \
    ../src/versioncmp.h \
    ../src/subtitleparse.h
