// SPDX-License-Identifier: GPL-3.0-only
#include "mainwindow.h"
#include "settingsdialog.h"

#include "discoverdialog.h"
#include "flasher.h"
#include "flashplan.h"
#include "norpatch.h"
#include "safeimage.h"
#include "upd.h"

#include <QCheckBox>
#include <QCloseEvent>
#include <QCryptographicHash>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPointer>
#include <QProgressBar>
#include <QPushButton>
#include <QSettings>
#include <QSplitter>
#include <QTabWidget>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <QtConcurrent/QtConcurrentRun>

namespace wembley {

namespace {

constexpr char kBenchHost[] = "root@169.254.1.1";

QByteArray readFile(const QString &path, QString *error)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        *error = path + QStringLiteral(": ") + file.errorString();
        return {};
    }
    return file.readAll();
}

QString writeFile(const QString &path, const QByteArray &data)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate) || file.write(data) != data.size())
        return path + QStringLiteral(": ") + file.errorString();
    return {};
}

std::string_view view(const QByteArray &data)
{
    return std::string_view(data.constData(), std::size_t(data.size()));
}

QString sha256(const QByteArray &data)
{
    return QString::fromLatin1(QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex());
}

// A line edit with a Browse button.
QWidget *fileRow(QLineEdit *edit, QWidget *parent, bool save, const QString &filter = {})
{
    auto *row = new QWidget(parent);
    auto *layout = new QHBoxLayout(row);
    layout->setContentsMargins(0, 0, 0, 0);
    auto *browse = new QPushButton(QObject::tr("Browse…"), row);
    layout->addWidget(edit, 1);
    layout->addWidget(browse);
    QObject::connect(browse, &QPushButton::clicked, row, [edit, row, save, filter] {
        const QString dir = edit->text().isEmpty() ? QStringLiteral(WEMBLEY_REPO_DIR "/out")
                                                   : QFileInfo(edit->text()).absolutePath();
        const QString path = save ? QFileDialog::getSaveFileName(row, QString(), dir, filter)
                                  : QFileDialog::getOpenFileName(row, QString(), dir, filter);
        if (!path.isEmpty())
            edit->setText(path);
    });
    return row;
}

QByteArray agentBinary()
{
    QFile file(QStringLiteral(":/flash-agent"));
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

}  // namespace

MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent)
{
    setWindowTitle(tr("Wembley maintenance"));

    auto *tabs = new QTabWidget(this);
    tabs->addTab(buildUnitsTab(), tr("Units"));
    tabs->addTab(buildFirmwareTab(), tr("Firmware"));
    tabs->addTab(buildToolsTab(), tr("Install tools"));

    m_log = new QPlainTextEdit(this);
    m_log->setReadOnly(true);
    m_log->setMaximumBlockCount(5000);
    m_log->setFont(QFont(QStringLiteral("monospace")));
    m_progress = new QProgressBar(this);
    m_progress->setVisible(false);

    auto *bottom = new QWidget(this);
    auto *bottomLayout = new QVBoxLayout(bottom);
    bottomLayout->setContentsMargins(0, 0, 0, 0);
    bottomLayout->addWidget(m_progress);
    bottomLayout->addWidget(m_log);

    auto *split = new QSplitter(Qt::Vertical, this);
    split->addWidget(tabs);
    split->addWidget(bottom);
    split->setStretchFactor(0, 3);
    split->setStretchFactor(1, 1);
    setCentralWidget(split);

    connect(&m_watcher, &QFutureWatcher<QString>::finished, this, [this] { setBusy(false); });

    loadUnits();
    const QSettings settings;
    restoreGeometry(settings.value(QStringLiteral("window/geometry")).toByteArray());
    resize(size().expandedTo(QSize(900, 700)));
}

MainWindow::~MainWindow()
{
    m_watcher.waitForFinished();
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    if (m_busy) {
        // A flash must not be cut off half way; the task has no safe point to stop at.
        QMessageBox::warning(this, windowTitle(), tr("Wait for the running task to finish."));
        event->ignore();
        return;
    }
    QSettings settings;
    settings.setValue(QStringLiteral("window/geometry"), saveGeometry());
    saveUnits();
    event->accept();
}

