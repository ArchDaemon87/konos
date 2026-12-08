QT += testlib
QT -= gui

CONFIG += console c++17 testcase
CONFIG -= app_bundle

TEMPLATE = app
TARGET = konos-tests
INCLUDEPATH += ../src

SOURCES += \
    tst_konos.cpp \
    ../src/datafile.cpp \
    ../src/prefs.cpp \
    ../src/updatemanifest.cpp \
    ../src/versioncmp.cpp \
    ../src/subtitleparse.cpp \
    ../src/locations.cpp \
    ../src/collation.cpp \
    ../src/librarylocation.cpp

HEADERS += \
    ../src/datafile.h \
    ../src/prefs.h \
    ../src/updatemanifest.h \
    ../src/versioncmp.h \
    ../src/subtitleparse.h \
    ../src/locations.h \
    ../src/collation.h \
    ../src/librarylocation.h
