#pragma once

#include <array>
#include <condition_variable>
#include <mutex>

class LosslessRenderSlots
{
public:
    static constexpr int Count = 3;

    int waitForWrite()
    {
        std::unique_lock lock(m_Mutex);
        m_Changed.wait(lock, [this] { return m_Stopped || writable() >= 0; });
        return m_Stopped ? -1 : writable();
    }

    void publish(int index)
    {
        std::lock_guard lock(m_Mutex);
        m_Published = index;
    }

    int retainPublished()
    {
        std::lock_guard lock(m_Mutex);
        if (m_Published >= 0) {
            ++m_Readers[m_Published];
        }
        return m_Published;
    }

    void release(int index)
    {
        std::lock_guard lock(m_Mutex);
        if (--m_Readers[index] == 0) {
            m_Changed.notify_one();
        }
    }

    void stop()
    {
        std::lock_guard lock(m_Mutex);
        m_Stopped = true;
        m_Changed.notify_all();
    }

private:
    int writable() const
    {
        for (int index = 0; index < Count; ++index) {
            if (index != m_Published && m_Readers[index] == 0) {
                return index;
            }
        }
        return -1;
    }

    std::mutex m_Mutex;
    std::condition_variable m_Changed;
    std::array<unsigned, Count> m_Readers {};
    int m_Published = -1;
    bool m_Stopped = false;
};
