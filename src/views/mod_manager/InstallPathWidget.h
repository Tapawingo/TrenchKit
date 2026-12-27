/**
 * @file InstallPathWidget.h
 * @brief Widget for setting and auto-detecting the Foxhole installation directory.
 */
#ifndef INSTALLPATHWIDGET_H
#define INSTALLPATHWIDGET_H

#include <QWidget>
#include <QString>
#include <QFutureWatcher>
#include <QEvent>

class QLabel;
class QLineEdit;
class QPushButton;
class QVBoxLayout;
class QTimer;

/**
 * @brief Text field + browse button for the Foxhole install path, with async auto-detection.
 *
 * On startup, @c startAutoDetection() runs @c FoxholeDetector::detectInstallPath() via
 * @c QFutureWatcher. When the user edits the path or detection finishes, the widget
 * validates the directory. @c validPathSelected is only emitted when the path passes
 * validation.
 */
class InstallPathWidget : public QWidget {
    Q_OBJECT

public:
    explicit InstallPathWidget(QWidget *parent = nullptr);
    ~InstallPathWidget() override = default;

    void setInstallPath(const QString &path);
    /**
     * @brief Launches async Foxhole auto-detection; emits @c validPathSelected or @c gameNotFound when done.
     */
    void startAutoDetection();

protected:
    void changeEvent(QEvent *event) override;

signals:
    /**
     * @brief Emitted only when @p path passes Foxhole installation validation.
     */
    void validPathSelected(const QString &path);
    /**
     * @brief Emitted when auto-detection ends without a result.
     */
    void gameNotFound();

private slots:
    void onBrowseClicked();
    void onPathEdited();
    void onDetectionComplete();
    void updateLoadingAnimation();

private:
    void setupUi();
    void retranslateUi();
    void setupConnections();
    void validatePath(const QString &path);
    void setLoadingState(bool loading);

    QLabel *m_titleLabel;
    QLineEdit *m_pathLineEdit;
    QPushButton *m_browseButton;
    QLabel *m_statusLabel;
    QVBoxLayout *m_layout;

    QString m_currentPath;
    bool m_isValid = false;

    QFutureWatcher<QString> *m_detectionWatcher;
    QTimer *m_loadingTimer;
    int m_loadingDots = 0;
};

#endif // INSTALLPATHWIDGET_H
