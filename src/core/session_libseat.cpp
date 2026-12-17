/*
    SPDX-License-Identifier: GPL-2.0-or-later
*/
#include "session_libseat.h"
#include "utils/common.h"

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusUnixFileDescriptor>
#include <QFile>
#include <QScopeGuard>
#include <QSocketNotifier>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <utility>

extern "C" {
#include <libseat.h>
}

namespace KWin
{

static const auto loginService = QStringLiteral("org.freedesktop.login1");
static const auto loginPath = QStringLiteral("/org/freedesktop/login1");
static const auto managerInterface = QStringLiteral("org.freedesktop.login1.Manager");

std::unique_ptr<Session> LibseatSession::create()
{
    // An unspecified libseat backend may fall back to direct access (builtin).
    // Require an explicitly chosen broker; transport setup belongs to libseat.
    const QByteArray backend = qgetenv("LIBSEAT_BACKEND");
    if (backend != "seatd" && backend != "logind") {
        qCCritical(KWIN_CORE) << "--libseat requires LIBSEAT_BACKEND=seatd or LIBSEAT_BACKEND=logind";
        return nullptr;
    }

    auto session = std::make_unique<LibseatSession>();
    static const libseat_seat_listener listener = {
        .enable_seat = [](libseat *, void *self) { static_cast<LibseatSession *>(self)->m_events.push_back(Event::Enable); },
        .disable_seat = [](libseat *, void *self) {
            auto session = static_cast<LibseatSession *>(self);
            // Fence opens and VT switches before handing the event to Qt.
            session->m_disablePending = true;
            session->m_events.push_back(Event::Disable);
        },
    };
    session->m_seat = libseat_open_seat(&listener, session.get());
    if (!session->m_seat) {
        qCCritical(KWIN_CORE) << "Could not open a libseat session:" << strerror(errno);
        return nullptr;
    }

    session->m_name = QString::fromUtf8(libseat_seat_name(session->m_seat));
    const QString expectedSeat = qEnvironmentVariable("XDG_SEAT");
    if (session->m_name.isEmpty() || (!expectedSeat.isEmpty() && expectedSeat != session->m_name)) {
        qCCritical(KWIN_CORE) << "Unexpected libseat seat:" << session->m_name << "(expected" << expectedSeat << ')';
        return nullptr;
    }
    const int fd = libseat_get_fd(session->m_seat);
    if (fd < 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
        qCCritical(KWIN_CORE) << "Could not use the libseat dispatch descriptor:" << strerror(errno);
        return nullptr;
    }
    const int vt = qEnvironmentVariableIntValue("XDG_VTNR");
    session->m_vt = vt >= 1 && vt <= 63 ? vt : 0;
    session->m_notifier = std::make_unique<QSocketNotifier>(fd, QSocketNotifier::Read);
    connect(session->m_notifier.get(), &QSocketNotifier::activated, session.get(), &LibseatSession::dispatch);
    // The initial enable can already be buffered even if the fd is not readable.
    session->scheduleDispatchLocked();

    // libseat activity is independent of system sleep and its delay inhibitor.
    QDBusConnection::systemBus().connect(loginService, loginPath, managerInterface,
                                         QStringLiteral("PrepareForSleep"), session.get(), SLOT(prepareForSleep(bool)));
    return session;
}

LibseatSession::~LibseatSession()
{
    // Input and DRM are already torn down by Application before its Session.
    m_notifier.reset();
    m_devices.clear();
    if (m_seat) {
        libseat_close_seat(m_seat);
    }
}

bool LibseatSession::isManaged() const
{
    return true;
}

bool LibseatSession::isActive() const
{
    return m_active && !m_disablePending && !m_failed;
}

Session::Capabilities LibseatSession::capabilities() const
{
    return m_vt ? Capability::SwitchTerminal : Capabilities{};
}

QString LibseatSession::seat() const
{
    return m_name;
}

uint LibseatSession::terminal() const
{
    return m_vt;
}

std::expected<int, Session::Error> LibseatSession::openRestricted(const QString &fileName)
{
    std::scoped_lock lock(m_mutex);
    if (!isActive()) {
        errno = m_failed ? ENOTCONN : EACCES;
        return std::unexpected(Error::Other);
    }

    const QByteArray path = QFile::encodeName(fileName);
    int fd = -1;
    const int id = libseat_open_device(m_seat, path.constData(), &fd);
    const int error = errno;
    // Synchronous operations can read notifications and leave them queued in
    // libseat. Dispatch even if the connection fd is no longer readable.
    scheduleDispatchLocked();
    if (id < 0) {
        errno = error;
        return std::unexpected(error == EBUSY ? Error::EBusy : Error::Other);
    }

    FileDescriptor deviceFd(fd);
    struct stat st;
    if (!deviceFd.isValid() || fstat(fd, &st) < 0 || !S_ISCHR(st.st_mode) || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
        deviceFd = FileDescriptor();
        if (libseat_close_device(m_seat, id) < 0) {
            failLocked("releasing an invalid device", errno);
        }
        errno = EIO;
        return std::unexpected(Error::Other);
    }
    // Multiple opens can share a libseat device id, never a live local fd.
    m_devices.emplace(fd, Device{id, std::move(deviceFd)});
    return fd;
}

void LibseatSession::closeRestricted(int fd)
{
    std::scoped_lock lock(m_mutex);
    const auto device = m_devices.find(fd);
    if (device == m_devices.end()) {
        qCWarning(KWIN_CORE) << "Attempt to close an untracked libseat device fd" << fd;
        return;
    }
    const int id = device->second.id;
    m_devices.erase(device);
    if (!m_failed) {
        if (libseat_close_device(m_seat, id) < 0) {
            failLocked("closing a device", errno);
        } else {
            scheduleDispatchLocked();
        }
    }
}

void LibseatSession::switchTo(uint vt)
{
    std::scoped_lock lock(m_mutex);
    if (m_vt && vt >= 1 && vt <= 63 && isActive()) {
        if (libseat_switch_session(m_seat, vt) < 0) {
            qCWarning(KWIN_CORE) << "libseat VT switch request failed:" << strerror(errno);
        }
        scheduleDispatchLocked();
    }
}

void LibseatSession::scheduleDispatchLocked()
{
    if (!m_dispatchScheduled && !m_failed) {
        m_dispatchScheduled = true;
        QMetaObject::invokeMethod(this, &LibseatSession::dispatch, Qt::QueuedConnection);
    }
}

void LibseatSession::dispatch()
{
    std::vector<Event> events;
    {
        std::scoped_lock lock(m_mutex);
        m_dispatchScheduled = false;
        if (m_failed) {
            return;
        }
        // Never deliver a new transition from a nested Qt event loop while
        // the previous transition is still tearing down or opening devices.
        if (m_dispatching) {
            m_dispatchDeferred = true;
            return;
        }
    }
    m_dispatching = true;
    m_notifier->setEnabled(false);
    const auto finish = qScopeGuard([this] {
        m_dispatching = false;
        if (!m_failed) {
            m_notifier->setEnabled(true);
            if (std::exchange(m_dispatchDeferred, false)) {
                std::scoped_lock lock(m_mutex);
                scheduleDispatchLocked();
            }
        }
    });
    {
        std::scoped_lock lock(m_mutex);
        if (m_failed) {
            return;
        }
        if (libseat_dispatch(m_seat, 0) < 0) {
            failLocked("dispatching seat events", errno);
            return;
        }
        events.swap(m_events);
    }

    auto disables = std::ranges::count(events, Event::Disable);
    for (const Event event : events) {
        if (m_failed) {
            return;
        }
        if (event == Event::Enable) {
            bool activated = false;
            {
                std::scoped_lock lock(m_mutex);
                // Ignore a grant that was already superseded by a disable.
                if (!m_failed && disables == 0 && !std::ranges::contains(m_events, Event::Disable)) {
                    m_disablePending = false;
                    activated = !m_active.exchange(true);
                }
            }
            if (activated) {
                Q_EMIT activeChanged(true);
            }
            continue;
        }
        --disables;
        m_active = false;
        // Restricted opens are fenced. This signal returns only after input
        // has suspended on its own thread. activeChanged(false) then tears
        // down DRM synchronously on this thread, joining its commit workers.
        Q_EMIT devicesSuspending();
        Q_EMIT activeChanged(false);

        std::scoped_lock lock(m_mutex);
        if (m_failed) {
            return;
        }
        if (!m_devices.empty()) {
            failLocked("quiescing seat devices", EBUSY);
            return;
        }
        if (libseat_disable_seat(m_seat) < 0) {
            failLocked("acknowledging seat disable", errno);
            return;
        }
        scheduleDispatchLocked();
    }
}

void LibseatSession::failLocked(const char *operation, int error)
{
    if (m_failed.exchange(true)) {
        return;
    }
    qCCritical(KWIN_CORE) << "libseat session lost while" << operation << ':' << strerror(error);
    QMetaObject::invokeMethod(this, [this] {
        m_notifier->setEnabled(false);
        if (m_active.exchange(false)) {
            Q_EMIT devicesSuspending();
            Q_EMIT activeChanged(false);
        }
        QCoreApplication::exit(1);
    }, Qt::QueuedConnection);
}

std::shared_ptr<FileDescriptor> LibseatSession::delaySleep(const QString &reason)
{
    if (auto existing = m_sleepLock.lock()) {
        return existing;
    }
    auto call = QDBusMessage::createMethodCall(loginService, loginPath, managerInterface, QStringLiteral("Inhibit"));
    call.setArguments({QStringLiteral("sleep"), QStringLiteral("compositor"), reason, QStringLiteral("delay")});
    const auto reply = QDBusConnection::systemBus().call(call, QDBus::Block, 2000);
    if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().size() != 1) {
        qCWarning(KWIN_CORE) << "Failed to acquire a sleep delay inhibitor:" << reply.errorMessage();
        return nullptr;
    }
    auto fd = reply.arguments().constFirst().value<QDBusUnixFileDescriptor>();
    if (!fd.isValid()) {
        return nullptr;
    }
    auto inhibitor = std::make_shared<FileDescriptor>(fd.takeFileDescriptor());
    m_sleepLock = inhibitor;
    return inhibitor;
}

void LibseatSession::prepareForSleep(bool sleeping)
{
    if (sleeping) {
        Q_EMIT aboutToSleep();
    } else {
        Q_EMIT awoke();
    }
}

} // namespace KWin

#include "moc_session_libseat.cpp"
