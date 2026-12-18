#include "spptransport.h"

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QTimer>
#include <sys/socket.h>
#include <unistd.h>

namespace {
const QString bridgeName = QStringLiteral("ESP32-UART-Bridge");
const QString bluez = QStringLiteral("org.bluez");
const QString profilePath = QStringLiteral("/ru/template/Lab_2/SppProfile");
const QString sppUuid = QStringLiteral("00001101-0000-1000-8000-00805f9b34fb");
const QString manager = QStringLiteral("org.bluez.ProfileManager1");
const QString deviceInterface = QStringLiteral("org.bluez.Device1");

QDBusMessage call(const QString &path, const QString &interface, const QString &method,
                  const QVariantList &args = QVariantList()) {
    auto message = QDBusMessage::createMethodCall(bluez, path, interface, method);
    message.setArguments(args);
    return message;
}
}

SppProfile::SppProfile(SppTransport *transport) : m_transport(transport) {}

bool SppProfile::fromBluez() const {
    return calledFromDBus() && !m_transport->m_owner.isEmpty() &&
            message().service() == m_transport->m_owner;
}

void SppProfile::Release() {
    if (!fromBluez()) {
        if (calledFromDBus()) sendErrorReply(QDBusError::AccessDenied, QStringLiteral("Not BlueZ"));
        return;
    }
    m_transport->m_registered = false;
    const bool wasConnecting = m_transport->m_connecting;
    m_transport->finishDisconnect();
    if (wasConnecting)
        emit m_transport->failed(QStringLiteral("BlueZ снял регистрацию профиля SPP."));
}

void SppProfile::NewConnection(const QDBusObjectPath &device, const QDBusUnixFileDescriptor &fd,
                               const QVariantMap &) {
    if (!fromBluez() || !m_transport->adopt(device, fd)) {
        if (calledFromDBus()) sendErrorReply(QStringLiteral("org.bluez.Error.Rejected"),
                                            QStringLiteral("Unexpected or invalid SPP connection"));
    }
}

void SppProfile::RequestDisconnection(const QDBusObjectPath &device) {
    if (!fromBluez() || device.path() != m_transport->m_devicePath) {
        if (calledFromDBus()) sendErrorReply(QDBusError::AccessDenied, QStringLiteral("Unexpected device"));
        return;
    }
    // This is BlueZ's callback, not a second local DisconnectProfile request.
    if (m_transport->m_disconnecting) {
        m_transport->m_socket.abort();
        m_transport->m_socket.close();
    } else {
        m_transport->finishDisconnect();
    }
}

SppTransport::SppTransport(QObject *parent) : QObject(parent), m_profile(this) {
    connect(&m_socket, &QLocalSocket::readyRead, this, [this] {
        if (m_announcedConnected && !m_disconnecting) emit readyRead();
    });
    connect(&m_socket, &QLocalSocket::bytesWritten, this, &SppTransport::bytesWritten);
    connect(&m_socket, &QLocalSocket::disconnected, this, [this] {
        if (m_disconnecting || m_devicePath.isEmpty()) return;
        if (m_connecting)
            fail(QStringLiteral("Канал SPP закрылся во время подключения."));
        else
            finishDisconnect();
    });
    connect(&m_socket, static_cast<void (QLocalSocket::*)(QLocalSocket::LocalSocketError)>(&QLocalSocket::error),
            this, [this](QLocalSocket::LocalSocketError error) {
        if (error != QLocalSocket::PeerClosedError && !m_disconnecting) fail(m_socket.errorString());
    });
}

