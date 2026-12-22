// SPDX-License-Identifier: GPL-3.0-only
// wembley-manager: the maintenance tool's window. wembley-manager-cli does the same from the
// command line, for scripts.
#include "mainwindow.h"

#include <QApplication>
#include <QCommandLineParser>

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    QApplication::setApplicationName(QStringLiteral("wembley-manager"));
    QApplication::setOrganizationName(QStringLiteral("wembley"));

    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("Maintenance tool for Wembley units: status, firmware compare and flash, install "
                       "files and the NOR patch. wembley-manager-cli does the same from the command line."));
    parser.addHelpOption();
    parser.process(app);

    wembley::MainWindow window;
    window.show();
    return app.exec();
}