// --- Units -------------------------------------------------------------------------------

QWidget *MainWindow::buildUnitsTab()
{
    auto *page = new QWidget(this);
    auto *layout = new QHBoxLayout(page);

    auto *left = new QVBoxLayout;
    m_units = new QListWidget(page);
    auto *add = new QPushButton(tr("Add…"), page);
    auto *remove = new QPushButton(tr("Remove"), page);
    auto *discover = new QPushButton(tr("Find…"), page);
    discover->setToolTip(tr("Find units through the Snapcast server they play from."));
    auto *buttons = new QHBoxLayout;
    buttons->addWidget(add);
    buttons->addWidget(discover);
    buttons->addWidget(remove);
    left->addWidget(new QLabel(tr("Units (user@host, as ssh takes it):"), page));
    left->addWidget(m_units, 1);
    left->addLayout(buttons);

    auto *right = new QVBoxLayout;
    m_unitTitle = new QLabel(page);
    m_unitTitle->setTextFormat(Qt::PlainText);
    QFont bold = m_unitTitle->font();
    bold.setBold(true);
    m_unitTitle->setFont(bold);
    m_ephemeral = new QCheckBox(tr("RAM-booted: don't check or save its host key"), page);
    m_ephemeral->setToolTip(tr("A RAM-booted unit makes a new SSH host key at every boot. Leave this off "
                               "for units running from flash, so a changed key is noticed."));
    m_status = new QTreeWidget(page);
    m_status->setColumnCount(2);
    m_status->setHeaderLabels({tr("Status"), tr("Value")});
    m_status->setRootIsDecorated(false);
    m_status->header()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    m_refresh = new QPushButton(tr("Read status"), page);
    m_refresh->setToolTip(tr("Reads the hostname and wembley-heartbeat --once over SSH. Read-only."));
    right->addWidget(m_unitTitle);
    right->addWidget(m_ephemeral);
    right->addWidget(m_status, 1);
    m_settings = new QPushButton(tr("Settings…"), page);
    m_settings->setToolTip(tr("Read and change the unit's settings (wembley-config)."));
    auto *unitButtons = new QHBoxLayout;
    unitButtons->addWidget(m_refresh);
    unitButtons->addWidget(m_settings);
    unitButtons->addStretch(1);
    right->addLayout(unitButtons);

    layout->addLayout(left, 1);
    layout->addLayout(right, 2);

    connect(add, &QPushButton::clicked, this, &MainWindow::addUnit);
    connect(remove, &QPushButton::clicked, this, &MainWindow::removeUnit);
    connect(discover, &QPushButton::clicked, this, &MainWindow::discoverUnits);
    connect(m_units, &QListWidget::currentRowChanged, this, &MainWindow::unitChanged);
    connect(m_ephemeral, &QCheckBox::toggled, this, [this](bool on) {
        if (!currentHost().isEmpty())
            m_ephemeralHosts[currentHost()] = on;
    });
    connect(m_refresh, &QPushButton::clicked, this, &MainWindow::refreshStatus);
    connect(m_settings, &QPushButton::clicked, this, &MainWindow::editSettings);
    m_actions << add << discover << remove << m_refresh << m_settings << m_ephemeral;
    return page;
}

void MainWindow::loadUnits()
{
    QSettings settings;
    const int n = settings.beginReadArray(QStringLiteral("units"));
    for (int i = 0; i < n; ++i) {
        settings.setArrayIndex(i);
        const QString host = settings.value(QStringLiteral("host")).toString();
        if (host.isEmpty())
            continue;
        m_units->addItem(host);
        m_ephemeralHosts[host] = settings.value(QStringLiteral("ephemeral")).toBool();
    }
    settings.endArray();
    if (m_units->count() == 0) {
        m_units->addItem(QString::fromLatin1(kBenchHost));
        m_ephemeralHosts[QString::fromLatin1(kBenchHost)] = false;
    }
    m_units->setCurrentRow(0);
}

