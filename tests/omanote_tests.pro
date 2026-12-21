QT += core gui quick testlib concurrent network dbus waylandclient
CONFIG += c++20 testcase link_pkgconfig wayland-scanner
PKGCONFIG += poppler-qt6 libqpdf wayland-client
TARGET = omanote_tests
TEMPLATE = app

INCLUDEPATH += ../src
DEFINES += SRCDIR=\\\"$$PWD/../src\\\"

HEADERS += ../src/backend.h ../src/filepicker.h ../src/tilerenderer.h ../src/document.h ../src/ink.h ../src/pdfstore.h ../src/theme.h ../src/translator.h ../src/viewport.h \
    ../src/noteview.h ../src/touchpadhold.h ../src/portalfilepicker.h
SOURCES += omanote_tests.cpp ../src/backend.cpp ../src/tilerenderer.cpp ../src/document.cpp ../src/ink.cpp ../src/pdfstore.cpp ../src/theme.cpp \
    ../src/translator.cpp ../src/viewport.cpp ../src/noteview.cpp ../src/touchpadhold.cpp ../src/portalfilepicker.cpp

WAYLANDCLIENTSOURCES += $$system(pkg-config --variable=pkgdatadir wayland-protocols)/unstable/pointer-gestures/pointer-gestures-unstable-v1.xml
