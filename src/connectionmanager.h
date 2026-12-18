#pragma once
#include <QObject>
#include <QString>
#include "spptransport.h"
#include <QVariantList>

class ConnectionManager : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool isConnected READ isConnected NOTIFY isConnectedChanged)
    Q_PROPERTY(bool isDisconnecting READ isDisconnecting NOTIFY isDisconnectingChanged)
    Q_PROPERTY(QString logText READ logText NOTIFY logTextChanged)
    Q_PROPERTY(int uploadProgress READ uploadProgress NOTIFY uploadProgressChanged)
    Q_PROPERTY(bool targetConnected READ targetConnected NOTIFY targetConnectedChanged)

public:
    explicit ConnectionManager(QObject *parent = nullptr);

    bool isConnected() const { return m_isConnected; }
    bool isDisconnecting() const { return m_socket->isDisconnecting(); }
    QString logText() const { return m_logText; }
    int uploadProgress() const { return m_uploadProgress; }
    bool targetConnected() const { return m_targetConnected; }

    Q_INVOKABLE void toggleConnection();
    Q_INVOKABLE void uploadFirmware(const QString &filePath);
    Q_INVOKABLE void clearLog();

signals:
    void isConnectedChanged();
    void isDisconnectingChanged();
    void logTextChanged();
    void progressChanged(int percent);
    void uploadProgressChanged();
    void targetConnectedChanged();
    void firmwareUploaded(const QString &fileName, const QString &filePath, int fileSize);

private slots:
    void onConnected();
    void onDisconnected();
    void onReadyRead();
    void onError(const QString &message);
    void onBytesWritten(qint64 bytes);

private:
    void appendLog(const QString &msg);
    qint64 m_totalBytesToSend = 0;
    qint64 m_bytesSent = 0;
    int m_uploadProgress = 0;
    bool m_targetConnected = false;

    SppTransport *m_socket = nullptr;
    bool m_isConnected = false;
    QString m_logText;

};
