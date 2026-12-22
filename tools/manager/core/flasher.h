// SPDX-License-Identifier: GPL-3.0-only
// Compare or update a unit's kernel and rootfs slots over SSH, with the flash agent
// (tools/flash/flash-agent.c) copied to the unit.
// Blocking: run it off the GUI thread.
#pragma once

#include "flashplan.h"
#include "ssh.h"

#include <QByteArray>
#include <QList>
#include <QString>
#include <functional>
#include <optional>

namespace wembley {

struct SlotImage {
    QString label;      // rootfs | kernel
    QString device;     // /dev/mtd2 | /dev/mtd1
    char tag = 0;       // the writer's slot tag: 'r' | 'k'
    QString path;
    QByteArray data;
};

// Rootfs first and kernel last: a kernel that boots an old rootfs is easier to rescue.
QList<SlotImage> slotImages(const QString &rootfsPath, const QString &kernelPath, QString *error);

// The unit's own address from its $SSH_CONNECTION, empty if it isn't one.
QString unitAddress(const QString &sshConnection);

class Flasher {
public:
    Flasher(Ssh ssh, QByteArray agent);

    std::function<void(const QString &)> log = [](const QString &) {};
    std::function<void(const QString &label, int done, int total)> progress =
        [](const QString &, int, int) {};

    // The unit's kernel build number ("141"), read when the agent is installed.
    QString unitKernel() const { return m_kernel; }

    // Read-only. Returns false with *error if the unit couldn't be read; *writable says
    // whether the plan could write it (the log says why not).
    bool compare(const QList<SlotImage> &images, bool *writable, QString *error);

    // Writes only the blocks that differ, each read back by the agent, and reboots unless
    // told not to. A block that fails is marked bad, and every slot block from there on moves
    // one good block along, as the loader will read them. Refuses a kernel without the safe
    // initramfs and any unit SlotPlan refuses. Nothing to write is success. With allBlocks,
    // rewrites every slot block, matching or not (to exercise the write path, or refresh).
    bool flash(const QList<SlotImage> &images, bool reboot, QString *error, bool allBlocks = false);

private:
    bool installAgent(QString *error);
    void removeAgent();
    std::optional<SlotPlan> scan(const QList<SlotImage> &images, QString *error);
    bool stream(SlotPlan &plan, bool reboot, QString *error);

    Ssh m_ssh;
    QByteArray m_agent;
    QString m_kernel;
    QString m_address;   // where the SSH session reached the unit
    QByteArray m_ptable;   // the unit's, from the last scan
};

// The compare summary: per slot, image and slot sizes, bad blocks and blocks to write, then
// the spare blocks before /data, or why the unit can't be written.
QStringList describePlan(const SlotPlan &plan, const QList<SlotImage> &images);

}  // namespace wembley
