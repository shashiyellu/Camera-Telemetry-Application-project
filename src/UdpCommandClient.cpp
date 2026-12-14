#include "network/UdpCommandClient.h"

#include <QJsonDocument>
#include <QJsonParseError>
#include <QDebug>
#include <QNetworkDatagram>
#include <QRegularExpression>
#include <QUuid>

#include <cmath>
#include <utility>

namespace {
void setError(QString *error, const QString &message)
{
    if (error) *error = message;
}

bool isUuid(const QString &value)
{
    static const QRegularExpression pattern(QStringLiteral(
        "^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-"
        "[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$"));
    return pattern.match(value).hasMatch() && !QUuid(value).isNull();
}

bool knownCommand(const QString &name)
{
    static const QStringList commands = {
        QStringLiteral("camera.start_stream"), QStringLiteral("camera.stop_stream"),
        QStringLiteral("camera.pause_stream"), QStringLiteral("camera.resume_stream"),
        QStringLiteral("camera.forward"), QStringLiteral("camera.rewind"),
        QStringLiteral("camera.go_live"), QStringLiteral("camera.set_resolution")
    };
    return commands.contains(name);
}

bool validParameters(const QString &name, const QJsonObject &parameters, QString *error)
{
    if (!knownCommand(name)) {
        setError(error, QStringLiteral("Unsupported camera command."));
        return false;
    }
    if (name != QStringLiteral("camera.set_resolution")) {
        if (!parameters.isEmpty()) {
            setError(error, QStringLiteral("This camera command requires an empty parameters object."));
            return false;
        }
        return true;
    }

    if (parameters.size() != 2 || !parameters.value(QStringLiteral("width")).isDouble()
        || !parameters.value(QStringLiteral("height")).isDouble()) {
        setError(error, QStringLiteral("Resolution parameters must contain integer width and height."));
        return false;
    }
    const double w = parameters.value(QStringLiteral("width")).toDouble();
    const double h = parameters.value(QStringLiteral("height")).toDouble();
    if (std::floor(w) != w || std::floor(h) != h
        || !((w == 640 && h == 480) || (w == 1280 && h == 720) || (w == 1920 && h == 1080))) {
        setError(error, QStringLiteral("Supported resolutions are 640x480, 1280x720, and 1920x1080."));
        return false;
    }
    return true;
}
}

UdpCommandClient::UdpCommandClient(QObject *parent) : QObject(parent)
{
    connect(&socket_, &QUdpSocket::readyRead, this, &UdpCommandClient::readPendingDatagrams);
    connect(&socket_, &QUdpSocket::errorOccurred, this,
            [this](QAbstractSocket::SocketError) {
                if (socket_.error() != QAbstractSocket::UnknownSocketError)
                    emit networkError(socket_.errorString());
            });
}

UdpCommandClient::~UdpCommandClient() = default;

bool UdpCommandClient::configure(const QHostAddress &targetIpv4, quint16 targetPort,
                                 int acknowledgementTimeoutMs,
                                 const QHostAddress &localBindAddress, quint16 localPort,
                                 QString *error)
{
    configured_ = false;
    configurationError_.clear();
    if (targetIpv4.protocol() != QAbstractSocket::IPv4Protocol || targetIpv4.isNull()) {
        configurationError_ = QStringLiteral("Command target must be a configured IPv4 address literal.");
    } else if (targetPort == 0) {
        configurationError_ = QStringLiteral("Command destination port must be between 1 and 65535.");
    } else if (acknowledgementTimeoutMs < 100 || acknowledgementTimeoutMs > 60000) {
        configurationError_ = QStringLiteral("Acknowledgement timeout must be from 100 to 60000 ms.");
    } else if (localBindAddress.protocol() != QAbstractSocket::IPv4Protocol) {
        configurationError_ = QStringLiteral("Command socket must bind to an IPv4 address.");
    } else if (socket_.state() == QAbstractSocket::BoundState
               && (socket_.localPort() != localPort || socket_.localAddress() != localBindAddress)) {
        configurationError_ = QStringLiteral("Command socket is already bound with different settings.");
    } else {
        if (socket_.state() != QAbstractSocket::BoundState
            && !socket_.bind(localBindAddress, localPort)) {
            configurationError_ = QStringLiteral("Unable to bind command socket: %1").arg(socket_.errorString());
            qWarning().noquote() << QStringLiteral("Camera UDP socket bind failed for destination %1:%2: %3")
                                        .arg(targetIpv4.toString())
                                        .arg(targetPort)
                                        .arg(socket_.errorString());
        } else {
            targetAddress_ = targetIpv4;
            targetPort_ = targetPort;
            acknowledgementTimeoutMs_ = acknowledgementTimeoutMs;
            configured_ = true;
            qInfo().noquote() << QStringLiteral("Camera UDP socket bound locally to %1:%2; destination %3:%4")
                                     .arg(socket_.localAddress().toString())
                                     .arg(socket_.localPort())
                                     .arg(targetAddress_.toString())
                                     .arg(targetPort_);
        }
    }
    if (error) *error = configurationError_;
    return configured_;
}

