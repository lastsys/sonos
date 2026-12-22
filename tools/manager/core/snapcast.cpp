// SPDX-License-Identifier: GPL-3.0-only
#include "snapcast.h"

#include <QDeadlineTimer>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTcpSocket>

#include <algorithm>

namespace wembley::snapcast {

namespace {

constexpr int kRequestId = 1;
constexpr qint64 kMaxResponse = 16 * 1024 * 1024;

QString str(const QJsonObject &o, const char *key)
{
    return o.value(QLatin1StringView(key)).toString();
}

// The server listens on both families; IPv4 peers show up as "::ffff:a.b.c.d".
QString plainAddress(const QString &ip)
{
    QHostAddress a(ip);
    bool v4 = false;
    const quint32 ip4 = a.toIPv4Address(&v4);
    if (v4)
        return QHostAddress(ip4).toString();
    return ip;
}

}  // namespace

bool Client::isWembley() const
{
    return mac.startsWith(QLatin1StringView("00:0e:58:"));
}

bool parseServer(const QString &text, QString *host, quint16 *port, QString *error)
{
    QString h = text.trimmed();
    quint16 p = kControlPort;
    QString portText;
    if (h.startsWith(u'[')) {   // [v6] or [v6]:port
        const qsizetype close = h.indexOf(u']');
        if (close < 0) {
            *error = QStringLiteral("missing ']' in %1").arg(text);
            return false;
        }
        const QString rest = h.mid(close + 1);
        if (!rest.isEmpty() && !rest.startsWith(u':')) {
            *error = QStringLiteral("not host[:port]: %1").arg(text);
            return false;
        }
        portText = rest.mid(1);
        if (rest.startsWith(u':') && portText.isEmpty()) {
            *error = QStringLiteral("empty port in %1").arg(text);
            return false;
        }
        h = h.mid(1, close - 1);
    } else if (h.count(u':') == 1) {
        portText = h.section(u':', 1);
        h = h.section(u':', 0, 0);
        if (portText.isEmpty()) {
            *error = QStringLiteral("empty port in %1").arg(text);
            return false;
        }
    }   // more than one ':' without brackets: a bare IPv6 address
    if (!portText.isEmpty()) {
        bool ok = false;
        const uint n = portText.toUInt(&ok);
        if (!ok || n == 0 || n > 65535) {
            *error = QStringLiteral("bad port in %1").arg(text);
            return false;
        }
        p = quint16(n);
    }
    if (h.isEmpty() || h.contains(u' ') || h.startsWith(u'-')) {
        *error = QStringLiteral("not a host: %1").arg(text);
        return false;
    }
    *host = h;
    *port = p;
    return true;
}

bool parseStatus(const QByteArray &response, QList<Client> *clients, QString *error)
{
    QJsonParseError jsonError;
    const QJsonDocument doc = QJsonDocument::fromJson(response, &jsonError);
    if (!doc.isObject()) {
        *error = QStringLiteral("not a JSON-RPC message: %1").arg(jsonError.errorString());
        return false;
    }
    const QJsonObject message = doc.object();
    if (message.contains(QLatin1StringView("error"))) {
        const QJsonObject e = message.value(QLatin1StringView("error")).toObject();
        *error = QStringLiteral("the server refused: %1").arg(str(e, "message"));
        return false;
    }
    const QJsonValue server =
        message.value(QLatin1StringView("result")).toObject().value(QLatin1StringView("server"));
    if (!server.isObject()) {
        *error = QStringLiteral("no server status in the answer");
        return false;
    }
    clients->clear();
    for (const QJsonValue &g : server.toObject().value(QLatin1StringView("groups")).toArray()) {
        for (const QJsonValue &cv : g.toObject().value(QLatin1StringView("clients")).toArray()) {
            const QJsonObject c = cv.toObject();
            const QJsonObject host = c.value(QLatin1StringView("host")).toObject();
            const QJsonObject config = c.value(QLatin1StringView("config")).toObject();
            Client client;
            client.id = str(c, "id");
            client.hostname = str(host, "name");
            client.name = str(config, "name");
            if (client.name.isEmpty())
                client.name = client.hostname;
            client.address = plainAddress(str(host, "ip"));
            client.mac = str(host, "mac").toLower();
            client.version = str(c.value(QLatin1StringView("snapclient")).toObject(), "version");
            client.connected = c.value(QLatin1StringView("connected")).toBool();
            client.lastSeen = qint64(c.value(QLatin1StringView("lastSeen"))
                                         .toObject()
                                         .value(QLatin1StringView("sec"))
                                         .toDouble());
            clients->append(client);
        }
    }
    // Units first, then by name.
    std::stable_sort(clients->begin(), clients->end(), [](const Client &a, const Client &b) {
        if (a.isWembley() != b.isWembley())
            return a.isWembley();
        return a.name.compare(b.name, Qt::CaseInsensitive) < 0;
    });
    return true;
}

bool discover(const QString &host, quint16 port, QList<Client> *clients, QString *error, int timeoutMs)
{
    const QDeadlineTimer deadline(timeoutMs);
    QTcpSocket socket;
    socket.connectToHost(host, port);
    if (!socket.waitForConnected(int(deadline.remainingTime()))) {
        *error = QStringLiteral("%1:%2: %3").arg(host).arg(port).arg(socket.errorString());
        return false;
    }
    const QByteArray request = QJsonDocument(QJsonObject{{QStringLiteral("id"), kRequestId},
                                                         {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                                                         {QStringLiteral("method"), QStringLiteral("Server.GetStatus")}})
                                   .toJson(QJsonDocument::Compact) +
                               '\n';
    socket.write(request);
    // Notifications (client connects, volume changes) can come before the answer: skip them.
    QByteArray buffer;
    while (!deadline.hasExpired()) {
        if (socket.bytesAvailable() == 0 && !socket.waitForReadyRead(int(deadline.remainingTime())))
            break;
        buffer += socket.readAll();
        if (buffer.size() > kMaxResponse) {
            *error = QStringLiteral("%1:%2: answer too large").arg(host).arg(port);
            return false;
        }
        qsizetype eol;
        while ((eol = buffer.indexOf('\n')) >= 0) {
            const QByteArray line = buffer.left(eol).trimmed();
            buffer.remove(0, eol + 1);
            const QJsonDocument doc = QJsonDocument::fromJson(line);
            if (!doc.isObject() || doc.object().value(QLatin1StringView("id")).toInt(-1) != kRequestId)
                continue;
            return parseStatus(line, clients, error);
        }
    }
    // A server that closed the connection after its answer without a final newline.
    const QByteArray last = buffer.trimmed();
    if (!last.isEmpty() && QJsonDocument::fromJson(last).object().value(QLatin1StringView("id")).toInt(-1) == kRequestId)
        return parseStatus(last, clients, error);
    *error = socket.state() == QAbstractSocket::ConnectedState
                 ? QStringLiteral("%1:%2: no answer in time (is it a Snapcast control port?)").arg(host).arg(port)
                 : QStringLiteral("%1:%2: %3").arg(host).arg(port).arg(socket.errorString());
    return false;
}

}  // namespace wembley::snapcast