void MainWindow::saveUnits()
{
    QSettings settings;
    settings.beginWriteArray(QStringLiteral("units"), m_units->count());
    for (int i = 0; i < m_units->count(); ++i) {
        settings.setArrayIndex(i);
        const QString host = m_units->item(i)->text();
        settings.setValue(QStringLiteral("host"), host);
        settings.setValue(QStringLiteral("ephemeral"), m_ephemeralHosts.value(host));
    }
    settings.endArray();
}

void MainWindow::addUnit()
{
    bool ok = false;
    const QString host = QInputDialog::getText(this, tr("Add unit"),
                                               tr("Unit as ssh takes it (for example root@wembley-123456.lan):"),
                                               QLineEdit::Normal, QStringLiteral("root@"), &ok)
                             .trimmed();
    if (!ok || host.isEmpty() || host.endsWith(u'@'))
        return;
    if (host.contains(u' ') || host.startsWith(u'-')) {
        QMessageBox::warning(this, tr("Add unit"), tr("That is not a host ssh can take."));
        return;
    }
    if (m_units->findItems(host, Qt::MatchExactly).isEmpty())
        m_units->addItem(host);
    m_units->setCurrentRow(m_units->count() - 1);
    saveUnits();
}

void MainWindow::discoverUnits()
{
    QStringList known;
    for (int i = 0; i < m_units->count(); ++i)
        known << m_units->item(i)->text();
    DiscoverDialog dialog(known, this);
    if (dialog.exec() != QDialog::Accepted)
        return;
    int added = 0;
    for (const QString &host : dialog.chosenHosts()) {
        if (!m_units->findItems(host, Qt::MatchExactly).isEmpty())
            continue;
        m_units->addItem(host);
        m_ephemeralHosts[host] = false;   // found playing, so running from flash
        ++added;
    }
    if (added == 0)
        return;
    appendLog(tr("Added %n unit(s) found on the Snapcast server.", nullptr, added));
    m_units->setCurrentRow(m_units->count() - 1);
    saveUnits();
}

void MainWindow::removeUnit()
{
    const int row = m_units->currentRow();
    if (row < 0)
        return;
    const QString host = m_units->item(row)->text();
    m_statuses.remove(host);
    m_ephemeralHosts.remove(host);
    delete m_units->takeItem(row);
    saveUnits();
}

QString MainWindow::currentHost() const
{
    const auto *item = m_units->currentItem();
    return item ? item->text() : QString();
}

Ssh MainWindow::currentSsh() const
{
    return Ssh(currentHost(), m_ephemeralHosts.value(currentHost()) ? Ssh::HostKeys::Ephemeral
                                                                      : Ssh::HostKeys::AcceptNew);
}

void MainWindow::unitChanged()
{
    const QString host = currentHost();
    m_unitTitle->setText(host.isEmpty() ? tr("No unit selected") : host);
    {
        const QSignalBlocker block(m_ephemeral);
        m_ephemeral->setChecked(m_ephemeralHosts.value(host));
    }
    showStatus(host);
    updateFlashButton();
}

void MainWindow::showStatus(const QString &host)
{
    m_status->clear();
    const auto it = m_statuses.constFind(host);
    if (it == m_statuses.constEnd()) {
        new QTreeWidgetItem(m_status, {tr("(not read yet)"), QString()});
        return;
    }
    for (const auto &f : it->fields)
        new QTreeWidgetItem(m_status, {statusLabel(f.first), f.second});
}

void MainWindow::refreshStatus()
{
    const QString host = currentHost();
    if (host.isEmpty())
        return;
    const Ssh ssh = currentSsh();
    auto result = std::make_shared<UnitStatus>();
    run(tr("Reading the status of %1").arg(host),
        [ssh, result](const Reporter &) {
            QString error;
            return readStatus(ssh, result.get(), &error) ? QString() : error;
        },
        [this, host, result](bool ok) {
            if (!ok)
                return;
            m_statuses[host] = *result;
            appendLog(tr("%1: %2, kernel %3, MAC %4")
                          .arg(host, result->value(QStringLiteral("release")),
                               result->value(QStringLiteral("kernel")), result->value(QStringLiteral("mac"))));
            if (currentHost() == host)
                showStatus(host);
            updateFlashButton();
        });
}