bool UdpCommandClient::configureFromEnvironment(QString *error)
{
    bool portOk = false;
    const QByteArray portText = qgetenv("CAMERATELEMETRY_COMMAND_PORT");
    const uint port = portText.isEmpty() ? 5006U : portText.toUInt(&portOk);
    if (!portText.isEmpty() && (!portOk || port == 0 || port > 65535U)) {
        setError(error, QStringLiteral("CAMERATELEMETRY_COMMAND_PORT must be between 1 and 65535."));
        return false;
    }

    bool timeoutOk = false;
    const QByteArray timeoutText = qgetenv("CAMERATELEMETRY_COMMAND_TIMEOUT_MS");
    const int timeout = timeoutText.isEmpty() ? 5000 : timeoutText.toInt(&timeoutOk);
    if (!timeoutText.isEmpty() && (!timeoutOk || timeout < 100 || timeout > 60000)) {
        setError(error, QStringLiteral("CAMERATELEMETRY_COMMAND_TIMEOUT_MS must be from 100 to 60000."));
        return false;
    }

    const QString addressText = QString::fromLocal8Bit(
        qgetenv("CAMERATELEMETRY_COMMAND_TARGET_IPV4")).trimmed();
    QHostAddress address;
    if (addressText.isEmpty() || !address.setAddress(addressText)
        || address.protocol() != QAbstractSocket::IPv4Protocol) {
        setError(error, QStringLiteral("Set CAMERATELEMETRY_COMMAND_TARGET_IPV4 to Laptop 2's IPv4 address."));
        return false;
    }
    return configure(address, static_cast<quint16>(port), timeout, QHostAddress::AnyIPv4, 0, error);
}

QByteArray UdpCommandClient::createCommandJson(const QString &commandId,
                                               const QString &commandName,
                                               const QJsonObject &parameters)
{
    QJsonObject object;
    object.insert(QStringLiteral("protocol"), QStringLiteral("camera-telemetry-command"));
    object.insert(QStringLiteral("schema_version"), 1);
    object.insert(QStringLiteral("command_id"), commandId);
    object.insert(QStringLiteral("command_name"), commandName);
    object.insert(QStringLiteral("parameters"), parameters);
    return QJsonDocument(object).toJson(QJsonDocument::Compact);
}

QString UdpCommandClient::sendCommand(const QString &commandName, const QJsonObject &parameters)
{
    const QString commandId = QUuid::createUuid().toString(QUuid::WithoutBraces).toLower();
    emit commandPending(commandId, commandName);

    QString error;
    if (!validParameters(commandName, parameters, &error)) {
        qWarning().noquote() << QStringLiteral("Camera UDP command=%1 destination=%2:%3 result=not sent reason=%4")
                                    .arg(commandName,
                                         configured_ ? targetAddress_.toString()
                                                     : QString::fromLocal8Bit(qgetenv("CAMERATELEMETRY_COMMAND_TARGET_IPV4")).trimmed(),
                                         configured_ ? QString::number(targetPort_)
                                                     : QString::fromLocal8Bit(qgetenv("CAMERATELEMETRY_COMMAND_PORT")).trimmed(),
                                         error);
        emit commandFinished(commandId, commandName, QStringLiteral("failure"), error, parameters);
        return {};
    }
    if (!configured_ && !configureFromEnvironment(&error)) {
        const QString destination = QString::fromLocal8Bit(
            qgetenv("CAMERATELEMETRY_COMMAND_TARGET_IPV4")).trimmed();
        const QString port = QString::fromLocal8Bit(qgetenv("CAMERATELEMETRY_COMMAND_PORT")).trimmed();
        qWarning().noquote() << QStringLiteral("Camera UDP command=%1 destination=%2:%3 result=not sent reason=%4")
                                    .arg(commandName, destination,
                                         port.isEmpty() ? QStringLiteral("5006") : port, error);
        emit commandFinished(commandId, commandName, QStringLiteral("failure"), error, parameters);
        return {};
    }

    const QByteArray payload = createCommandJson(commandId, commandName, parameters);
    auto *timeout = new QTimer(this);
    timeout->setSingleShot(true);
    pending_.insert(commandId, {commandName, parameters, timeout});
    connect(timeout, &QTimer::timeout, this, [this, commandId]() {
        finishCommand(commandId, QStringLiteral("timeout"),
                      QStringLiteral("No acknowledgement received before the command timeout."));
    });
    timeout->start(acknowledgementTimeoutMs_);

    const qint64 bytesSent = socket_.writeDatagram(payload, targetAddress_, targetPort_);
    if (bytesSent != payload.size()) {
        const QString socketError = QStringLiteral("Could not send camera command: %1").arg(socket_.errorString());
        qWarning().noquote() << QStringLiteral("Camera UDP command=%1 destination=%2:%3 result=failed bytes=%4/%5 error=%6")
                                    .arg(commandName, targetAddress_.toString())
                                    .arg(targetPort_)
                                    .arg(bytesSent)
                                    .arg(payload.size())
                                    .arg(socket_.errorString());
        emit networkError(socketError);
        finishCommand(commandId, QStringLiteral("failure"), socketError);
        return {};
    }
    qInfo().noquote() << QStringLiteral("Camera UDP command=%1 destination=%2:%3 result=sent bytes=%4 local_port=%5")
                             .arg(commandName, targetAddress_.toString())
                             .arg(targetPort_)
                             .arg(bytesSent)
                             .arg(socket_.localPort());
    return commandId;
}

