// SPDX-License-Identifier: GPL-3.0-only
#include "unitstatus.h"

#include <QTest>

using namespace wembley;

class UnitStatusTest : public QObject {
    Q_OBJECT

private slots:
    void parsesHeartbeat()
    {
        const UnitStatus s = parseStatus(QStringLiteral(
            "host=wembley-123456 up=2674 release=rel1 kernel=#1 mac=02:0e:58:00:00:00 volume=-24.00dB\n"));
        QCOMPARE(s.fields.size(), 6);
        QCOMPARE(s.fields.first().first, QStringLiteral("host"));
        QCOMPARE(s.value(QStringLiteral("kernel")), QStringLiteral("#1"));
        QCOMPARE(s.value(QStringLiteral("volume")), QStringLiteral("-24.00dB"));
        QVERIFY(s.isWembley());
    }

    void otherOutputIsNotWembley()
    {
        QVERIFY(!parseStatus(QStringLiteral("host=sonos up=5")).isWembley());
        QVERIFY(!parseStatus(QStringLiteral("sh: wembley-heartbeat: not found")).isWembley());
        QVERIFY(!parseStatus(QString()).isWembley());
        QCOMPARE(parseStatus(QStringLiteral("=x a= b=c")).fields.size(), 2);
    }
};

QTEST_GUILESS_MAIN(UnitStatusTest)
#include "test_unitstatus.moc"
