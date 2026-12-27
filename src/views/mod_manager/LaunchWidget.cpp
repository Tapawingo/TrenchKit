#include "LaunchWidget.h"
#include "core/managers/ModManager.h"
#include "core/utils/FoxholeDetector.h"
#include "core/utils/Theme.h"
#include "common/modals/ModalManager.h"
#include "common/modals/MessageModal.h"
#include "ModEnableProgress.h"
#include <QToolButton>
#include <QVBoxLayout>
#include <QMenu>
#include <QMessageBox>
#include <QProcess>
#include <QDesktopServices>
#include <QUrl>
#include <QDir>
#include <QFile>
#include <QTimer>
#ifdef Q_OS_WIN
#include <windows.h>
#include <tlhelp32.h>
#endif

LaunchWidget::LaunchWidget(QWidget *parent)
    : QWidget(parent)
    , m_gamePollTimer(new QTimer(this))
    , m_launchButton(new QToolButton(this))
{
    setupUi();
    setupConnections();
    m_gamePollTimer->setInterval(2000);
    connect(m_gamePollTimer, &QTimer::timeout, this, [this]() {
        onGamePollTimeout();
    });
}

void LaunchWidget::setModManager(ModManager *modManager) {
    m_modManager = modManager;
}

void LaunchWidget::setFoxholeInstallPath(const QString &path) {
    m_foxholeInstallPath = path;
}

void LaunchWidget::setupUi() {
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(
        Theme::Spacing::CONTAINER_MARGIN,
        Theme::Spacing::CONTAINER_MARGIN,
        Theme::Spacing::CONTAINER_MARGIN,
        Theme::Spacing::CONTAINER_MARGIN
    );
    layout->setSpacing(Theme::Spacing::CONTAINER_SPACING);

    m_launchButton->setPopupMode(QToolButton::MenuButtonPopup);
    m_launchButton->setToolButtonStyle(Qt::ToolButtonTextOnly);
    m_launchButton->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    m_launchButton->setCursor(Qt::PointingHandCursor);

    QMenu *menu = new QMenu(this);
    m_playWithModsAction = menu->addAction(QString());
    m_playWithoutModsAction = menu->addAction(QString());

    connect(m_playWithModsAction, &QAction::triggered, this, [this]() {
        m_launchWithMods = true;
        retranslateUi();
    });

    connect(m_playWithoutModsAction, &QAction::triggered, this, [this]() {
        m_launchWithMods = false;
        retranslateUi();
    });

    m_launchButton->setMenu(menu);

    layout->addWidget(m_launchButton);

    setLayout(layout);

    retranslateUi();
}

void LaunchWidget::changeEvent(QEvent *event) {
    if (event->type() == QEvent::LanguageChange) {
        retranslateUi();
    }
    QWidget::changeEvent(event);
}

void LaunchWidget::retranslateUi() {
    if (m_launchWithMods) {
        m_launchButton->setText(tr("Play with mods"));
    } else {
        m_launchButton->setText(tr("Play without mods"));
    }
    m_playWithModsAction->setText(tr("Play with mods"));
    m_playWithoutModsAction->setText(tr("Play without mods"));
}

void LaunchWidget::setupConnections() {
    connect(m_launchButton, &QToolButton::clicked, this, [this]() {
        if (m_launchWithMods) {
            onLaunchWithMods();
        } else {
            onLaunchWithoutMods();
        }
    });
}

void LaunchWidget::onLaunchWithMods() {
#ifdef Q_OS_LINUX
    if (m_foxholeInstallPath.isEmpty()) {
        emit errorOccurred(tr("Foxhole installation not found. Please check your installation path."));
        return;
    }
    QDesktopServices::openUrl(QUrl(QStringLiteral("steam://run/%1").arg(FoxholeDetector::FOXHOLE_APP_ID)));
    emit gameLaunched(true);
    return;
#endif
    QString exePath = getFoxholeExecutablePath();

    if (exePath.isEmpty()) {
        emit errorOccurred(tr("Foxhole executable not found. Please check your installation path."));
        return;
    }

    if (!QProcess::startDetached(exePath, QStringList(), m_foxholeInstallPath)) {
        emit errorOccurred(tr("Failed to launch Foxhole"));
    } else {
        emit gameLaunched(true);
    }
}

