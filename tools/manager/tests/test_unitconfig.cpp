// SPDX-License-Identifier: GPL-3.0-only
// The settings core against wembley-config's output, and its key table against the unit's
// own (tools/rootfs/wembley-conf.sh), run with the host's sh.
#include "unitconfig.h"

#include <QFile>
#include <QProcess>
#include <QRegularExpression>
#include <QTest>

using namespace wembley;

namespace {

const QString kConfLib = QStringLiteral(WEMBLEY_REPO_DIR "/tools/rootfs/wembley-conf.sh");

// conf_check's status for KEY VALUE, from the unit's library.
int confCheck(const QString &key, const QString &value)
{
    QProcess sh;
    sh.start(QStringLiteral("sh"), {QStringLiteral("-c"), QStringLiteral(". \"$0\"; conf_check \"$1\" \"$2\""),
                                    kConfLib, key, value});
    sh.waitForFinished(10000);
    return sh.exitCode();
}

}  // namespace

class UnitConfigTest : public QObject {
    Q_OBJECT

private slots:
    void parsesShow()
    {
        const UnitConfig c = parseConfigShow(QStringLiteral("ok HOSTNAME=old\n"
                                                            "ok WIFI_SSID=My Net=2\n"
                                                            "secret WIFI_PSK\n"
                                                            "unknown WIFI_PKS\n"
                                                            "malformed 6\n"
                                                            "invalid SNAPCAST_LATENCY=5000\n"
                                                            "ok HOSTNAME=kitchen\n"
                                                            "trial pending\n"));
        QCOMPARE(c.entries.size(), 7);
        QVERIFY(c.trialPending);
        QCOMPARE(c.value(QStringLiteral("HOSTNAME")), QStringLiteral("kitchen"));   // the last, as the boot
        QCOMPARE(c.value(QStringLiteral("WIFI_SSID")), QStringLiteral("My Net=2"));
        QCOMPARE(c.value(QStringLiteral("WIFI_PSK")), QString());
        QVERIFY(c.isSet(QStringLiteral("WIFI_PSK")));
        QVERIFY(!c.isSet(QStringLiteral("SNAPCAST_LATENCY")));
        QVERIFY(!c.isSet(QStringLiteral("WIFI_PKS")));
        QCOMPARE(c.problems(), (QStringList{QStringLiteral("WIFI_PKS: not a setting, ignored at boot"),
                                            QStringLiteral("line 6: no '=', ignored at boot"),
                                            QStringLiteral("SNAPCAST_LATENCY: invalid value '5000', ignored at boot")}));
    }

    void anInvalidSecretHasNoValue()
    {
        const UnitConfig c = parseConfigShow(QStringLiteral("invalid WIFI_PSK\n"));
        QVERIFY(!c.isSet(QStringLiteral("WIFI_PSK")));
        QCOMPARE(c.problems(), QStringList{QStringLiteral("WIFI_PSK: invalid value, ignored at boot")});
        QVERIFY(!parseConfigShow(QString()).trialPending);
    }

    void parsesSet()
    {
        ConfigSetResult r = parseConfigSet(QStringLiteral("changed HOSTNAME\nchanged WIFI_PSK\ntrial 600\n"));
        QCOMPARE(r.changed, (QStringList{QStringLiteral("HOSTNAME"), QStringLiteral("WIFI_PSK")}));
        QCOMPARE(r.trialSeconds, 600);
        QVERIFY(r.problems.isEmpty() && !r.unchanged);
        r = parseConfigSet(QStringLiteral("unchanged\n"));
        QVERIFY(r.unchanged && r.changed.isEmpty());
        r = parseConfigSet(QStringLiteral("invalid WIFI_PSK\nunknown COLOUR\n"));
        QCOMPARE(r.problems, (QStringList{QStringLiteral("invalid WIFI_PSK"), QStringLiteral("unknown COLOUR")}));
    }

    void setInput()
    {
        QByteArray in;
        QString error;
        QVERIFY(configSetInput({{QStringLiteral("HOSTNAME"), QStringLiteral("kitchen")},
                                {QStringLiteral("WIFI_SSID"), QStringLiteral("My Net=2")},
                                {QStringLiteral("NTP_SERVER"), QString()}},
                               &in, &error));
        QCOMPARE(in, QByteArray("HOSTNAME=kitchen\nWIFI_SSID=My Net=2\nNTP_SERVER=\n"));
        QVERIFY(!configSetInput({{QStringLiteral("WIFI_PSK"), QStringLiteral("two\nlines")}}, &in, &error));
        QVERIFY(!error.contains(u"lines"));   // the value isn't repeated
        QVERIFY(!configSetInput({{QStringLiteral("BAD KEY"), QStringLiteral("x")}}, &in, &error));
        QVERIFY(!configSetInput({{QStringLiteral("A=B"), QStringLiteral("x")}}, &in, &error));
    }

    void theKeysAreTheUnits()
    {
        QFile lib(kConfLib);
        QVERIFY(lib.open(QIODevice::ReadOnly));
        const QString text = QString::fromUtf8(lib.readAll());
        const QRegularExpressionMatch m =
            QRegularExpression(QStringLiteral("CONF_KEYS=\"([^\"]*)\"")).match(text);
        QVERIFY(m.hasMatch());
        QStringList unit = m.captured(1).simplified().split(u' ');
        QStringList tool;
        for (const ConfigKey &k : configKeys())
            tool << k.name;
        QCOMPARE(tool, unit);
    }

    void choicesAndNetworkKeysAgreeWithTheUnit()
    {
        for (const ConfigKey &k : configKeys()) {
            QCOMPARE(confCheck(k.name, QString()), 1);   // a known key, a bad value (none takes empty)
            for (const QString &c : k.choices)
                QVERIFY2(confCheck(k.name, c) == 0, qPrintable(k.name + u'=' + c));
            if (k.kind == ConfigKey::Kind::Choice)
                QCOMPARE(confCheck(k.name, QStringLiteral("other")), 1);
            QProcess sh;
            sh.start(QStringLiteral("sh"), {QStringLiteral("-c"), QStringLiteral(". \"$0\"; conf_network \"$1\""),
                                            kConfLib, k.name});
            sh.waitForFinished(10000);
            QVERIFY2((sh.exitCode() == 0) == k.network, qPrintable(k.name));
        }
        QCOMPARE(confCheck(QStringLiteral("COLOUR"), QStringLiteral("blue")), 2);
        QCOMPARE(configKey(QStringLiteral("WIFI_PSK"))->kind, ConfigKey::Kind::Secret);
        QVERIFY(!configKey(QStringLiteral("COLOUR")));
    }
};

QTEST_GUILESS_MAIN(UnitConfigTest)
#include "test_unitconfig.moc"
