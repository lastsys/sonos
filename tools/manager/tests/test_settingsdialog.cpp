// SPDX-License-Identifier: GPL-3.0-only
// The settings form: what it sends for what was edited, and nothing for what wasn't.
// Offscreen, no unit.
#include "settingsdialog.h"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QLineEdit>
#include <QTest>

using namespace wembley;

namespace {

UnitConfig sample()
{
    return parseConfigShow(QStringLiteral("ok HOSTNAME=kitchen\n"
                                          "ok NETWORK=wifi\n"
                                          "ok WIFI_SSID=My Net=2\n"
                                          "secret WIFI_PSK\n"
                                          "invalid SNAPCAST_LATENCY=5000\n"
                                          "unknown WIFI_PKS\n"
                                          "ok SNAPCAST_SERVER=snap.example\n"));
}

QLineEdit *edit(SettingsDialog &d, const QString &text)
{
    for (QLineEdit *e : d.findChildren<QLineEdit *>())
        if (e->text() == text)
            return e;
    return nullptr;
}

QLineEdit *passphrase(SettingsDialog &d)
{
    for (QLineEdit *e : d.findChildren<QLineEdit *>())
        if (e->echoMode() == QLineEdit::Password)
            return e;
    return nullptr;
}

QCheckBox *box(SettingsDialog &d, const QString &text)
{
    for (QCheckBox *c : d.findChildren<QCheckBox *>())
        if (c->text() == text)
            return c;
    return nullptr;
}

}  // namespace

class SettingsDialogTest : public QObject {
    Q_OBJECT

private slots:
    void anUntouchedFormChangesNothing()
    {
        SettingsDialog d(QStringLiteral("root@unit"), sample());
        QCOMPARE(d.changes(), ConfigChanges());
        QVERIFY(passphrase(d)->text().isEmpty());
        SettingsDialog empty(QStringLiteral("root@unit"), UnitConfig());
        QCOMPARE(empty.changes(), ConfigChanges());
    }

    void editsBecomeChanges()
    {
        SettingsDialog d(QStringLiteral("root@unit"), sample());
        edit(d, QStringLiteral("kitchen"))->setText(QStringLiteral("study"));
        edit(d, QStringLiteral("snap.example"))->clear();
        for (QComboBox *c : d.findChildren<QComboBox *>())
            if (c->currentData().toString() == u"wifi")
                c->setCurrentIndex(c->findData(QStringLiteral("wired")));
        passphrase(d)->setText(QStringLiteral("a new passphrase"));
        box(d, QStringLiteral("Remove the settings the boot doesn't know"))->setChecked(true);
        QCOMPARE(d.changes(), (ConfigChanges{{QStringLiteral("HOSTNAME"), QStringLiteral("study")},
                                             {QStringLiteral("NETWORK"), QStringLiteral("wired")},
                                             {QStringLiteral("WIFI_PSK"), QStringLiteral("a new passphrase")},
                                             {QStringLiteral("SNAPCAST_SERVER"), QString()},
                                             {QStringLiteral("WIFI_PKS"), QString()}}));
    }

    void thePassphraseCanBeRemovedOnlyWhenSet()
    {
        SettingsDialog d(QStringLiteral("root@unit"), sample());
        box(d, QStringLiteral("Remove"))->setChecked(true);
        QCOMPARE(d.changes(), (ConfigChanges{{QStringLiteral("WIFI_PSK"), QString()}}));
        SettingsDialog none(QStringLiteral("root@unit"), UnitConfig());
        QVERIFY(!box(none, QStringLiteral("Remove"))->isEnabled());
        QVERIFY(!box(none, QStringLiteral("Remove the settings the boot doesn't know")));
    }
};

int main(int argc, char **argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    SettingsDialogTest t;
    return QTest::qExec(&t, argc, argv);
}

#include "test_settingsdialog.moc"
