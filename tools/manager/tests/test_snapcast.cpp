// SPDX-License-Identifier: GPL-3.0-only
// Finding units through the Snapcast server: the answer's parsing, and the exchange against a
// fake control port in this process. Says nothing about a real snapserver beyond the answer's
// shape, which follows snapcast 0.35's doc/json_rpc_api/control.md.
#include "snapcast.h"

#include <QElapsedTimer>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTest>

#include <functional>
#include <future>
#include <thread>

using namespace wembley;

namespace {

// Two groups: a unit on Wi-Fi (factory MAC + 1), named on the server; the same unit's older
// entry from when it played over the wire (factory MAC, not connected), as a real server kept
// it; and a PC. Addresses as a dual-stack server reports them.
const QByteArray kStatus = R"({"id":1,"jsonrpc":"2.0","result":{"server":{"groups":[
{"clients":[
 {"config":{"instance":1,"latency":0,"name":"","volume":{"muted":false,"percent":30}},"connected":true,
  "host":{"arch":"x86_64","ip":"::ffff:192.168.1.40","mac":"02:00:00:AA:BB:CC","name":"desktop","os":"Fedora"},
  "id":"02:00:00:aa:bb:cc","lastSeen":{"sec":1797670000,"usec":1},"snapclient":{"name":"Snapclient","protocolVersion":2,"version":"0.34.0"}},
 {"config":{"instance":1,"latency":0,"name":"Kitchen","volume":{"muted":false,"percent":30}},"connected":true,
  "host":{"arch":"ppc","ip":"::ffff:192.168.1.52","mac":"00:0e:58:12:34:57","name":"wembley-den","os":"Buildroot"},
  "id":"00:0e:58:12:34:57","lastSeen":{"sec":1797670001,"usec":2},"snapclient":{"name":"Snapclient","protocolVersion":2,"version":"0.35.0"}}
],"id":"g1","muted":false,"name":"","stream_id":"default"},
{"clients":[
 {"config":{"instance":1,"latency":25,"name":"","volume":{"muted":false,"percent":30}},"connected":false,
  "host":{"arch":"ppc","ip":"192.168.1.53","mac":"00:0e:58:12:34:56","name":"wembley-den","os":"Buildroot"},
  "id":"00:0e:58:12:34:56","lastSeen":{"sec":1797600000,"usec":0},"snapclient":{"name":"Snapclient","protocolVersion":2,"version":"0.35.0"}}
],"id":"g2","muted":false,"name":"","stream_id":"default"}],
"server":{"host":{"arch":"x86_64","ip":"","mac":"","name":"server","os":"Fedora"},
"snapserver":{"controlProtocolVersion":1,"name":"Snapserver","protocolVersion":1,"version":"0.35.0"}},"streams":[]}}})";

QByteArray oneLine(QByteArray json)
{
    return json.replace('\n', "");
}

// A control port that answers one connection: reads the request line, gives it to answer,
// and sends what that returns.
class FakeServer {
public:
    explicit FakeServer(std::function<QByteArray(const QByteArray &)> answer)
    {
        std::promise<quint16> ready;
        auto port = ready.get_future();
        m_thread = std::thread([this, answer, ready = std::move(ready)]() mutable {
            QTcpServer server;
            server.listen(QHostAddress::LocalHost);
            ready.set_value(server.serverPort());
            if (!server.waitForNewConnection(10000))
                return;
            QTcpSocket *s = server.nextPendingConnection();
            QByteArray line;
            while (!line.contains('\n') && s->waitForReadyRead(5000))
                line += s->readAll();
            m_request = line;
            const QByteArray reply = answer(line);
            if (reply.isNull()) {   // say nothing until the client gives up
                s->waitForDisconnected(10000);
                return;
            }
            s->write(reply);
            s->waitForBytesWritten(5000);
            s->disconnectFromHost();
            if (s->state() != QAbstractSocket::UnconnectedState)
                s->waitForDisconnected(5000);
        });
        m_port = port.get();
    }
    ~FakeServer() { finish(); }
    quint16 port() const { return m_port; }
    // What the client sent, once the exchange is over.
    QByteArray request()
    {
        finish();
        return m_request;
    }

private:
    void finish()
    {
        if (m_thread.joinable())
            m_thread.join();
    }


    std::thread m_thread;
    quint16 m_port = 0;
    QByteArray m_request;
};

}  // namespace

