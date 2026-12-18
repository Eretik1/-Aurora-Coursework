#include "spptransport.h"

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusPendingCallWatcher>
#include <QDBusVirtualObject>
#include <QElapsedTimer>
#include <QThread>
#include <cstdio>
#include <functional>
#include <sys/socket.h>
#include <unistd.h>

using Interfaces = QMap<QString, QVariantMap>;
using Objects = QMap<QDBusObjectPath, Interfaces>;
Q_DECLARE_METATYPE(Interfaces)
Q_DECLARE_METATYPE(Objects)

namespace {
const QString device = QStringLiteral("/org/bluez/hci0/dev_00_00_00_00_00_01");
const QString iface = QStringLiteral("org.bluez.Device1");
const QString uuid = QStringLiteral("00001101-0000-1000-8000-00805f9b34fb");

bool waitFor(const std::function<bool()> &predicate) {
    QElapsedTimer timer;
    timer.start();
    while (!predicate() && timer.elapsed() < 2000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents);
        QThread::msleep(1);
    }
    return predicate();
}

#define CHECK(condition, message) \
    do { if (!(condition)) { std::fprintf(stderr, "FAIL: %s\n", message); return 1; } } while (false)

// Own the daemon's fd independently of the app, and withhold the method
// reply even after RequestDisconnection was acknowledged by the app.
class TestBluez : public QDBusVirtualObject {
public:
    explicit TestBluez(const QDBusConnection &bus) : m_bus(bus) {}
    ~TestBluez() override { closeLink(); }

    QString introspect(const QString &) const override { return {}; }

    bool handleMessage(const QDBusMessage &msg, const QDBusConnection &bus) override {
        const auto args = msg.arguments();
        if (msg.member() == QStringLiteral("GetManagedObjects")) {
            const QVariantMap props{{QStringLiteral("Name"), QStringLiteral("ESP32-UART-Bridge")},
                                    {QStringLiteral("Paired"), true}};
            const Objects result{{QDBusObjectPath(device), Interfaces{{iface, props}}}};
            return bus.send(msg.createReply(QVariant::fromValue(result)));
        }
        if (msg.member() == QStringLiteral("RegisterProfile")) {
            m_app = msg.service();
            m_profile = qvariant_cast<QDBusObjectPath>(args.value(0)).path();
            return bus.send(msg.createReply());
        }
        if (msg.path() != device || args.value(0).toString() != uuid) return false;
        if (msg.member() == QStringLiteral("ConnectProfile")) {
            ++connectCalls;
            int link[2];
            if (m_fd >= 0 || !m_disconnect.service().isEmpty())
                return bus.send(msg.createErrorReply(QStringLiteral("org.bluez.Error.AlreadyConnected"),
                                                     QStringLiteral("Old channel still open")));
            if (::socketpair(AF_UNIX, SOCK_STREAM, 0, link) != 0) return false;
            m_fd = link[0];
            m_peer = link[1];
            const QDBusUnixFileDescriptor fd(m_fd);
            profileCall(QStringLiteral("NewConnection"),
                {QVariant::fromValue(QDBusObjectPath(device)), QVariant::fromValue(fd), QVariantMap{}},
                [this, msg](const QDBusMessage &reply) {
                    if (reply.type() == QDBusMessage::ErrorMessage) {
                        closeLink();
                        m_bus.send(msg.createErrorReply(QStringLiteral("org.bluez.Error.Failed"), reply.errorMessage()));
                    } else {
                        m_bus.send(msg.createReply());
                    }
                });
            return true;
        }
        if (msg.member() == QStringLiteral("DisconnectProfile")) {
            ++disconnectCalls;
            closeAcknowledged = false;
            m_disconnect = msg;
            profileCall(QStringLiteral("RequestDisconnection"), {QVariant::fromValue(QDBusObjectPath(device))},
                [this](const QDBusMessage &reply) {
                    closeAcknowledged = reply.type() == QDBusMessage::ReplyMessage;
                });
            return true;
        }
        return false;
    }

    void completeDisconnect() {
        closeLink();
        m_bus.send(m_disconnect.createReply());
        m_disconnect = QDBusMessage();
    }

