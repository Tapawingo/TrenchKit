#include "ModalManager.h"
#include "ModalOverlay.h"
#include "BaseModalContent.h"
#include <QWidget>

ModalManager::ModalManager(QWidget *mainWindow, QObject *parent)
    : QObject(parent)
    , m_mainWindow(mainWindow)
{
}

void ModalManager::showModal(BaseModalContent *content) {
    if (!content || !m_mainWindow) return;

    auto *overlay = new ModalOverlay(content, m_mainWindow);
    connect(overlay, &ModalOverlay::closed, this, &ModalManager::onOverlayClosed);

    m_modalStack.append(overlay);
    overlay->show();
}

bool ModalManager::hasOpenModal() const {
    return !m_modalStack.isEmpty();
}

void ModalManager::onOverlayClosed() {
    auto *overlay = qobject_cast<ModalOverlay*>(sender());
    if (overlay) {
        m_modalStack.removeOne(overlay);
    }
}
