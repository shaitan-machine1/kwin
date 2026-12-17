/*
    SPDX-License-Identifier: GPL-2.0-or-later
*/
#include "core/session_libseat.h"
#include "utils/common.h"

#include <QSignalSpy>
#include <QTest>

#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#include <utility>

extern "C" {
#include <libseat.h>
}

Q_LOGGING_CATEGORY(KWIN_CORE, "kwin_core")

struct libseat {
    const libseat_seat_listener *listener;
    void *data;
    KWin::FileDescriptor readFd;
    KWin::FileDescriptor writeFd;
    std::vector<bool> events;
    int opens = 0;
    int closes = 0;
    int acknowledgments = 0;
    int dispatches = 0;
    bool disableAfterOpen = false;
};

static libseat *s_seat = nullptr;
static bool s_enableDuringOpen = false;
static bool s_refuseOpen = false;
static int s_openAttempts = 0;

libseat *libseat_open_seat(const libseat_seat_listener *listener, void *data)
{
    ++s_openAttempts;
    if (s_refuseOpen) {
        errno = ENOENT;
        return nullptr;
    }
    int pipe[2];
    if (pipe2(pipe, O_NONBLOCK | O_CLOEXEC) < 0) {
        return nullptr;
    }
    s_seat = new libseat{listener, data, KWin::FileDescriptor(pipe[0]), KWin::FileDescriptor(pipe[1]), {}};
    if (s_enableDuringOpen) {
        listener->enable_seat(s_seat, data);
    }
    return s_seat;
}

int libseat_close_seat(libseat *seat)
{
    delete seat;
    s_seat = nullptr;
    return 0;
}

const char *libseat_seat_name(libseat *)
{
    return "seat0";
}

int libseat_get_fd(libseat *seat)
{
    return seat->readFd.get();
}

int libseat_dispatch(libseat *seat, int timeout)
{
    if (timeout != 0) {
        qFatal("Expected nonblocking libseat dispatch");
    }
    ++seat->dispatches;
    char ignored[16];
    if (read(seat->readFd.get(), ignored, sizeof(ignored)) == 0) {
        errno = EPIPE;
        return -1;
    }
    auto events = std::exchange(seat->events, {});
    for (const bool enabled : events) {
        (enabled ? seat->listener->enable_seat : seat->listener->disable_seat)(seat, seat->data);
    }
    return events.size();
}

int libseat_open_device(libseat *seat, const char *path, int *fd)
{
    ++seat->opens;
    if (seat->disableAfterOpen) {
        seat->events.push_back(false); // A synchronous operation consumed the wakeup.
        seat->disableAfterOpen = false;
    }
    *fd = open(path, O_RDONLY);
    return *fd < 0 ? -1 : 42; // Two opens can own separate FDs with the same device ID.
}

int libseat_close_device(libseat *seat, int id)
{
    if (id != 42) {
        qFatal("Closing an unexpected libseat device ID");
    }
    ++seat->closes;
    return 0;
}

int libseat_disable_seat(libseat *seat)
{
    if (seat->opens != seat->closes) {
        qFatal("Acknowledged seat disable with devices still open");
    }
    ++seat->acknowledgments;
    return 0;
}

int libseat_switch_session(libseat *, int)
{
    return 0;
}

class LibseatSessionTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void init()
    {
        qputenv("LIBSEAT_BACKEND", "seatd");
        qputenv("XDG_SEAT", "seat0");
        qputenv("XDG_VTNR", "7");
        s_enableDuringOpen = false;
        s_refuseOpen = false;
        s_openAttempts = 0;
    }

    void refusesFallback()
    {
        qunsetenv("LIBSEAT_BACKEND");
        QVERIFY(!KWin::LibseatSession::create());
        qputenv("LIBSEAT_BACKEND", "builtin");
        QVERIFY(!KWin::LibseatSession::create());
        QCOMPARE(s_openAttempts, 0);

        qputenv("LIBSEAT_BACKEND", "seatd");
        s_refuseOpen = true;
        QVERIFY(!KWin::LibseatSession::create());
        QCOMPARE(s_openAttempts, 1);
    }

    void lateEnableAndDeviceOwnership()
    {
        const auto session = KWin::LibseatSession::create();
        QVERIFY(session);
        QVERIFY(!session->isActive());
        QCOMPARE(session->terminal(), 7u);
        QTRY_VERIFY(s_seat->dispatches > 0);
        QVERIFY(!session->isActive());
        QVERIFY(!session->openRestricted(QStringLiteral("/dev/null")));
        QCOMPARE(s_seat->opens, 0);

        s_seat->events.push_back(true);
        QCOMPARE(write(s_seat->writeFd.get(), "1", 1), 1);
        QTRY_VERIFY(session->isActive());

        const auto first = session->openRestricted(QStringLiteral("/dev/null"));
        QVERIFY(first);
        s_seat->disableAfterOpen = true;
        const auto second = session->openRestricted(QStringLiteral("/dev/null"));
        QVERIFY(second);
        QVERIFY(*first != *second);
        QCOMPARE(fcntl(*first, F_GETFD), FD_CLOEXEC);
        QCOMPARE(fcntl(*second, F_GETFD), FD_CLOEXEC);

        connect(session.get(), &KWin::Session::devicesSuspending, this, [&] {
            QVERIFY(!session->isActive());
            QCOMPARE(s_seat->acknowledgments, 0);
            QVERIFY(!session->openRestricted(QStringLiteral("/dev/null")));
            session->closeRestricted(*first);
            QCOMPARE(fcntl(*first, F_GETFD), -1);
            QVERIFY(fcntl(*second, F_GETFD) >= 0);
        });
        connect(session.get(), &KWin::Session::activeChanged, this, [&](bool active) {
            if (!active) {
                QCOMPARE(s_seat->acknowledgments, 0);
                QCOMPARE(s_seat->closes, 1);
                session->closeRestricted(*second);
            }
        });
        QTRY_COMPARE(s_seat->acknowledgments, 1);
        QCOMPARE(s_seat->closes, 2);
        QVERIFY(!session->isActive());

        s_seat->events.push_back(true);
        QCOMPARE(write(s_seat->writeFd.get(), "1", 1), 1);
        QTRY_VERIFY(session->isActive());
        const auto reopened = session->openRestricted(QStringLiteral("/dev/null"));
        QVERIFY(reopened);
        session->closeRestricted(*reopened);
        QCOMPARE(s_seat->closes, 3);
    }

    void skipsSupersededEnable()
    {
        const auto session = KWin::LibseatSession::create();
        QVERIFY(session);
        QSignalSpy activity(session.get(), &KWin::Session::activeChanged);
        s_seat->events = {true, false};
        QCOMPARE(write(s_seat->writeFd.get(), "1", 1), 1);
        QTRY_COMPARE(s_seat->acknowledgments, 1);
        QVERIFY(!session->isActive());
        for (const auto &change : activity) {
            QCOMPARE(change.front().toBool(), false);
        }
    }

    void terminalTransportLoss()
    {
        s_enableDuringOpen = true;
        const auto session = KWin::LibseatSession::create();
        QVERIFY(session);
        QTRY_VERIFY(session->isActive());
        QSignalSpy activity(session.get(), &KWin::Session::activeChanged);
        s_seat->writeFd.reset();
        QTRY_COMPARE(activity.size(), 1);
        QCOMPARE(activity.front().front().toBool(), false);
        QVERIFY(!session->isActive());
        QVERIFY(!session->openRestricted(QStringLiteral("/dev/null")));
        const int dispatches = s_seat->dispatches;
        QTest::qWait(50);
        QCOMPARE(s_seat->dispatches, dispatches);
        QCOMPARE(s_openAttempts, 1);
    }
};

QTEST_GUILESS_MAIN(LibseatSessionTest)
#include "test_libseat_session.moc"