void SppTransport::connectToDevice() {
    if (isBusy()) return;
    auto bus = QDBusConnection::systemBus();
    if (!bus.isConnected() || (!m_exported && !bus.registerObject(
                                    profilePath, &m_profile, QDBusConnection::ExportAllSlots))) {
        emit failed(QStringLiteral("Не удалось экспортировать профиль SPP на системной шине D-Bus."));
        return;
    }
    m_exported = true;
    m_connecting = true;
    const auto attempt = ++m_attempt;
    QTimer::singleShot(30000, this, [this, attempt] {
        if (m_connecting && attempt == m_attempt) fail(QStringLiteral("Истекло время подключения к ESP32-UART-Bridge."));
    });

    auto owner = QDBusMessage::createMethodCall(QStringLiteral("org.freedesktop.DBus"),
            QStringLiteral("/org/freedesktop/DBus"), QStringLiteral("org.freedesktop.DBus"),
            QStringLiteral("GetNameOwner"));
    owner << bluez;
    auto *watcher = new QDBusPendingCallWatcher(bus.asyncCall(owner, 5000), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, attempt](QDBusPendingCallWatcher *w) {
        const QDBusPendingReply<QString> reply = *w;
        w->deleteLater();
        if (attempt != m_attempt || !m_connecting) return;
        if (reply.isError()) { fail(QStringLiteral("BlueZ недоступен: ") + reply.error().message()); return; }
        if (m_owner != reply.value()) m_registered = false;
        m_owner = reply.value();
        if (m_registered) { findDevice(attempt); return; }
        const QVariantMap options{{QStringLiteral("Name"), QStringLiteral("Lab_2 Serial Port")},
                                  {QStringLiteral("Role"), QStringLiteral("client")},
                                  {QStringLiteral("RequireAuthentication"), true}};
        auto *registration = new QDBusPendingCallWatcher(QDBusConnection::systemBus().asyncCall(
                call(QStringLiteral("/org/bluez"), manager, QStringLiteral("RegisterProfile"),
                     {QVariant::fromValue(QDBusObjectPath(profilePath)), sppUuid, options}), 5000), this);
        connect(registration, &QDBusPendingCallWatcher::finished, this, [this, attempt](QDBusPendingCallWatcher *r) {
            const QDBusPendingReply<> result = *r;
            r->deleteLater();
            if (!result.isError()) m_registered = true;
            if (attempt != m_attempt || !m_connecting) return;
            if (result.isError() && !m_registered) {
                fail(QStringLiteral("Не удалось зарегистрировать SPP: ") + result.error().message());
                return;
            }
            findDevice(attempt);
        });
    });
}

void SppTransport::findDevice(unsigned attempt) {
    auto *watcher = new QDBusPendingCallWatcher(QDBusConnection::systemBus().asyncCall(
        call(QStringLiteral("/"), QStringLiteral("org.freedesktop.DBus.ObjectManager"),
             QStringLiteral("GetManagedObjects")), 5000), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, attempt](QDBusPendingCallWatcher *w) {
        const auto reply = w->reply();
        w->deleteLater();
        if (attempt != m_attempt || !m_connecting) return;
        if (reply.type() == QDBusMessage::ErrorMessage || reply.arguments().size() != 1) {
            fail(QStringLiteral("Не удалось получить список Bluetooth-устройств: ") + reply.errorMessage());
            return;
        }
        const auto objects = qvariant_cast<QDBusArgument>(reply.arguments().first());
        if (objects.currentSignature() != QStringLiteral("a{oa{sa{sv}}}")) {
            fail(QStringLiteral("BlueZ вернул неожиданный формат списка устройств."));
            return;
        }
        QStringList matches;
        objects.beginMap();
        while (!objects.atEnd()) {
            objects.beginMapEntry();
            QDBusObjectPath path;
            objects >> path;
            objects.beginMap();
            while (!objects.atEnd()) {
                objects.beginMapEntry();
                QString interface;
                QVariantMap properties;
                objects >> interface >> properties;
                objects.endMapEntry();
                if (interface == deviceInterface && properties.value(QStringLiteral("Paired")).toBool() &&
                    (properties.value(QStringLiteral("Name")).toString().compare(bridgeName, Qt::CaseInsensitive) == 0 ||
                     properties.value(QStringLiteral("Alias")).toString().compare(bridgeName, Qt::CaseInsensitive) == 0))
                    matches.append(path.path());
            }
            objects.endMap();
            objects.endMapEntry();
        }
        objects.endMap();
        if (matches.size() != 1) {
            fail(matches.isEmpty() ? QStringLiteral("Сопрягите ESP32-UART-Bridge в настройках Bluetooth планшета.") :
                                     QStringLiteral("Найдено несколько сопряжённых ESP32-UART-Bridge. Оставьте одному имя ESP32-UART-Bridge."));
            return;
        }
        m_devicePath = matches.first();
        m_connectReplyPending = true;
        auto *connection = new QDBusPendingCallWatcher(QDBusConnection::systemBus().asyncCall(
            call(m_devicePath, deviceInterface, QStringLiteral("ConnectProfile"), {sppUuid}), 18000), this);
        connect(connection, &QDBusPendingCallWatcher::finished, this, [this, attempt](QDBusPendingCallWatcher *c) {
            const QDBusPendingReply<> result = *c;
            c->deleteLater();
            if (attempt != m_attempt) return;
            m_connectReplyPending = false;
            if (m_disconnecting) {
                disconnectProfile();
            } else if (result.isError()) {
                fail(QStringLiteral("Не удалось подключиться к ESP32-UART-Bridge: ") + result.error().message());
            } else {
                finishConnectIfReady();
            }
        });
    });
}

