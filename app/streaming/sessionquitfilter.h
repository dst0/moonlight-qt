#pragma once

#include <QCoreApplication>
#include <QEvent>
#include <QObject>
#include <QPointer>

#include <functional>
#include <utility>

/**
 * Intercepts QEvent::Quit (on the application) and QEvent::Close (on the host
 * QQuickWindow) while an SDL streaming loop has suspended Qt's event loop, so
 * the caller can cleanly exit the SDL loop and let DeferredSessionCleanupTask
 * finish tearing down before QCoreApplication::quit().
 */
class SessionQuitFilter final : public QObject
{
public:
    SessionQuitFilter(QCoreApplication* app, QObject* window, std::function<void()> onQuitRequested)
        : m_App(app),
          m_Window(window),
          m_OnQuitRequested(std::move(onQuitRequested))
    {
        if (m_App) {
            m_App->installEventFilter(this);
        }
        if (m_Window && m_Window != m_App) {
            m_Window->installEventFilter(this);
        }
    }

    ~SessionQuitFilter() override
    {
        if (m_Window && m_Window != m_App) {
            m_Window->removeEventFilter(this);
        }
        if (m_App) {
            m_App->removeEventFilter(this);
        }
    }

    bool eventFilter(QObject* watched, QEvent* event) override
    {
        if (event != nullptr &&
            ((m_App && watched == m_App && event->type() == QEvent::Quit) ||
             (m_Window && watched == m_Window && event->type() == QEvent::Close))) {
            if (!m_Triggered) {
                m_Triggered = true;
                if (m_OnQuitRequested) {
                    m_OnQuitRequested();
                }
            }
            event->ignore();
            return true;
        }
        return QObject::eventFilter(watched, event);
    }

private:
    QPointer<QCoreApplication> m_App;
    QPointer<QObject> m_Window;
    std::function<void()> m_OnQuitRequested;
    bool m_Triggered = false;
};
