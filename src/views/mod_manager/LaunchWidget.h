/**
 * @file LaunchWidget.h
 * @brief Widget for launching Foxhole with or without mods enabled.
 *
 * When launching without mods, the widget temporarily disables all mods,
 * monitors the game process, and re-enables them after the game exits.
 */
#ifndef LAUNCHWIDGET_H
#define LAUNCHWIDGET_H

#include <QWidget>
#include <QString>
#include <QStringList>
#include <QPointer>
#include <QEvent>
#include <functional>
#include <optional>

class QAction;
class QToolButton;
class ModManager;
class ModalManager;
class QTimer;
class MessageModal;

/**
 * @brief Provides a split launch button and manages the mod-disable/restore lifecycle.
 *
 * "Launch with mods" deploys mods normally. "Launch without mods" temporarily
 * disables all enabled mods, waits for the game to exit (polled via @c QTimer),
 * then restores them and emits @c modsRestored.
 */
class LaunchWidget : public QWidget {
    Q_OBJECT

public:
    explicit LaunchWidget(QWidget *parent = nullptr);
    ~LaunchWidget() override = default;

    void setModManager(ModManager *modManager);
    void setModalManager(ModalManager *modalManager) { m_modalManager = modalManager; }
    void setFoxholeInstallPath(const QString &path);

    /**
     * @brief Re-enables mods an earlier session disabled for "Launch without mods", once the game is closed.
     *
     * Call when the mod list is loaded and the install path is known.
     */
    void resumePendingRestore();

signals:
    void errorOccurred(const QString &error);
    void gameLaunched(bool withMods);
    /**
     * @brief Emitted after the game exits and previously-disabled mods have been re-enabled.
     */
    void modsRestored(int modCount);

private slots:
    void onLaunchWithMods();
    void onLaunchWithoutMods();

protected:
    void changeEvent(QEvent *event) override;

private:
    void setupUi();
    void retranslateUi();
    void setupConnections();
    QString getFoxholeExecutablePath() const;
    void onGamePollTimeout();
    void restoreDisabledMods();
    /// Re-enables @p modIds in the background; @p onDone receives how many ended up enabled.
    void restoreMods(const QStringList &modIds, std::function<void(int)> onDone);
    void cancelWaitingForGameStart();
    void startGamePolling();
    /// Empty if the running programs could not be read.
    std::optional<bool> isGameRunning() const;

    ModManager *m_modManager = nullptr;
    ModalManager *m_modalManager = nullptr;
    QString m_foxholeInstallPath;
    qint64 m_gamePid = 0;
    QStringList m_modsToRestore;
    QTimer *m_gamePollTimer = nullptr;
    bool m_waitingForGameStart = false;
    bool m_waitingForGameExit = false;
    QPointer<MessageModal> m_waitingModal;

    QToolButton *m_launchButton = nullptr;
    QAction *m_playWithModsAction = nullptr;
    QAction *m_playWithoutModsAction = nullptr;
    bool m_launchWithMods = true;
};

#endif // LAUNCHWIDGET_H
