// SPDX-License-Identifier: GPL-3.0-only
#include "settingsdialog.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QVBoxLayout>

namespace wembley {

SettingsDialog::SettingsDialog(const QString &host, const UnitConfig &config, QWidget *parent)
    : QDialog(parent), m_config(config)
{
    setWindowTitle(tr("Settings of %1").arg(host));
    auto *layout = new QVBoxLayout(this);

    if (config.trialPending) {
        auto *trial = new QLabel(tr("<b>A settings trial is pending.</b> Unless it is kept, the unit goes back to "
                                    "its previous settings 10 minutes after its last boot, and reboots."),
                                 this);
        trial->setWordWrap(true);
        auto *keep = new QPushButton(tr("Keep the new settings"), this);
        connect(keep, &QPushButton::clicked, this, [this] {
            m_confirm = true;
            accept();
        });
        layout->addWidget(trial);
        layout->addWidget(keep, 0, Qt::AlignLeft);
    }

    const QStringList problems = config.problems();
    bool unknown = false;
    for (const ConfigEntry &e : config.entries)
        unknown |= e.state == ConfigEntry::State::Unknown;
    if (!problems.isEmpty()) {
        auto *warn = new QLabel(tr("The file has lines the boot ignores:\n") + problems.join(u'\n'), this);
        warn->setTextFormat(Qt::PlainText);
        warn->setWordWrap(true);
        layout->addWidget(warn);
    }
    if (unknown) {
        m_removeUnknown = new QCheckBox(tr("Remove the settings the boot doesn't know"), this);
        layout->addWidget(m_removeUnknown);
    }

    auto *form = new QFormLayout;
    for (const ConfigKey &k : configKeys()) {
        QWidget *field = nullptr;
        switch (k.kind) {
        case ConfigKey::Kind::Text: {
            auto *edit = new QLineEdit(config.value(k.name), this);
            edit->setPlaceholderText(tr("not set"));
            edit->setClearButtonEnabled(true);
            m_texts.insert(k.name, edit);
            field = edit;
            break;
        }
        case ConfigKey::Kind::Choice: {
            auto *box = new QComboBox(this);
            box->addItem(tr("(default)"), QString());
            for (const QString &c : k.choices)
                box->addItem(c, c);
            box->setCurrentIndex(qMax(0, box->findData(config.value(k.name))));
            m_choices.insert(k.name, box);
            field = box;
            break;
        }
        case ConfigKey::Kind::Secret: {
            auto *row = new QWidget(this);
            auto *rowLayout = new QHBoxLayout(row);
            rowLayout->setContentsMargins(0, 0, 0, 0);
            m_psk = new QLineEdit(row);
            m_psk->setEchoMode(QLineEdit::Password);
            m_psk->setPlaceholderText(config.isSet(k.name) ? tr("set; leave empty to keep it") : tr("not set"));
            m_removePsk = new QCheckBox(tr("Remove"), row);
            m_removePsk->setEnabled(config.isSet(k.name));
            connect(m_removePsk, &QCheckBox::toggled, m_psk, [this](bool on) {
                m_psk->setEnabled(!on);
                if (on)
                    m_psk->clear();
            });
            rowLayout->addWidget(m_psk, 1);
            rowLayout->addWidget(m_removePsk);
            field = row;
            break;
        }
        }
        field->setToolTip(k.help + (k.network ? tr("\nA change starts a trial.") : QString()));
        auto *label = new QLabel(k.label + u':', this);
        label->setToolTip(field->toolTip());
        form->addRow(label, field);
    }
    layout->addLayout(form);

    auto *note = new QLabel(tr("The unit checks every value as its boot does and changes nothing if one is wrong. "
                               "Changes apply at the next boot. A change to the network, Wi-Fi or "
                               "password login starts a trial: "
                               "unless it is kept within 10 minutes of the boot, the unit goes back to its "
                               "previous settings."),
                            this);
    note->setWordWrap(true);
    layout->addWidget(note);
    m_reboot = new QCheckBox(tr("Reboot now to apply, and keep a trial once the unit answers again"), this);
    m_reboot->setChecked(true);
    layout->addWidget(m_reboot);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel, this);
    connect(buttons, &QDialogButtonBox::accepted, this, &SettingsDialog::save);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);
}

ConfigChanges SettingsDialog::changes() const
{
    ConfigChanges c;
    for (const ConfigKey &k : configKeys()) {
        const QString old = m_config.value(k.name);
        switch (k.kind) {
        case ConfigKey::Kind::Text: {
            // A network's name may begin or end with a space.
            const QString typed = m_texts.value(k.name)->text();
            const QString now = k.name == u"WIFI_SSID" ? typed : typed.trimmed();
            if (now != old && !(now.isEmpty() && !m_config.isSet(k.name)))
                c.append({k.name, now});
            break;
        }
        case ConfigKey::Kind::Choice: {
            const QString now = m_choices.value(k.name)->currentData().toString();
            if (now != old)
                c.append({k.name, now});
            break;
        }
        case ConfigKey::Kind::Secret:
            if (m_removePsk->isChecked())
                c.append({k.name, QString()});
            else if (!m_psk->text().isEmpty())
                c.append({k.name, m_psk->text()});
            break;
        }
    }
    if (m_removeUnknown && m_removeUnknown->isChecked()) {
        QStringList done;
        for (const ConfigEntry &e : m_config.entries)
            if (e.state == ConfigEntry::State::Unknown && !done.contains(e.key)) {
                c.append({e.key, QString()});
                done << e.key;
            }
    }
    return c;
}

bool SettingsDialog::rebootAfter() const
{
    return m_reboot->isChecked();
}

void SettingsDialog::save()
{
    if (changes().isEmpty()) {
        QMessageBox::information(this, windowTitle(), tr("Nothing changed."));
        return;
    }
    accept();
}

}  // namespace wembley