void LaunchWidget::onLaunchWithoutMods() {
    if (!m_modManager) {
        emit errorOccurred(tr("Mod manager not initialized"));
        return;
    }

    QString exePath = getFoxholeExecutablePath();

    if (exePath.isEmpty()) {
        emit errorOccurred(tr("Foxhole executable not found. Please check your installation path."));
        return;
    }

    QList<ModInfo> mods = m_modManager->getMods();
    QStringList enabledModIds;

    for (const ModInfo &mod : mods) {
        if (mod.enabled) {
            enabledModIds.append(mod.id);
        }
    }

    auto launchGame = [this, exePath, enabledModIds]() {
        if (!enabledModIds.isEmpty()) {
            m_modsToRestore = m_modManager->pendingRestore() + enabledModIds;
            // Kept on disk too: TrenchKit may be closed before the game is.
            m_modManager->setPendingRestore(m_modsToRestore);
            if (!m_modManager->disableMods(enabledModIds)) {
                const QStringList modIds = m_modsToRestore;
                m_modsToRestore.clear();
                restoreMods(modIds, {});
                emit errorOccurred(tr("Foxhole was not started because some mods could not be disabled."));
                return;
            }
        }

#ifdef Q_OS_LINUX
        QDesktopServices::openUrl(QUrl(QStringLiteral("steam://run/%1").arg(FoxholeDetector::FOXHOLE_APP_ID)));
        emit gameLaunched(false);
#else
        // Detached, so closing TrenchKit does not end the game.
        if (!QProcess::startDetached(exePath, QStringList(), m_foxholeInstallPath, &m_gamePid)) {
            emit errorOccurred(tr("Failed to launch Foxhole"));

            const QStringList modIds = m_modsToRestore;
            m_modsToRestore.clear();
            restoreMods(modIds, {});
        } else {
            m_waitingForGameStart = false;
            m_waitingForGameExit = false;
            emit gameLaunched(false);
        }
#endif

        if (!m_modsToRestore.isEmpty()) {
            m_waitingForGameStart = true;
            m_waitingForGameExit = false;
            startGamePolling();

            if (m_modalManager) {
                m_waitingModal = new MessageModal(
                    tr("Waiting for Foxhole"),
                    tr("Waiting for Foxhole to start...\n\n"
                    "Cancel to restore mods and stop the launch."),
                    MessageModal::Information,
                    MessageModal::Cancel
                );
                connect(m_waitingModal, &MessageModal::finished, this, [this]() {
                    // The dialog is also closed when the game has started; only the user closing it is a cancel.
                    if (m_waitingForGameStart) {
                        cancelWaitingForGameStart();
                    }
                });
                m_modalManager->showModal(m_waitingModal);
            }
        }
    };

    if (!enabledModIds.isEmpty()) {
        auto *modal = new MessageModal(
            tr("Launch without mods"),
            tr("This will temporarily disable %1 enabled mod(s).\n\n"
                    "They will be automatically restored when the game closes.\n\n"
                    "Continue?").arg(enabledModIds.count()),
            MessageModal::Question,
            MessageModal::Yes | MessageModal::No
        );
        connect(modal, &MessageModal::finished, this, [this, modal, launchGame]() {
            if (modal->clickedButton() == MessageModal::Yes) {
                launchGame();
            }
        });
        m_modalManager->showModal(modal);
    } else {
        launchGame();
    }
}

void LaunchWidget::resumePendingRestore() {
    if (!m_modManager || !m_modsToRestore.isEmpty()) {
        return;
    }

    m_modsToRestore = m_modManager->pendingRestore();
    if (m_modsToRestore.isEmpty()) {
        return;
    }

    // The game may still be running from last time; the poll restores once it is gone.
    m_waitingForGameExit = true;
    startGamePolling();
}

QString LaunchWidget::getFoxholeExecutablePath() const {
    if (m_foxholeInstallPath.isEmpty()) {
        return QString();
    }

    QStringList possibleExes = {
        "War-Win64-Shipping.exe",
        "Foxhole.exe",
        "War.exe"
    };

    QDir warDir(m_foxholeInstallPath);
    if (warDir.cd("War") && warDir.cd("Binaries") && warDir.cd("Win64")) {
        for (const QString &exe : possibleExes) {
            QString path = warDir.filePath(exe);
            if (QFile::exists(path)) {
                return path;
            }
        }
    }

    QDir rootDir(m_foxholeInstallPath);
    for (const QString &exe : possibleExes) {
        QString path = rootDir.filePath(exe);
        if (QFile::exists(path)) {
            return path;
        }
    }

    return QString();
}

