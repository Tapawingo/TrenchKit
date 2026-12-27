#include "BusyJob.h"
#include "common/modals/ModalManager.h"
#include "common/modals/ProgressModal.h"
#include <QFutureWatcher>
#include <QPointer>
#include <QWidget>
#include <QtConcurrent/QtConcurrentRun>

void runBusyJob(QWidget *owner, ModalManager *modals, const QString &label,
                std::function<void()> work, std::function<void()> done) {
    auto *modal = new ProgressModal(label, QString(), 0, 0);
    modals->showModal(modal);

    // A direct child of the main window: ~MainWindow() waits for those.
    auto *watcher = new QFutureWatcher<void>(owner->window());
    QObject::connect(watcher, &QFutureWatcherBase::finished, owner,
                     [watcher, modal = QPointer<ProgressModal>(modal), done = std::move(done)]() {
        watcher->deleteLater();
        if (modal) {
            modal->accept();
        }
        done();
    });
    watcher->setFuture(QtConcurrent::run(std::move(work)));
}