// --- Settings ----------------------------------------------------------------------------

void MainWindow::editSettings()
{
    const QString host = currentHost();
    if (host.isEmpty())
        return;
    const Ssh ssh = currentSsh();
    auto config = std::make_shared<UnitConfig>();
    run(tr("Reading the settings of %1").arg(host),
        [ssh, config](const Reporter &) {
            QString error;
            return readConfig(ssh, config.get(), &error) ? QString() : error;
        },
        [this, host, config](bool ok) {
            if (!ok)
                return;
            // After the task's own log line, once the worker is done.
            QMetaObject::invokeMethod(this, [this, host, config] {
                if (currentHost() != host)
                    return;
                SettingsDialog dialog(host, *config, this);
                if (dialog.exec() != QDialog::Accepted)
                    return;
                if (dialog.confirmRequested())
                    confirmSettings();
                else
                    applySettings(dialog.changes(), dialog.rebootAfter());
            }, Qt::QueuedConnection);
        });
}

void MainWindow::applySettings(const ConfigChanges &changes, bool reboot)
{
    const QString host = currentHost();
    const Ssh ssh = currentSsh();
    run(tr("Changing the settings of %1").arg(host), [ssh, changes, reboot](const Reporter &r) {
        ConfigSetResult result;
        QString error;
        if (!writeConfig(ssh, changes, false, true, &result, &error))
            return error;
        if (!result.problems.isEmpty())
            return tr("the unit refused, and changed nothing: %1").arg(result.problems.join(QStringLiteral("; ")));
        if (result.unchanged) {
            r.log(tr("   unchanged: the unit already has these settings"));
            return QString();
        }
        r.log(tr("   changed: %1").arg(result.changed.join(QStringLiteral(", "))));
        if (result.trialSeconds > 0)
            r.log(tr("   a trial: unless kept within %1 minutes of the next boot, the unit goes back to its "
                     "previous settings")
                      .arg(result.trialSeconds / 60));
        if (!reboot) {
            r.log(tr("   they apply at the next boot"));
            return QString();
        }
        QString bootId;
        if (!rebootUnit(ssh, &bootId, &error))
            return error;
        r.log(tr("   rebooting; waiting for %1 to answer (up to 5 minutes)").arg(ssh.address()));
        if (!waitForUnit(ssh, bootId, 300000))
            return result.trialSeconds > 0
                       ? tr("%1 did not answer. Find it and keep the settings (Settings…), or it goes back to "
                            "its previous ones by itself.")
                             .arg(ssh.address())
                       : tr("%1 did not answer within 5 minutes").arg(ssh.address());
        r.log(tr("   the unit is back"));
        if (result.trialSeconds > 0) {
            bool confirmed = false;
            if (!confirmConfig(ssh, &confirmed, &error))
                return error;
            r.log(confirmed ? tr("   kept: the trial is over") : tr("   no trial was pending"));
        }
        return QString();
    });
}

void MainWindow::confirmSettings()
{
    const QString host = currentHost();
    const Ssh ssh = currentSsh();
    run(tr("Keeping the settings of %1").arg(host), [ssh](const Reporter &r) {
        bool confirmed = false;
        QString error;
        if (!confirmConfig(ssh, &confirmed, &error))
            return error;
        r.log(confirmed ? tr("   kept: the trial is over") : tr("   no trial was pending"));
        return QString();
    });
}

// --- Firmware ----------------------------------------------------------------------------

