TEMPLATE = app
TARGET = spp_reconnect
QT = core dbus network
CONFIG += console c++11
CONFIG -= app_bundle
INCLUDEPATH += ../src
HEADERS += ../src/spptransport.h
SOURCES += spp_reconnect.cpp ../src/spptransport.cpp
