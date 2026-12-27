/**
 * @file BusyJob.h
 * @brief Runs a long job on a worker thread behind a progress modal that cannot be dismissed.
 */
#ifndef BUSYJOB_H
#define BUSYJOB_H

#include <QString>
#include <functional>

class ModalManager;
class QWidget;

/**
 * @brief Runs @p work on a worker thread, then @p done on the UI thread while @p owner is alive.
 *
 * For work that must not be interrupted: there is no Cancel, and closing the main window waits for it.
 */
void runBusyJob(QWidget *owner, ModalManager *modals, const QString &label,
                std::function<void()> work, std::function<void()> done);

#endif // BUSYJOB_H
