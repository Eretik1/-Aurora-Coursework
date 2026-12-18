#include "connectionmanager.h"
#include <QFile>
#include <QDir>
#include <QStandardPaths>
#include <QDateTime>
#include <QTextStream>
#include <QDebug>
#include <QFileInfo>

ConnectionManager::ConnectionManager(QObject *parent) : QObject(parent) {
    m_socket = new SppTransport(this);
    connect(m_socket, &SppTransport::connected, this, &ConnectionManager::onConnected);
    connect(m_socket, &SppTransport::disconnected, this, &ConnectionManager::onDisconnected);
    connect(m_socket, &SppTransport::disconnectingChanged, this, &ConnectionManager::isDisconnectingChanged);
    connect(m_socket, &SppTransport::readyRead, this, &ConnectionManager::onReadyRead);
    connect(m_socket, &SppTransport::failed, this, &ConnectionManager::onError);
    connect(m_socket, &SppTransport::bytesWritten, this, &ConnectionManager::onBytesWritten);
}

void ConnectionManager::toggleConnection() {
    if (isDisconnecting()) return;
    if (m_socket->isBusy()) {
        m_socket->disconnectFromDevice();
    } else {
        appendLog(QStringLiteral("Попытка подключения к ESP32-UART-Bridge..."));
        m_socket->connectToDevice();
    }
}

void ConnectionManager::onConnected() {
    m_isConnected = true;
    emit isConnectedChanged();
    appendLog("SUCCESS: Connected to ESP32-UART-Bridge.");
}

void ConnectionManager::onDisconnected() {
    m_isConnected = false;
    m_totalBytesToSend = 0;
    m_bytesSent = 0;
    if (m_uploadProgress != 0 && m_uploadProgress != 100) {
        m_uploadProgress = 0;
        emit uploadProgressChanged();
    }
    emit isConnectedChanged();
    appendLog("Connection closed.");

    if (m_targetConnected) {
        m_targetConnected = false;
        emit targetConnectedChanged();
    }
}

void ConnectionManager::onReadyRead() {
    QByteArray data = m_socket->readAll();
    QString text = QString::fromUtf8(data);

    appendLog(text.trimmed());

    if (text.contains("Bootloader sync OK") || text.contains("Target started")) {
        if (!m_targetConnected) {
            m_targetConnected = true;
            emit targetConnectedChanged();
            appendLog("[SYS] Target MCU detected and connected!");
        }
    }

    if (text.contains("Bootloader sync FAILED")) {
        if (m_targetConnected) {
            m_targetConnected = false;
            emit targetConnectedChanged();
            appendLog("[SYS] Target MCU disconnected!");
        }
    }
}

void ConnectionManager::onError(const QString &message) {
    appendLog("ERROR: " + message);
}

void ConnectionManager::appendLog(const QString &msg) {
    m_logText += msg + "\n";
    emit logTextChanged();

    QString logDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    QDir().mkpath(logDir);

    QFile file(logDir + "/app.log");
    if (file.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text)) {
        QTextStream out(&file);
        QString timestamp = QDateTime::currentDateTime().toString("yyyy-MM-dd HH:mm:ss");
        out << "[" << timestamp << "] " << msg << "\n";
        file.close();
    }
}

void ConnectionManager::uploadFirmware(const QString &filePath) {
    if (!m_isConnected || isDisconnecting()) {
        appendLog("ERROR: Device not connected or disconnecting.");
        return;
    }

    if (m_totalBytesToSend > 0) {
        appendLog("ERROR: An upload is already in progress.");
        return;
    }

    QString localPath = filePath;
    if (localPath.startsWith("file://")) {
        localPath = localPath.remove("file://");
    }

    QFile file(localPath);
    if (!file.open(QIODevice::ReadOnly)) {
        appendLog("ERROR: Cannot open file: " + filePath);
        return;
    }

    QByteArray fileData = file.readAll();
    file.close();

    if (fileData.size() > 14000) {
        appendLog("ERROR: File too big (max 14000 bytes). Current: " + QString::number(fileData.size()));
        return;
    }

    appendLog("Preparing to send: " + filePath);
    appendLog("File size: " + QString::number(fileData.size()) + " bytes");

    m_bytesSent = 0;
    m_uploadProgress = 0;
    emit uploadProgressChanged();

    m_totalBytesToSend = 4 + fileData.size();

    quint32 size = fileData.size();
    QByteArray header(4, 0);
    header[0] = char(size & 0xFF);
    header[1] = char((size >> 8) & 0xFF);
    header[2] = char((size >> 16) & 0xFF);
    header[3] = char((size >> 24) & 0xFF);

    const QByteArray payload = header + fileData;
    if (m_socket->write(payload) != payload.size()) {
        m_socket->disconnectFromDevice();
        onError(QStringLiteral("Не удалось записать прошивку в Bluetooth-сокет."));
        return;
    }

    emit firmwareUploaded(QFileInfo(localPath).fileName(), localPath, fileData.size());

    appendLog("Firmware data queued for sending.");
}

void ConnectionManager::onBytesWritten(qint64 bytes) {
    if (m_totalBytesToSend > 0) {
        m_bytesSent += bytes;

        int percent = int((m_bytesSent * 100) / m_totalBytesToSend);
        if (percent > 100) percent = 100;

        if (percent != m_uploadProgress) {
            m_uploadProgress = percent;
            emit uploadProgressChanged();
            emit progressChanged(percent);
        }
        if (m_bytesSent >= m_totalBytesToSend) {
            m_totalBytesToSend = 0;
            appendLog("Firmware bytes written to Bluetooth socket.");
        }
    }
}

void ConnectionManager::clearLog() {
    m_logText.clear();
    emit logTextChanged();

    QString logDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    QFile file(logDir + "/app.log");
    if (file.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
        file.close();
    }
}


