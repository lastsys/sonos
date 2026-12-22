// SPDX-License-Identifier: GPL-3.0-only
// Finding units through the Snapcast server: asks it for its clients and offers the units
// among them for the unit list. Contacts only the server; nothing is sent to the units.
#pragma once

#include "snapcast.h"

#include <QDialog>
#include <QFutureWatcher>
#include <QStringList>

class QCheckBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QTreeWidget;

namespace wembley {

class DiscoverDialog : public QDialog {
    Q_OBJECT

public:
    // known: the hosts already in the unit list, as ssh takes them.
    DiscoverDialog(const QStringList &known, QWidget *parent = nullptr);
    ~DiscoverDialog() override;

    // The hosts checked when the dialog was accepted, as "root@address".
    QStringList chosenHosts() const;

private:
    struct Result {
        QList<snapcast::Client> clients;
        QString error;
    };

    void search();
    void showResult();
    void fill();
    void updateAddButton();

    QStringList m_known;
    QList<snapcast::Client> m_clients;
    QLineEdit *m_server = nullptr;
    QPushButton *m_search = nullptr;
    QCheckBox *m_showAll = nullptr;
    QTreeWidget *m_list = nullptr;
    QLabel *m_message = nullptr;
    QPushButton *m_add = nullptr;
    QFutureWatcher<Result> m_watcher;
};

}  // namespace wembley
