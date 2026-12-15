/*
    SPDX-License-Identifier: GPL-2.0-or-later
*/
#pragma once

#include "session.h"

#include <QSocketNotifier>

#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>

struct libseat;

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
    void switchTo(uint terminal) override;
    std::shared_ptr<FileDescriptor> delaySleep(const QString &reason) override;

private Q_SLOTS:
    void prepareForSleep(bool sleeping);

private:
    void dispatch();
    void failLocked(const char *operation);

    // Libinput may open and close devices on its own thread. libseat itself
    // is synchronous and not thread safe. Callbacks only enqueue state;
    // never hold the lock across an input-thread or render barrier.
    std::mutex m_mutex;
    libseat *m_seat = nullptr;
    QString m_name;
    uint m_vt = 0;
    std::unique_ptr<QSocketNotifier> m_notifier;
    bool m_dispatching = false;
    std::atomic_bool m_active = false;
    std::atomic_bool m_failed = false;
    std::vector<bool> m_events;
    struct Device {
        int id;
        FileDescriptor fd;
    };
    std::unordered_map<int, Device> m_devices;
    std::weak_ptr<FileDescriptor> m_sleepLock;
};

} // namespace KWin