QWidget *MainWindow::buildFirmwareTab()
{
    auto *page = new QWidget(this);
    auto *layout = new QVBoxLayout(page);

    m_firmwareTarget = new QLabel(page);
    m_firmwareTarget->setTextFormat(Qt::PlainText);
    layout->addWidget(m_firmwareTarget);

    auto *form = new QFormLayout;
    m_kernel = new QLineEdit(QStringLiteral(WEMBLEY_REPO_DIR "/out/cuimage-test.bin"), page);
    m_rootfs = new QLineEdit(QStringLiteral(WEMBLEY_REPO_DIR "/out/rootfs/rootfs.squashfs"), page);
    form->addRow(tr("Kernel image:"), fileRow(m_kernel, page, false));
    form->addRow(tr("Root filesystem:"), fileRow(m_rootfs, page, false));
    layout->addLayout(form);

    auto *explain = new QLabel(
        tr("Compare reads the unit's kernel and root filesystem slots and lists the 16 KiB blocks that "
           "differ from these images. It writes nothing.\n"
           "Flash writes only those blocks, root filesystem first, and checks each one. It is enabled "
           "after a compare of these same images on this unit, and asks you to confirm."),
        page);
    explain->setWordWrap(true);
    layout->addWidget(explain);

    auto *buttons = new QHBoxLayout;
    m_compare = new QPushButton(tr("Compare"), page);
    m_flash = new QPushButton(tr("Flash…"), page);
    m_reboot = new QCheckBox(tr("Reboot after flashing"), page);
    m_reboot->setChecked(true);
    buttons->addWidget(m_compare);
    buttons->addWidget(m_flash);
    buttons->addWidget(m_reboot);
    buttons->addStretch(1);
    layout->addLayout(buttons);
    layout->addStretch(1);

    connect(m_compare, &QPushButton::clicked, this, &MainWindow::compareFirmware);
    connect(m_flash, &QPushButton::clicked, this, &MainWindow::flashFirmware);
    connect(m_kernel, &QLineEdit::textChanged, this, &MainWindow::updateFlashButton);
    connect(m_rootfs, &QLineEdit::textChanged, this, &MainWindow::updateFlashButton);
    m_actions << m_compare << m_kernel << m_rootfs << m_reboot;
    return page;
}

QByteArray MainWindow::imagesDigest() const
{
    QCryptographicHash hash(QCryptographicHash::Sha256);
    for (const QString &path : {m_kernel->text(), m_rootfs->text()}) {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly))
            return {};
        hash.addData(&file);
        hash.addData(QByteArrayView("\0", 1));
    }
    return hash.result();
}

void MainWindow::updateFlashButton()
{
    const QString host = currentHost();
    const UnitStatus status = m_statuses.value(host);
    m_firmwareTarget->setText(
        host.isEmpty() ? tr("No unit selected (Units tab).")
                       : tr("Unit: %1   %2").arg(host, status.isWembley()
                                                           ? tr("(%1, kernel %2, MAC %3)")
                                                                 .arg(status.value(QStringLiteral("release")),
                                                                      status.value(QStringLiteral("kernel")),
                                                                      status.value(QStringLiteral("mac")))
                                                           : tr("(status not read)")));
    // Cheap check here; flashFirmware() hashes the images again before it writes.
    m_flash->setEnabled(!m_busy && !host.isEmpty() && host == m_comparedHost && !m_comparedDigest.isEmpty() &&
                        status.isWembley());
}

void MainWindow::compareFirmware()
{
    const QString host = currentHost();
    if (host.isEmpty())
        return;
    if (!m_statuses.value(host).isWembley()) {
        QMessageBox::information(this, tr("Compare"),
                                 tr("Read the unit's status first (Units tab), so the tool knows it runs "
                                    "this firmware."));
        return;
    }
    m_comparedHost.clear();
    m_comparedDigest.clear();
    updateFlashButton();
    const Ssh ssh = currentSsh();
    const QString kernel = m_kernel->text(), rootfs = m_rootfs->text();
    const QByteArray digest = imagesDigest();
    run(tr("Comparing %1 with the images").arg(host),
        [ssh, kernel, rootfs](const Reporter &r) {
            QString error;
            const QList<SlotImage> images = slotImages(rootfs, kernel, &error);
            if (images.isEmpty())
                return error;
            Flasher flasher(ssh, agentBinary());
            flasher.log = r.log;
            flasher.progress = r.progress;
            bool writable = false;
            if (!flasher.compare(images, &writable, &error))
                return error;
            return writable ? QString() : QStringLiteral("the unit can't be written as it is (see above)");
        },
        [this, host, digest](bool ok) {
            if (ok) {
                m_comparedHost = host;
                m_comparedDigest = digest;
            }
            updateFlashButton();
        });
}