quint16 UdpCommandClient::localPort() const noexcept { return socket_.localPort(); }
int UdpCommandClient::pendingCommandCount() const noexcept { return pending_.size(); }

std::optional<CommandAckMessage> UdpCommandClient::parseAcknowledgement(const QByteArray &datagram,
                                                                         QString *error)
{
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(datagram, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        setError(error, QStringLiteral("Acknowledgement is not a valid JSON object."));
        return std::nullopt;
    }
    const QJsonObject object = document.object();
    const QStringList fields = {QStringLiteral("protocol"), QStringLiteral("schema_version"),
                                QStringLiteral("command_id"), QStringLiteral("status"),
                                QStringLiteral("status_message")};
    bool exactFields = object.size() == fields.size();
    for (const QString &field : fields) exactFields = exactFields && object.contains(field);
    const QString id = object.value(QStringLiteral("command_id")).toString();
    const QString status = object.value(QStringLiteral("status")).toString();
    if (!exactFields
        || object.value(QStringLiteral("protocol")).toString() != QStringLiteral("camera-telemetry-command-ack")
        || !object.value(QStringLiteral("protocol")).isString()
        || !object.value(QStringLiteral("schema_version")).isDouble()
        || object.value(QStringLiteral("schema_version")).toDouble() != 1.0
        || !object.value(QStringLiteral("command_id")).isString() || !isUuid(id)
        || !object.value(QStringLiteral("status")).isString()
        || (status != QStringLiteral("success") && status != QStringLiteral("failure"))
        || !object.value(QStringLiteral("status_message")).isString()) {
        setError(error, QStringLiteral("Acknowledgement fields or values do not match Laptop 2's protocol."));
        return std::nullopt;
    }
    if (error) error->clear();
    return CommandAckMessage{id, status, object.value(QStringLiteral("status_message")).toString()};
}

void UdpCommandClient::readPendingDatagrams()
{
    while (socket_.hasPendingDatagrams()) {
        const QNetworkDatagram datagram = socket_.receiveDatagram(4097);
        if (!datagram.isValid() || datagram.data().size() > 4096) continue;
        if (datagram.senderAddress() != targetAddress_) continue;
        QString error;
        const auto acknowledgement = parseAcknowledgement(datagram.data(), &error);
        if (!acknowledgement) continue;
        auto it = pending_.find(acknowledgement->commandId);
        if (it == pending_.end()) continue;
        const QString id = acknowledgement->commandId;
        finishCommand(id, acknowledgement->status, acknowledgement->statusMessage);
    }
}

void UdpCommandClient::finishCommand(const QString &commandId, const QString &status,
                                     const QString &message)
{
    auto it = pending_.find(commandId);
    if (it == pending_.end()) return;
    const PendingCommand pending = it.value();
    pending_.erase(it);
    if (pending.timeout) {
        pending.timeout->stop();
        pending.timeout->deleteLater();
    }
    emit commandFinished(commandId, pending.commandName, status, message, pending.parameters);
}