void LaunchWidget::startGamePolling() {
    if (!m_gamePollTimer->isActive()) {
        m_gamePollTimer->start();
    }
}

void LaunchWidget::onGamePollTimeout() {
    if (m_modsToRestore.isEmpty() || !m_modManager) {
        m_gamePollTimer->stop();
        return;
    }

    const std::optional<bool> running = isGameRunning();
    if (!running) {
        return; // Unknown; mods must not come back while the game may still be open.
    }

    if (m_waitingForGameStart) {
        if (*running) {
            m_waitingForGameStart = false;
            m_waitingForGameExit = true;
            if (m_waitingModal) {
                m_waitingModal->reject();
                m_waitingModal = nullptr;
            }
            return;
        }
        return;
    }

    if (m_waitingForGameExit) {
        if (!*running) {
            m_gamePollTimer->stop();
            restoreDisabledMods();
        }
    }
}

void LaunchWidget::restoreDisabledMods() {
    if (m_modsToRestore.isEmpty() || !m_modManager) {
        return;
    }

    // Taken over up front: the poll timer must not start a second restore while the first is running.
    // The manager's list counts: it is empty if a profile was loaded while the game was running.
    const QStringList modIds = m_modManager->pendingRestore();
    m_modsToRestore.clear();

    if (m_waitingModal) {
        m_waitingModal->reject();
        m_waitingModal = nullptr;
    }
    if (modIds.isEmpty()) {
        return;
    }

    restoreMods(modIds, [this](int restored) {
        emit modsRestored(restored);

        MessageModal::information(m_modalManager, tr("Mods Restored"),
            tr("Restored %1 mod(s) that were disabled for vanilla gameplay.")
            .arg(restored));
    });
}

void LaunchWidget::restoreMods(const QStringList &modIds, std::function<void(int)> onDone) {
    if (modIds.isEmpty() || !m_modManager) {
        if (onDone) {
            onDone(0);
        }
        return;
    }

    ModEnableProgress::run(m_modManager, m_modalManager, static_cast<int>(modIds.size()), tr("Restoring mods..."),
        [this, modIds, onDone](ModEnableProgress::Done done) {
        return m_modManager->restorePendingAsync(modIds, this,
            [modIds, onDone, done](const ModManager::EnableOutcome &outcome) {
            done();
            if (onDone) {
                onDone(outcome.ok() ? static_cast<int>(modIds.size()) : outcome.enabled);
            }
        });
    });
}

void LaunchWidget::cancelWaitingForGameStart() {
    m_gamePollTimer->stop();
    m_waitingForGameStart = false;
    m_waitingForGameExit = false;
    if (m_waitingModal) {
        m_waitingModal->reject();
        m_waitingModal = nullptr;
    }
#ifdef Q_OS_WIN
    if (m_gamePid > 0) {
        // The name is checked too: Windows may have given the id to another program since.
        QProcess::execute("taskkill", {"/F", "/FI", QString("PID eq %1").arg(m_gamePid), "/FI",
                                       "IMAGENAME eq " + QFileInfo(getFoxholeExecutablePath()).fileName()});
        m_gamePid = 0;
    }
#endif
    restoreDisabledMods();
}

std::optional<bool> LaunchWidget::isGameRunning() const {
#if defined(Q_OS_WIN)
    const QStringList exeNames = {
        QStringLiteral("War-Win64-Shipping.exe"),
        QStringLiteral("Foxhole.exe"),
        QStringLiteral("War.exe")
    };

    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return std::nullopt;
    }
    bool running = false;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL more = Process32FirstW(snapshot, &entry); more && !running; more = Process32NextW(snapshot, &entry)) {
        running = exeNames.contains(QString::fromWCharArray(entry.szExeFile), Qt::CaseInsensitive);
    }
    CloseHandle(snapshot);
    return running;
#else
    const QStringList procNames = {
        QStringLiteral("FoxholeClient-Win64-Shipping"),
        QStringLiteral("War-Win64-Shipping"),
        QStringLiteral("FoxholeClient"),
    };
    for (const QString &name : procNames) {
        QProcess pgrep;
        pgrep.start(QStringLiteral("pgrep"), QStringList() << QStringLiteral("-f") << name);
        if (!pgrep.waitForFinished(1000)) {
            if (pgrep.error() == QProcess::FailedToStart) {
                return false; // Not installed: waiting would never end.
            }
            return std::nullopt;
        }
        if (pgrep.exitCode() == 0)
            return true;
    }
    return false;
#endif
}
