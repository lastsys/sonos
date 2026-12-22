// SPDX-License-Identifier: GPL-3.0-only
// Finding units through the Snapcast server: every unit that plays connects to it as a client,
// so the server's client list holds each unit's address and MAC. Read-only: one
// Server.GetStatus call on the server's JSON-RPC control port (TCP, newline-delimited JSON).
// Blocking: run it off the GUI thread.
#pragma once

#include <QByteArray>
#include <QList>
#include <QString>

namespace wembley::snapcast {

constexpr quint16 kControlPort = 1705;

struct Client {
    QString id;          // the server's client id (the MAC, with "#N" for extra instances)
    QString name;        // the name set on the server, else the client's hostname
    QString hostname;    // the client's own hostname
    QString address;     // the IP address the server sees it at
    QString mac;         // lower case, colon separated
    QString version;     // snapclient version
    bool connected = false;
    qint64 lastSeen = 0; // seconds since the epoch
    // The MAC is in the OUI the units' factory MACs come from (00:0e:58). Stock units don't run
    // snapclient, so a client with it runs this firmware.
    bool isWembley() const;
};

// "host" or "host:port" ("[v6]:port" for IPv6), default port 1705. False with *error if malformed.
bool parseServer(const QString &text, QString *host, quint16 *port, QString *error);

// The clients in a Server.GetStatus response (the whole JSON-RPC message). False with *error
// if it isn't one.
bool parseStatus(const QByteArray &response, QList<Client> *clients, QString *error);

// Asks the server. False with *error if it can't be reached or doesn't answer in time.
bool discover(const QString &host, quint16 port, QList<Client> *clients, QString *error, int timeoutMs = 5000);

}  // namespace wembley::snapcast