bool SppTransport::adopt(const QDBusObjectPath &device, const QDBusUnixFileDescriptor &fd) {
    if (!m_connecting || m_socket.isOpen() || device.path() != m_devicePath || !fd.isValid()) return false;
    // Duplicate the fd: the D-Bus argument owns the original; QLocalSocket owns the duplicate.
    const int socketFd = ::dup(fd.fileDescriptor());
    if (socketFd < 0) return false;
    if (!m_socket.setSocketDescriptor(socketFd)) { ::close(socketFd); return false; }
    finishConnectIfReady();
    return true;
}

void SppTransport::finishConnectIfReady() {
    if (!m_connecting || m_connectReplyPending || !m_socket.isOpen()) return;
    m_connecting = false;
    m_announcedConnected = true;
    emit connected();
    if (!m_disconnecting && m_socket.bytesAvailable()) emit readyRead();
}

void SppTransport::disconnectFromDevice() {
    if (m_disconnecting) return;
    if (m_devicePath.isEmpty()) {
        if (m_connecting) finishDisconnect();
        return;
    }
    m_connecting = false;
    m_disconnecting = true;
    emit disconnectingChanged();
    // BlueZ cannot tear down an external profile while ConnectProfile is pending.
    if (!m_connectReplyPending) disconnectProfile();
}

void SppTransport::disconnectProfile() {
    const auto attempt = m_attempt;
    auto *watcher = new QDBusPendingCallWatcher(QDBusConnection::systemBus().asyncCall(
        call(m_devicePath, deviceInterface, QStringLiteral("DisconnectProfile"), {sppUuid}), 5000), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, attempt](QDBusPendingCallWatcher *w) {
        const QDBusPendingReply<> result = *w;
        w->deleteLater();
        if (attempt != m_attempt || !m_disconnecting) return;
        const auto error = result.error();
        if (error.isValid() && m_socket.socketDescriptor() >= 0) {
            // Closing only our duplicate does not shut down BlueZ's RFCOMM channel.
            ::shutdown(m_socket.socketDescriptor(), SHUT_RDWR);
        }
        finishDisconnect();
        if (error.isValid() && error.name() != QStringLiteral("org.bluez.Error.NotConnected")) {
            emit failed(QStringLiteral("BlueZ не подтвердил отключение SPP: ") + error.message());
        }
    });
}

void SppTransport::finishDisconnect() {
    const bool wasDisconnecting = m_disconnecting;
    const bool wasConnected = m_announcedConnected;
    ++m_attempt;
    m_connecting = false;
    m_connectReplyPending = false;
    m_announcedConnected = false;
    m_devicePath.clear();
    m_socket.abort();
    // In Qt 5.6 abort() can leave QLocalSocket's QIODevice open.
    m_socket.close();
    m_disconnecting = false;
    if (wasConnected) emit disconnected();
    if (wasDisconnecting) emit disconnectingChanged();
}

void SppTransport::fail(const QString &message) {
    disconnectFromDevice();
    emit failed(message);
}
