// SPDX-License-Identifier: GPL-3.0-only
// A form for a unit's settings, filled from what wembley-config show reported. It only collects
// the changes; the window sends them (unitconfig.h), and the unit checks every value. The
// Wi-Fi passphrase is never shown: its field stays empty, and empty means "keep it".
#pragma once

#include "unitconfig.h"

#include <QDialog>
#include <QHash>

class QCheckBox;
class QComboBox;
class QLineEdit;

namespace wembley {

class SettingsDialog : public QDialog {
    Q_OBJECT

public:
    SettingsDialog(const QString &host, const UnitConfig &config, QWidget *parent = nullptr);

    // What the form changes, as wembley-config set takes it: an empty value removes the key.
    ConfigChanges changes() const;
    bool rebootAfter() const;
    // The dialog was closed with "Keep the new settings" for a pending trial.
    bool confirmRequested() const { return m_confirm; }

private:
    void save();

    UnitConfig m_config;
    QHash<QString, QLineEdit *> m_texts;
    QHash<QString, QComboBox *> m_choices;
    QLineEdit *m_psk = nullptr;
    QCheckBox *m_removePsk = nullptr;
    QCheckBox *m_removeUnknown = nullptr;
    QCheckBox *m_reboot = nullptr;
    bool m_confirm = false;
};

}  // namespace wembley