void MainWindow::flashFirmware()
{
    const QString host = currentHost();
    const UnitStatus status = m_statuses.value(host);
    const QByteArray digest = imagesDigest();
    if (host != m_comparedHost || digest.isEmpty() || digest != m_comparedDigest) {
        QMessageBox::warning(this, tr("Flash"), tr("The images or the unit changed since the compare. "
                                                   "Compare again first."));
        m_comparedHost.clear();
        updateFlashButton();
        return;
    }
    const QString mac = status.value(QStringLiteral("mac"));
    const QString suffix = QString(mac).remove(u':').right(6).toLower();

    QDialog dialog(this);
    dialog.setWindowTitle(tr("Flash %1").arg(host));
    auto *layout = new QVBoxLayout(&dialog);
    auto *text = new QLabel(
        tr("This writes the unit's NAND flash: the blocks the compare listed, in the kernel and root "
           "filesystem slots.\n\n"
           "Unit: %1\nMAC: %2\nNow running: %3, kernel %4\n\nKernel image: %5\nRoot filesystem: %6\n\n"
           "Keep the unit powered until it is done. Type the last six digits of the MAC (%7) to "
           "confirm.")
            .arg(host, mac, status.value(QStringLiteral("release")), status.value(QStringLiteral("kernel")),
                 m_kernel->text(), m_rootfs->text(), suffix),
        &dialog);
    text->setTextFormat(Qt::PlainText);
    text->setWordWrap(true);
    auto *confirm = new QLineEdit(&dialog);
    auto *box = new QDialogButtonBox(QDialogButtonBox::Cancel, &dialog);
    auto *go = box->addButton(tr("Flash"), QDialogButtonBox::AcceptRole);
    go->setEnabled(false);
    layout->addWidget(text);
    layout->addWidget(confirm);
    layout->addWidget(box);
    connect(confirm, &QLineEdit::textChanged, go, [go, suffix](const QString &t) {
        go->setEnabled(suffix.size() == 6 && t.trimmed().toLower() == suffix);
    });
    connect(box, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(box, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    if (dialog.exec() != QDialog::Accepted)
        return;

    const Ssh ssh = currentSsh();
    const QString kernel = m_kernel->text(), rootfs = m_rootfs->text();
    const bool reboot = m_reboot->isChecked();
    m_comparedHost.clear();   // a flash needs a fresh compare after it
    run(tr("Flashing %1").arg(host),
        [ssh, kernel, rootfs, reboot](const Reporter &r) {
            QString error;
            const QList<SlotImage> images = slotImages(rootfs, kernel, &error);
            if (images.isEmpty())
                return error;
            Flasher flasher(ssh, agentBinary());
            flasher.log = r.log;
            flasher.progress = r.progress;
            return flasher.flash(images, reboot, &error) ? QString() : error;
        },
        [this](bool) { updateFlashButton(); });
}

// --- Install tools -----------------------------------------------------------------------

QWidget *MainWindow::buildToolsTab()
{
    auto *page = new QWidget(this);
    auto *layout = new QVBoxLayout(page);

    // The .upd install file.
    auto *upd = new QGroupBox(tr("Install file for a new unit (.upd)"), page);
    auto *updForm = new QFormLayout(upd);
    auto *updKernel = new QLineEdit(QStringLiteral(WEMBLEY_REPO_DIR "/out/cuimage-test.bin"), upd);
    auto *updRootfs = new QLineEdit(QStringLiteral(WEMBLEY_REPO_DIR "/out/rootfs/rootfs.squashfs"), upd);
    auto *updOut = new QLineEdit(upd);
    updOut->setPlaceholderText(tr("the .upd file to write"));
    auto *updGo = new QPushButton(tr("Build"), upd);
    updForm->addRow(tr("Kernel image:"), fileRow(updKernel, upd, false));
    updForm->addRow(tr("Root filesystem:"), fileRow(updRootfs, upd, false));
    updForm->addRow(tr("Write to:"), fileRow(updOut, upd, true, tr("Install files (*.upd)")));
    updForm->addRow(QString(), updGo);
    layout->addWidget(upd);

    // The NOR.
    auto *norBox = new QGroupBox(tr("NOR boot flash"), page);
    auto *norForm = new QFormLayout(norBox);
    auto *norDump = new QLineEdit(norBox);
    auto *norOut = new QLineEdit(norBox);
    auto *norUnknown = new QCheckBox(tr("Accept an untested build if every patch site matches"), norBox);
    auto *norPatch = new QPushButton(tr("Patch"), norBox);
    auto *norRead = new QLineEdit(norBox);
    auto *norCheck = new QPushButton(tr("Check"), norBox);
    norForm->addRow(tr("Your dump:"), fileRow(norDump, norBox, false));
    norForm->addRow(tr("Patched file:"), fileRow(norOut, norBox, true));
    norForm->addRow(QString(), norUnknown);
    norForm->addRow(QString(), norPatch);
    norForm->addRow(tr("Readback to check:"), fileRow(norRead, norBox, false));
    auto *norCheckNote = new QLabel(tr("Checked against the patched file above, if one is given."), norBox);
    norForm->addRow(QString(), norCheckNote);
    norForm->addRow(QString(), norCheck);
    layout->addWidget(norBox);

    // Kernel image check.
    auto *imgBox = new QGroupBox(tr("Kernel image check"), page);
    auto *imgForm = new QFormLayout(imgBox);
    auto *img = new QLineEdit(QStringLiteral(WEMBLEY_REPO_DIR "/out/cuimage-test.bin"), imgBox);
    auto *imgGo = new QPushButton(tr("Check for the safe initramfs"), imgBox);
    imgForm->addRow(tr("Image:"), fileRow(img, imgBox, false));
    imgForm->addRow(QString(), imgGo);
    layout->addWidget(imgBox);
    layout->addStretch(1);

    connect(updGo, &QPushButton::clicked, this, [this, updKernel, updRootfs, updOut] {
        const QString kernelPath = updKernel->text(), rootfsPath = updRootfs->text(), out = updOut->text();
        if (out.isEmpty()) {
            QMessageBox::information(this, tr("Build"), tr("Choose where to write the install file."));
            return;
        }
        run(tr("Building %1").arg(out), [kernelPath, rootfsPath, out](const Reporter &r) {
            QString error;
            const QByteArray kernel = readFile(kernelPath, &error);
            const QByteArray rootfs = error.isEmpty() ? readFile(rootfsPath, &error) : QByteArray();
            if (!error.isEmpty())
                return error;
            const std::string table = upd::makePtable();
            const auto fit = upd::checkImages(table, view(kernel), view(rootfs));
            if (!fit.empty())
                return QString::fromStdString(fit.front());
            const std::string container = upd::buildUpd(table, view(kernel), view(rootfs));
            if (!upd::walkUpd(container))
                return QStringLiteral("the container's record chain doesn't walk");
            if (!hasSafeInitramfs(view(kernel)))
                r.log(QStringLiteral("WARNING: the kernel has no safe initramfs; serve-tftp.sh --flash will "
                                     "refuse this file"));
            error = writeFile(out, QByteArray::fromStdString(container));
            if (error.isEmpty())
                r.log(QStringLiteral("%1: %2 bytes").arg(out).arg(container.size()));
            return error;
        });
    });
    connect(norPatch, &QPushButton::clicked, this, [this, norDump, norOut, norUnknown] {
        const QString dump = norDump->text(), out = norOut->text();
        const bool unknown = norUnknown->isChecked();
        if (out.isEmpty() || QFileInfo::exists(out) || QFileInfo(out).isSymLink()) {
            QMessageBox::warning(this, tr("Patch"), tr("Write to a new file, one that doesn't exist yet, and keep your original dump."));
            return;
        }
        run(tr("Patching %1").arg(dump), [dump, out, unknown](const Reporter &r) {
            QString error;
            const QByteArray data = readFile(dump, &error);
            if (!error.isEmpty())
                return error;
            const nor::PatchResult result = nor::patch(data, unknown);
            if (!result.error.isEmpty())
                return result.error;
            if (!result.testedBuild)
                r.log(QStringLiteral("WARNING: untested build; the patch sites match"));
            error = writeFile(out, result.image);
            if (error.isEmpty())
                r.log(QStringLiteral("%1: 9 bytes changed, sha256 %2%3. Program it, then check the readback.")
                          .arg(out, sha256(result.image),
                               result.testedBuild ? QStringLiteral(" (the tested image)") : QString()));
            return error;
        });
    });
    connect(norCheck, &QPushButton::clicked, this, [this, norRead, norOut] {
        const QString readback = norRead->text(), reference = norOut->text();
        run(tr("Checking %1").arg(readback), [readback, reference](const Reporter &r) {
            QString error;
            const QByteArray data = readFile(readback, &error);
            if (!error.isEmpty())
                return error;
            const nor::Identity id = nor::identify(data);
            if (!id.problem.isEmpty())
                return id.problem;
            r.log(QStringLiteral("%1: %2, sha256 %3").arg(readback, nor::kindName(id.kind), sha256(data)));
            if (reference.isEmpty())
                return id.kind == nor::Kind::Other ? QStringLiteral("not a known build") : QString();
            const QByteArray ref = readFile(reference, &error);
            if (!error.isEmpty())
                return error;
            const nor::Comparison c = nor::compare(data, ref);
            const QString text = QStringLiteral("%1: %2").arg(reference, c.text);
            if (!c.matches)
                return text;
            r.log(text);
            return QString();
        });
    });
    connect(imgGo, &QPushButton::clicked, this, [this, img] {
        const QString path = img->text();
        run(tr("Checking %1").arg(path), [path](const Reporter &r) {
            QString error;
            const QByteArray data = readFile(path, &error);
            if (!error.isEmpty())
                return error;
            if (!hasSafeInitramfs(view(data)))
                return QStringLiteral("UNSAFE: no safe initramfs; this kernel would run the on-flash init and "
                                      "jffs2-prep");
            r.log(QStringLiteral("%1: safe initramfs present").arg(path));
            return QString();
        });
    });
    for (QPushButton *b : {updGo, norPatch, norCheck, imgGo})
        b->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);   // not stretched across the form
    m_actions << updGo << norPatch << norCheck << imgGo;
    return page;
}

// --- Tasks -------------------------------------------------------------------------------

void MainWindow::appendLog(const QString &line)
{
    m_log->appendPlainText(line);
}

void MainWindow::setBusy(bool busy)
{
    m_busy = busy;
    for (QWidget *w : std::as_const(m_actions))
        w->setEnabled(!busy);
    m_units->setEnabled(!busy);
    if (!busy)
        m_progress->setVisible(false);
    updateFlashButton();
}

void MainWindow::run(const QString &title, Task task, std::function<void(bool)> done)
{
    if (m_busy)
        return;
    setBusy(true);
    appendLog(QStringLiteral("== ") + title);

    QPointer<MainWindow> self(this);
    Reporter reporter;
    reporter.log = [self](const QString &line) {
        QMetaObject::invokeMethod(self, [self, line] {
            if (self)
                self->appendLog(line);
        }, Qt::QueuedConnection);
    };
    reporter.progress = [self](const QString &label, int doneBlocks, int total) {
        QMetaObject::invokeMethod(self, [self, label, doneBlocks, total] {
            if (!self)
                return;
            self->m_progress->setVisible(true);
            self->m_progress->setFormat(label + QStringLiteral(": %v / %m"));
            self->m_progress->setRange(0, total);
            self->m_progress->setValue(doneBlocks);
        }, Qt::QueuedConnection);
    };

    auto finished = std::make_shared<QMetaObject::Connection>();
    *finished = connect(&m_watcher, &QFutureWatcher<QString>::finished, this, [this, finished, done] {
        disconnect(*finished);
        const QString error = m_watcher.result();
        if (done)
            done(error.isEmpty());
        appendLog(error.isEmpty() ? tr("   done") : tr("   FAILED: %1").arg(error));
    });
    m_watcher.setFuture(QtConcurrent::run([task, reporter] { return task(reporter); }));
}

}  // namespace wembley
