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
#include <QScopedValueRollback>

#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

extern "C" {
#include <libseat.h>
}

namespace KWin
{

static const auto loginName = QStringLiteral("org.freedesktop.login1");
static const auto loginPath = QStringLiteral("/org/freedesktop/login1");
static const auto managerInterface = QStringLiteral("org.freedesktop.login1.Manager");

std::unique_ptr<Session> LibseatSession::create()
{
    bool valid = false;
    const int inherited = qEnvironmentVariableIntValue("SEATD_FD", &valid);
    if (!valid || inherited < 3 || qgetenv("LIBSEAT_BACKEND") != "seatd") {
        qCCritical(KWIN_CORE) << "Managed session requires SEATD_FD and LIBSEAT_BACKEND=seatd";
        return nullptr;
    }
    const auto session = new LibseatSession;
    std::unique_ptr<Session> owner(session);
    static const libseat_seat_listener listener = {
        .enable_seat = [](libseat *, void *data) { static_cast<LibseatSession *>(data)->m_events.push_back(true); },
        .disable_seat = [](libseat *, void *data) { static_cast<LibseatSession *>(data)->m_events.push_back(false); },
    };
    session->m_seat = libseat_open_seat(&listener, session);
    if (!session->m_seat) {
        qCCritical(KWIN_CORE) << "Could not open managed libseat stream:" << strerror(errno);
        return nullptr;
    }
    session->m_name = QString::fromUtf8(libseat_seat_name(session->m_seat));
    const int fd = libseat_get_fd(session->m_seat);
    if (fd != inherited || session->m_name.isEmpty() || qEnvironmentVariableIsSet("SEATD_FD")) {
        qCCritical(KWIN_CORE) << "libseat did not adopt the managed stream";
        return nullptr;
    }
    const int vt = qEnvironmentVariableIntValue("XDG_VTNR");
    session->m_vt = vt >= 1 && vt <= 63 ? vt : 0;
    session->m_notifier = std::make_unique<QSocketNotifier>(fd, QSocketNotifier::Read);
    connect(session->m_notifier.get(), &QSocketNotifier::activated, session, &LibseatSession::dispatch);
    // libseat_open_seat can have buffered an initial enable without leaving
    // the socket readable. Do not wait for activation before starting KWin.
    QMetaObject::invokeMethod(session, &LibseatSession::dispatch, Qt::QueuedConnection);
    QDBusConnection::systemBus().connect(loginName, loginPath, managerInterface,
                                         QStringLiteral("PrepareForSleep"), session, SLOT(prepareForSleep(bool)));
    return owner;
}

LibseatSession::~LibseatSession()
{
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
    return m_active;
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
    if (!m_active || m_failed) {
        errno = EACCES;
        return std::unexpected(Error::Other);
    }
    const QByteArray path = QFile::encodeName(fileName);
    int fd = -1;
    const int id = libseat_open_device(m_seat, path.constData(), &fd);
    if (id < 0) {
        const int error = errno;
        if (error == ENOTCONN || error == EPIPE || error == ECONNRESET || error == EBADMSG) {
            failLocked("open device");
        }
        errno = error;
        // Do not retry EBUSY with sleeps in the DRM thread. A later udev or
        // activation event will rescan available devices.
        return std::unexpected(Error::Other);
    }
    FileDescriptor owned(fd);
    struct stat st;
    if (!owned.isValid() || fstat(fd, &st) != 0 || !S_ISCHR(st.st_mode) || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
        if (libseat_close_device(m_seat, id) < 0) {
            failLocked("release invalid device");
        }
        errno = EIO;
        return std::unexpected(Error::Other);
    }
    const bool fresh = m_devices.try_emplace(fd, Device{id, std::move(owned)}).second;
    Q_ASSERT(fresh);
    return fd;
}

void LibseatSession::closeRestricted(int fd)
{
    std::scoped_lock lock(m_mutex);
    const auto it = m_devices.find(fd);
    if (it == m_devices.end()) {
        qCCritical(KWIN_CORE) << "Untracked managed device FD" << fd;
        failLocked("close untracked device");
        return;
    }
    const int id = it->second.id;
    m_devices.erase(it);
    if (!m_failed && libseat_close_device(m_seat, id) < 0) {
        failLocked("close device");
    }
}

void LibseatSession::switchTo(uint vt)
{
    std::scoped_lock lock(m_mutex);
    if (m_vt && vt >= 1 && vt <= 63 && m_active && !m_failed && libseat_switch_session(m_seat, vt) < 0) {
        qCWarning(KWIN_CORE) << "Managed VT switch failed:" << strerror(errno);
    }
}

void LibseatSession::failLocked(const char *operation)
{
    if (m_failed.exchange(true)) {
        return;
    }
    qCCritical(KWIN_CORE) << "Managed seat failed during" << operation << ":" << strerror(errno);
    QMetaObject::invokeMethod(this, [this] {
        m_notifier->setEnabled(false);
        m_active = false;
        Q_EMIT devicesSuspending();
        Q_EMIT activeChanged(false);
        QCoreApplication::exit(1);
    }, Qt::QueuedConnection);
}

void LibseatSession::dispatch()
{
    if (m_dispatching) {
        return;
    }
    const QScopedValueRollback guard(m_dispatching, true);
    std::vector<bool> events;
    {
        std::scoped_lock lock(m_mutex);
        if (m_failed) {
            return;
        }
        if (libseat_dispatch(m_seat, 0) < 0) {
            failLocked("dispatch");
            return;
        }
        events.swap(m_events);
    }
    for (bool enable : events) {
        if (m_failed) {
            return;
        }
        const bool wasActive = m_active.exchange(enable);
        if (enable) {
            if (!wasActive) {
                Q_EMIT activeChanged(true);
            }
        } else {
            // Input closes its old generation synchronously on its thread.
            // DRM removes outputs and joins KMS workers on this thread.
            Q_EMIT devicesSuspending();
            Q_EMIT activeChanged(false);
            std::scoped_lock lock(m_mutex);
            if (!m_failed && (!m_devices.empty() || libseat_disable_seat(m_seat) < 0)) {
                failLocked("disable barrier");
            }
        }
    }
}

std::shared_ptr<FileDescriptor> LibseatSession::delaySleep(const QString &reason)
{
    if (auto existing = m_sleepLock.lock()) {
        return existing;
    }
    auto call = QDBusMessage::createMethodCall(loginName, loginPath, managerInterface, QStringLiteral("Inhibit"));
    call.setArguments({QStringLiteral("sleep"), QStringLiteral("compositor"), reason, QStringLiteral("delay")});
    const auto reply = QDBusConnection::systemBus().call(call, QDBus::Block, 2000);
    if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().size() != 1) {
        qCWarning(KWIN_CORE) << "Failed to delay sleep:" << reply.errorMessage();
        return nullptr;
    }
    auto fd = reply.arguments().constFirst().value<QDBusUnixFileDescriptor>();
    if (!fd.isValid()) {
        return nullptr;
    }
    auto lock = std::make_shared<FileDescriptor>(fd.takeFileDescriptor());
    m_sleepLock = lock;
    return lock;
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
