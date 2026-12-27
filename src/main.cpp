#include <QApplication>
#include "MainWindow.h"
#include "core/utils/UpdateCleanup.h"
#include "core/utils/Logger.h"
#include "core/utils/TranslationManager.h"
#include <QDir>
#include <QLockFile>
#include <QMessageBox>
#include <QStandardPaths>
#include <QTimer>
#include <QCoreApplication>
#include <QThreadPool>
#ifdef _WIN32
#include <windows.h>
#endif

static int run(int argc, char *argv[]);

#ifdef _WIN32
int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int) {
    return run(__argc, __argv);
}
#endif

int main(int argc, char *argv[]) {
    return run(argc, argv);
}

static int run(int argc, char *argv[]) {
#ifdef _WIN32
    // Owned and never closed, so the updater waits until this process has really ended.
    CreateMutexW(nullptr, TRUE, L"Global\\TrenchKitRunning");
#endif

    // Required by Qt WebEngine (the in-app Nexus Mods browser) before QApplication exists.
    QCoreApplication::setAttribute(Qt::AA_ShareOpenGLContexts);

    // Do not force --ignore-gpu-blocklist here: it caused a renderer crash on itch.io's pages.
    QApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("TrenchKit"));
    QCoreApplication::setApplicationName(QStringLiteral("TrenchKit"));

    // Two running copies would overwrite each other's mod list.
    const QString dataDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    QDir().mkpath(dataDir);
    QLockFile instanceLock(dataDir + "/trenchkit.lock");
    instanceLock.setStaleLockTime(0); // Only a lock whose process is gone counts as stale.
    const bool smokeTest = app.arguments().contains("--smoke-test");
    if (!smokeTest && !instanceLock.tryLock(1000) && instanceLock.error() == QLockFile::LockFailedError) {
        TranslationManager::instance().initialize();
        QMessageBox::information(nullptr, QStringLiteral("TrenchKit"),
            QCoreApplication::translate("main", "TrenchKit is already running. Close it first, then try again."));
        return 0;
    }

    Logger::instance().initialize();
    qInstallMessageHandler(Logger::messageHandler);

    qInfo() << "TrenchKit version:" << TRENCHKIT_VERSION;
    qInfo() << "Qt version:" << QT_VERSION_STR;
    qInfo() << "Log directory:" << Logger::instance().logDirectory();

    TranslationManager::instance().initialize();

    // Set application icon (for taskbar, alt-tab, etc.)
    app.setWindowIcon(QIcon(":/icon.png"));

    MainWindow w;
    w.show();

    QTimer::singleShot(0, &app, []() {
        QThreadPool::globalInstance()->start([]() { UpdateCleanup::run(); });
    });

    if (smokeTest) {
        QTimer::singleShot(200, &app, &QCoreApplication::quit);
    }

    int result = app.exec();

    Logger::instance().shutdown();
    return result;
}