class TestSnapcast : public QObject {
    Q_OBJECT

private slots:
    void parsesClientsUnitsFirst()
    {
        QList<snapcast::Client> clients;
        QString error;
        QVERIFY2(snapcast::parseStatus(kStatus, &clients, &error), qPrintable(error));
        QCOMPARE(clients.size(), 3);
        // Units first, by name; the PC last.
        QCOMPARE(clients[0].name, QStringLiteral("Kitchen"));
        QCOMPARE(clients[0].hostname, QStringLiteral("wembley-den"));
        QCOMPARE(clients[0].address, QStringLiteral("192.168.1.52"));   // ::ffff: dropped
        QCOMPARE(clients[0].mac, QStringLiteral("00:0e:58:12:34:57"));
        QCOMPARE(clients[0].version, QStringLiteral("0.35.0"));
        QCOMPARE(clients[0].lastSeen, 1797670001);
        QVERIFY(clients[0].connected);
        QCOMPARE(clients[1].name, QStringLiteral("wembley-den"));   // no server name: the hostname
        QCOMPARE(clients[1].connected, false);
        QCOMPARE(clients[1].address, QStringLiteral("192.168.1.53"));
        QVERIFY(clients[0].isWembley() && clients[1].isWembley());
        QCOMPARE(clients[2].mac, QStringLiteral("02:00:00:aa:bb:cc"));   // lower case
        QVERIFY(!clients[2].isWembley());
    }

    void refusesWhatIsNotAStatus()
    {
        QList<snapcast::Client> clients;
        QString error;
        QVERIFY(!snapcast::parseStatus("HTTP/1.1 400 Bad Request", &clients, &error));
        QVERIFY(!snapcast::parseStatus(R"({"id":1,"jsonrpc":"2.0","result":{"major":2}})", &clients, &error));
        QVERIFY(!snapcast::parseStatus(
            R"({"id":1,"jsonrpc":"2.0","error":{"code":-32601,"message":"Method not found"}})", &clients, &error));
        QVERIFY(error.contains(u"Method not found"));
    }

    void serverText()
    {
        QString host, error;
        quint16 port = 0;
        QVERIFY(snapcast::parseServer(QStringLiteral("snap.lan"), &host, &port, &error));
        QCOMPARE(host, QStringLiteral("snap.lan"));
        QCOMPARE(port, quint16(1705));
        QVERIFY(snapcast::parseServer(QStringLiteral(" 192.168.1.10:1800 "), &host, &port, &error));
        QCOMPARE(host, QStringLiteral("192.168.1.10"));
        QCOMPARE(port, quint16(1800));
        QVERIFY(snapcast::parseServer(QStringLiteral("[fd00::1]:1705"), &host, &port, &error));
        QCOMPARE(host, QStringLiteral("fd00::1"));
        QVERIFY(snapcast::parseServer(QStringLiteral("fd00::1"), &host, &port, &error));
        QCOMPARE(host, QStringLiteral("fd00::1"));
        QCOMPARE(port, quint16(1705));
        for (const char *bad : {"", "a:", "a:0", "a:65536", "a:x", "[fd00::1", "[fd00::1]x", "-a", "a b"})
            QVERIFY2(!snapcast::parseServer(QString::fromLatin1(bad), &host, &port, &error), bad);
    }

    void asksForTheStatusAndSkipsNotifications()
    {
        FakeServer server([](const QByteArray &) {
            return QByteArray(R"({"jsonrpc":"2.0","method":"Client.OnVolumeChanged","params":{"id":"x"}})"
                              "\r\n") +
                   oneLine(kStatus) + "\r\n";
        });
        QList<snapcast::Client> clients;
        QString error;
        QVERIFY2(snapcast::discover(QStringLiteral("127.0.0.1"), server.port(), &clients, &error), qPrintable(error));
        QCOMPARE(clients.size(), 3);
        const QJsonObject request = QJsonDocument::fromJson(server.request()).object();
        QCOMPARE(request.value(QStringLiteral("method")).toString(), QStringLiteral("Server.GetStatus"));
        QCOMPARE(request.value(QStringLiteral("jsonrpc")).toString(), QStringLiteral("2.0"));
        QVERIFY(server.request().endsWith('\n'));
    }

    void anAnswerWithoutAFinalNewline()
    {
        FakeServer server([](const QByteArray &) { return oneLine(kStatus); });
        QList<snapcast::Client> clients;
        QString error;
        QVERIFY2(snapcast::discover(QStringLiteral("127.0.0.1"), server.port(), &clients, &error), qPrintable(error));
        QCOMPARE(clients.size(), 3);
    }

    void aSilentServerTimesOut()
    {
        FakeServer server([](const QByteArray &) { return QByteArray(); });
        QList<snapcast::Client> clients;
        QString error;
        QElapsedTimer timer;
        timer.start();
        QVERIFY(!snapcast::discover(QStringLiteral("127.0.0.1"), server.port(), &clients, &error, 500));
        QVERIFY(timer.elapsed() < 3000);
        QVERIFY2(error.contains(u"no answer"), qPrintable(error));
    }

    void nothingListening()
    {
        quint16 port;
        {
            QTcpServer probe;   // a port that was free a moment ago
            probe.listen(QHostAddress::LocalHost);
            port = probe.serverPort();
        }
        QList<snapcast::Client> clients;
        QString error;
        QVERIFY(!snapcast::discover(QStringLiteral("127.0.0.1"), port, &clients, &error, 2000));
        QVERIFY(!error.isEmpty());
    }
};

QTEST_GUILESS_MAIN(TestSnapcast)
#include "test_snapcast.moc"
