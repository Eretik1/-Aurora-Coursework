#pragma once

#include <QObject>
#include <QLocalSocket>
#include <QDBusContext>
#include <QDBusObjectPath>
#include <QDBusUnixFileDescriptor>
#include <QVariantMap>

class SppTransport;

// Only the BlueZ callbacks are exported on D-Bus.
class SppProfile : public QObject, protected QDBusContext {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.bluez.Profile1")
public:
    explicit SppProfile(SppTransport *transport);
public slots:
    void Release();
    void NewConnection(const QDBusObjectPath &device, const QDBusUnixFileDescriptor &fd,
                       const QVariantMap &properties);
    void RequestDisconnection(const QDBusObjectPath &device);
private:
    bool fromBluez() const;
    SppTransport *m_transport;
};

class SppTransport : public QObject {
    Q_OBJECT
public:
    explicit SppTransport(QObject *parent = nullptr);
    void connectToDevice();
    void disconnectFromDevice();
    QByteArray readAll() { return m_socket.readAll(); }
    qint64 write(const QByteArray &data) { return m_socket.write(data); }
    bool isBusy() const { return m_connecting || m_disconnecting || m_socket.isOpen(); }
    bool isDisconnecting() const { return m_disconnecting; }

signals:
    void connected();
    void disconnected();
    void disconnectingChanged();
    void readyRead();
    void bytesWritten(qint64 bytes);
    void failed(const QString &message);

private:
    friend class SppProfile;
    void findDevice(unsigned attempt);
    void fail(const QString &message);
    void finishConnectIfReady();
    void disconnectProfile();
    void finishDisconnect();
    bool adopt(const QDBusObjectPath &device, const QDBusUnixFileDescriptor &fd);
    QLocalSocket m_socket;
    SppProfile m_profile;
    QString m_owner;
    QString m_devicePath;
    unsigned m_attempt = 0;
    bool m_exported = false;
    bool m_registered = false;
    bool m_connecting = false;
    bool m_connectReplyPending = false;
    bool m_announcedConnected = false;
    bool m_disconnecting = false;
};
