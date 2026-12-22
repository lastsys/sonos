// SPDX-License-Identifier: GPL-3.0-only
// The ssh options per host-key mode, and the address the flasher's writer connects to.
#include "flasher.h"
#include "ssh.h"

#include <QTest>

using namespace wembley;

class SshTest : public QObject {
    Q_OBJECT

private slots:
    void aUnitFromFlashHasItsKeyChecked()
    {
        const QStringList a = Ssh(QStringLiteral("root@169.254.1.1")).arguments(QStringLiteral("true"));
        QVERIFY(a.contains(QStringLiteral("StrictHostKeyChecking=accept-new")));
        QVERIFY(!a.contains(QStringLiteral("StrictHostKeyChecking=no")));
        QVERIFY(!a.contains(QStringLiteral("UserKnownHostsFile=/dev/null")));
        QCOMPARE(a.mid(a.size() - 2), (QStringList{QStringLiteral("root@169.254.1.1"), QStringLiteral("true")}));
    }

    void aRamBootedUnitIsNotChecked()
    {
        const QStringList a =
            Ssh(QStringLiteral("root@169.254.1.1"), Ssh::HostKeys::Ephemeral).arguments(QStringLiteral("true"));
        QVERIFY(a.contains(QStringLiteral("StrictHostKeyChecking=no")));
        QVERIFY(a.contains(QStringLiteral("UserKnownHostsFile=/dev/null")));
    }

    void theWriterGoesWhereTheSessionWent()
    {
        QCOMPARE(unitAddress(QStringLiteral("169.254.2.2 51818 169.254.1.1 22")), QStringLiteral("169.254.1.1"));
        QCOMPARE(unitAddress(QStringLiteral("192.168.1.10 40000 192.168.1.52 22\n")),
                 QStringLiteral("192.168.1.52"));
        QCOMPARE(unitAddress(QStringLiteral("fe80::1 1 fe80::2 22")), QStringLiteral("fe80::2"));
        QCOMPARE(unitAddress(QString()), QString());
        QCOMPARE(unitAddress(QStringLiteral("Linux version 6.18.68")), QString());
        QCOMPARE(unitAddress(QStringLiteral("a b unit2 22")), QString());   // never a name to resolve
    }
};

QTEST_GUILESS_MAIN(SshTest)
#include "test_ssh.moc"
