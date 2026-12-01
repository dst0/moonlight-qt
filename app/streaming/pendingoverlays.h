#pragma once

#include <QByteArray>
#include <atomic>
#include <mutex>
#include <utility>

class PendingStreamOverlays
{
public:
    struct Update {
        int status = -1;
        QByteArray stats;
    };

    void setStatus(int status)
    {
        std::lock_guard lock(m_Mutex);
        m_Update.status = status;
        m_Pending.store(true, std::memory_order_release);
    }

    void setStats(QByteArray stats)
    {
        std::lock_guard lock(m_Mutex);
        m_Update.stats = std::move(stats);
        m_Pending.store(true, std::memory_order_release);
    }

    Update take()
    {
        if (!m_Pending.load(std::memory_order_acquire)) {
            return {};
        }
        std::lock_guard lock(m_Mutex);
        m_Pending.store(false, std::memory_order_relaxed);
        return std::exchange(m_Update, Update{});
    }

private:
    std::atomic_bool m_Pending {false};
    std::mutex m_Mutex;
    Update m_Update;
};
