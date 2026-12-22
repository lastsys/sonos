// SPDX-License-Identifier: GPL-3.0-only
// The maintenance tool's window: units and their status, firmware compare and flash, and the
// offline install tools. All work goes through the core library, like wembley-manager-cli.
#pragma once

#include "ssh.h"
#include "unitconfig.h"
#include "unitstatus.h"

#include <QFutureWatcher>
#include <QHash>
#include <QMainWindow>
#include <functional>

class QCheckBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QPlainTextEdit;
class QProgressBar;
class QPushButton;
class QTreeWidget;

namespace wembley {

class MainWindow : public QMainWindow {
    Q_OBJECT

public:
    explicit MainWindow(QWidget *parent = nullptr);
    ~MainWindow() override;

protected:
    void closeEvent(QCloseEvent *event) override;

private:
    // Passed to a task on the worker thread; forwards to the window on the GUI thread.
    struct Reporter {
        std::function<void(const QString &)> log;
        std::function<void(const QString &, int, int)> progress;
    };
    using Task = std::function<QString(const Reporter &)>;   // returns an error, empty on success

    QWidget *buildUnitsTab();
    QWidget *buildFirmwareTab();
    QWidget *buildToolsTab();

    void loadUnits();
    void saveUnits();
    void addUnit();
    void removeUnit();
    void discoverUnits();
    void unitChanged();
    QString currentHost() const;
    Ssh currentSsh() const;

    void refreshStatus();
    void editSettings();
    void applySettings(const ConfigChanges &changes, bool reboot);
    void confirmSettings();
    void showStatus(const QString &host);
    void compareFirmware();
    void flashFirmware();
    void updateFlashButton();
    QByteArray imagesDigest() const;

    void makeUpd();
    void patchNor();
    void checkNor();
    void checkImage();

    void run(const QString &title, Task task, std::function<void(bool)> done = {});
    void appendLog(const QString &line);
    void setBusy(bool busy);

    QListWidget *m_units = nullptr;
    QCheckBox *m_ephemeral = nullptr;
    QLabel *m_unitTitle = nullptr;
    QTreeWidget *m_status = nullptr;
    QPushButton *m_refresh = nullptr;
    QPushButton *m_settings = nullptr;

    QLineEdit *m_kernel = nullptr;
    QLineEdit *m_rootfs = nullptr;
    QPushButton *m_compare = nullptr;
    QPushButton *m_flash = nullptr;
    QCheckBox *m_reboot = nullptr;
    QLabel *m_firmwareTarget = nullptr;

    QPlainTextEdit *m_log = nullptr;
    QProgressBar *m_progress = nullptr;
    QList<QWidget *> m_actions;   // disabled while a task runs

    QHash<QString, UnitStatus> m_statuses;   // host -> last status read
    QHash<QString, bool> m_ephemeralHosts;   // host -> skip the host key check (RAM-booted)
    // The last successful compare that found the slots writable: host and image digest.
    QString m_comparedHost;
    QByteArray m_comparedDigest;

    QFutureWatcher<QString> m_watcher;
    bool m_busy = false;
};

}  // namespace wembley
