// SPDX-License-Identifier: GPL-3.0-only
#include "discoverdialog.h"

#include <QCheckBox>
#include <QDateTime>
#include <QDialogButtonBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSettings>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <QtConcurrent/QtConcurrentRun>

namespace wembley {

namespace {

enum Column { Name, Address, Mac, State, Version, ColumnCount };

const QString kServerKey = QStringLiteral("snapcast/server");

QString hostFor(const snapcast::Client &c)
{
    return QStringLiteral("root@") + c.address;
}

}  // namespace

DiscoverDialog::DiscoverDialog(const QStringList &known, QWidget *parent)
    : QDialog(parent)
    , m_known(known)
{
    setWindowTitle(tr("Find units on the Snapcast server"));

    m_server = new QLineEdit(QSettings().value(kServerKey).toString(), this);
    m_server->setPlaceholderText(tr("host or host:port (control port, default 1705)"));
    m_search = new QPushButton(tr("Search"), this);
    m_search->setDefault(true);
    auto *serverRow = new QHBoxLayout;
    serverRow->addWidget(new QLabel(tr("Snapcast server:"), this));
    serverRow->addWidget(m_server, 1);
    serverRow->addWidget(m_search);

    m_list = new QTreeWidget(this);
    m_list->setColumnCount(ColumnCount);
    m_list->setHeaderLabels({tr("Name"), tr("Address"), tr("MAC"), tr("State"), tr("snapclient")});
    m_list->setRootIsDecorated(false);
    m_list->header()->setSectionResizeMode(QHeaderView::ResizeToContents);
    m_list->headerItem()->setToolTip(Mac, tr("The MAC the client connects from: on Wi-Fi, a unit's factory "
                                             "MAC plus one."));

    m_showAll = new QCheckBox(tr("Show other Snapcast clients too"), this);
    m_message = new QLabel(this);
    m_message->setTextFormat(Qt::PlainText);
    m_message->setWordWrap(true);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel, this);
    m_add = buttons->addButton(tr("Add checked units"), QDialogButtonBox::AcceptRole);
    m_add->setEnabled(false);

    auto *layout = new QVBoxLayout(this);
    layout->addLayout(serverRow);
    layout->addWidget(m_list, 1);
    layout->addWidget(m_showAll);
    layout->addWidget(m_message);
    layout->addWidget(buttons);

    connect(m_search, &QPushButton::clicked, this, &DiscoverDialog::search);
    connect(m_server, &QLineEdit::returnPressed, this, &DiscoverDialog::search);
    connect(m_showAll, &QCheckBox::toggled, this, &DiscoverDialog::fill);
    connect(m_list, &QTreeWidget::itemChanged, this, &DiscoverDialog::updateAddButton);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(&m_watcher, &QFutureWatcher<Result>::finished, this, &DiscoverDialog::showResult);

    resize(760, 420);
    if (!m_server->text().isEmpty())
        search();
}

// A search still running ends by its own timeout; its watcher goes with the dialog.
DiscoverDialog::~DiscoverDialog() = default;

void DiscoverDialog::search()
{
    if (m_watcher.isRunning())
        return;
    QString host, error;
    quint16 port = 0;
    if (!snapcast::parseServer(m_server->text(), &host, &port, &error)) {
        m_message->setText(error);
        return;
    }
    QSettings().setValue(kServerKey, m_server->text().trimmed());
    m_search->setEnabled(false);
    m_message->setText(tr("Asking %1:%2…").arg(host).arg(port));
    m_watcher.setFuture(QtConcurrent::run([host, port] {
        Result r;
        snapcast::discover(host, port, &r.clients, &r.error);
        return r;
    }));
}

void DiscoverDialog::showResult()
{
    m_search->setEnabled(true);
    const Result r = m_watcher.result();
    if (!r.error.isEmpty()) {
        m_message->setText(r.error);
        return;
    }
    m_clients = r.clients;
    fill();
}

void DiscoverDialog::fill()
{
    const QSignalBlocker block(m_list);
    m_list->clear();
    int units = 0;
    for (const snapcast::Client &c : std::as_const(m_clients)) {
        units += c.isWembley();
        if (!c.isWembley() && !m_showAll->isChecked())
            continue;
        const bool known = m_known.contains(hostFor(c));
        QString state = c.connected ? tr("connected")
                                    : tr("last seen %1").arg(QDateTime::fromSecsSinceEpoch(c.lastSeen)
                                                                 .toString(QStringLiteral("yyyy-MM-dd HH:mm")));
        if (known)
            state += tr(", in the list");
        auto *item = new QTreeWidgetItem(m_list, {c.name, c.address, c.mac, state, c.version});
        item->setData(Name, Qt::UserRole, hostFor(c));
        if (c.name != c.hostname)
            item->setToolTip(Name, tr("hostname %1").arg(c.hostname));
        if (c.isWembley()) {
            // Units that are in the list already, or not connected (the address may be stale),
            // start unchecked.
            item->setCheckState(Name, c.connected && !known ? Qt::Checked : Qt::Unchecked);
        } else {
            item->setFlags(item->flags() & ~Qt::ItemIsEnabled);
            item->setToolTip(Name, tr("Not a unit: its MAC isn't one of the units' (00:0e:58)."));
        }
    }
    m_message->setText(m_clients.isEmpty() ? tr("The server has no clients.")
                                           : tr("%n unit(s) among %1 Snapcast client(s).", nullptr, units)
                                                 .arg(m_clients.size()));
    updateAddButton();
}

void DiscoverDialog::updateAddButton()
{
    m_add->setEnabled(!chosenHosts().isEmpty());
}

QStringList DiscoverDialog::chosenHosts() const
{
    QStringList hosts;
    for (int i = 0; i < m_list->topLevelItemCount(); ++i) {
        const QTreeWidgetItem *item = m_list->topLevelItem(i);
        const QString host = item->data(Name, Qt::UserRole).toString();
        if (item->checkState(Name) == Qt::Checked && !hosts.contains(host))
            hosts << host;
    }
    return hosts;
}

}  // namespace wembley
