/*
    SPDX-License-Identifier: GPL-2.0-or-later
*/
#pragma once

#include "session.h"

#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>

struct libseat;
class QSocketNotifier;

namespace KWin
{

class LibseatSession final : public Session
{
    Q_OBJECT

public:
    static std::unique_ptr<Session> create();
    ~LibseatSession() override;

    bool isManaged() const override;
    bool isActive() const override;
    Capabilities capabilities() const override;
    QString seat() const override;
    uint terminal() const override;
    std::expected<int, Error> openRestricted(const QString &fileName) override;
    void closeRestricted(int fd) override;
    void switchTo(uint vt) override;
    std::shared_ptr<FileDescriptor> delaySleep(const QString &reason) override;

private Q_SLOTS:
    void prepareForSleep(bool sleeping);

private:
    enum class Event { Enable, Disable };
    struct Device {
        int id;
        FileDescriptor fd;
    };

    void scheduleDispatchLocked();
    void dispatch();
    void failLocked(const char *operation, int error);

    // libinput calls the synchronous device operations from its own thread.
    // Serialize all libseat calls and never emit Qt signals with the lock held.
    std::mutex m_mutex;
    libseat *m_seat = nullptr;
    std::vector<Event> m_events;
    std::unordered_map<int, Device> m_devices;
    bool m_dispatchScheduled = false;
    std::atomic_bool m_active = false;
    std::atomic_bool m_disablePending = false;
    std::atomic_bool m_failed = false;

    QString m_name;
    uint m_vt = 0;
    std::unique_ptr<QSocketNotifier> m_notifier;
    bool m_dispatching = false;
    bool m_dispatchDeferred = false;
    std::weak_ptr<FileDescriptor> m_sleepLock;
};

} // namespace KWin