    bool sendData(const QByteArray &data) const {
        return m_peer >= 0 && ::send(m_peer, data.constData(), data.size(), MSG_NOSIGNAL) == data.size();
    }

    int connectCalls = 0;
    int disconnectCalls = 0;
    bool closeAcknowledged = false;

private:
    void profileCall(const QString &method, const QVariantList &args,
                     const std::function<void(const QDBusMessage &)> &finished) {
        auto message = QDBusMessage::createMethodCall(m_app, m_profile, QStringLiteral("org.bluez.Profile1"), method);
        message.setArguments(args);
        auto *watcher = new QDBusPendingCallWatcher(m_bus.asyncCall(message, 1500), this);
        connect(watcher, &QDBusPendingCallWatcher::finished, this, [finished](QDBusPendingCallWatcher *w) {
            finished(w->reply());
            w->deleteLater();
        });
    }

    void closeLink() {
        if (m_fd >= 0) ::close(m_fd);
        if (m_peer >= 0) ::close(m_peer);
        m_fd = m_peer = -1;
    }

    QDBusConnection m_bus;
    QString m_app;
    QString m_profile;
    QDBusMessage m_disconnect;
    int m_fd = -1;
    int m_peer = -1;
};
}

int main(int argc, char **argv) {
    // Never use the real system bus in this test.
    const auto address = qgetenv("DBUS_SESSION_BUS_ADDRESS");
    CHECK(!address.isEmpty(), "launch with dbus-run-session");
    qputenv("DBUS_SYSTEM_BUS_ADDRESS", address);
    QCoreApplication app(argc, argv);
    qDBusRegisterMetaType<Interfaces>();
    qDBusRegisterMetaType<Objects>();
    auto bus = QDBusConnection::connectToBus(QString::fromUtf8(address), QStringLiteral("test.bluez"));
    CHECK(bus.isConnected(), "private test bus is not available");
    TestBluez bluez(bus);
    CHECK(bus.registerService(QStringLiteral("org.bluez")), "could not register test BlueZ");
    CHECK(bus.registerVirtualObject(QStringLiteral("/"), &bluez), "could not export ObjectManager");
    CHECK(bus.registerVirtualObject(QStringLiteral("/org/bluez"), &bluez), "could not export ProfileManager1");
    CHECK(bus.registerVirtualObject(device, &bluez), "could not export Device1");

    SppTransport transport;
    int opened = 0, closed = 0;
    QByteArray received;
    QString lastError;
    QObject::connect(&transport, &SppTransport::connected, [&] { ++opened; });
    QObject::connect(&transport, &SppTransport::disconnected, [&] { ++closed; });
    QObject::connect(&transport, &SppTransport::failed, [&](const QString &msg) { lastError = msg; qWarning() << msg; });
    QObject::connect(&transport, &SppTransport::readyRead, [&] { received += transport.readAll(); });

    for (int cycle = 1; cycle <= 2; ++cycle) {
        received.clear();
        transport.connectToDevice();
        CHECK(waitFor([&] { return opened == cycle; }), "channel did not open");
        CHECK(bluez.connectCalls == cycle, "unexpected connect request");
        CHECK(bluez.sendData("spp data") && waitFor([&] { return received == "spp data"; }),
              "could not read from the passed socket");

        transport.disconnectFromDevice();
        CHECK(waitFor([&] { return bluez.disconnectCalls == cycle; }), "DISCONNECT did not call BlueZ DisconnectProfile");
        CHECK(waitFor([&] { return bluez.closeAcknowledged; }), "Profile1.RequestDisconnection was not acknowledged");
        CHECK(transport.isBusy() && closed == cycle - 1, "channel advertised as idle before BlueZ replied");
        transport.connectToDevice();
        transport.disconnectFromDevice();
        bluez.completeDisconnect();
        CHECK(waitFor([&] { return closed == cycle; }), "disconnect did not finish");
        CHECK(!transport.isBusy(), "cannot reconnect once BlueZ replies");
        CHECK(bluez.connectCalls == cycle && bluez.disconnectCalls == cycle, "overlapping BlueZ requests");
        CHECK(lastError.isEmpty(), "SPP connection lifecycle reported an error");
    }
    std::puts("PASS: two SPP cycles with delayed BlueZ teardown and real descriptor I/O");
    return 0;
}
