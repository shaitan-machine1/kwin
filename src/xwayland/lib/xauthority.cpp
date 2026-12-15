/*
    KWin - the KDE window manager
    This file is part of the KDE project.

    SPDX-FileCopyrightText: 2020 Vlad Zahorodnii <vlad.zahorodnii@kde.org>
    SPDX-FileCopyrightText: 2021 David Edmundson <davidedmundson@kde.org>

    SPDX-License-Identifier: GPL-2.0-or-later
*/

#include "xauthority.h"

#include <cstdio>

#include <QDataStream>
#include <QDir>
#include <QFileInfo>
#include <QList>
#include <QRandomGenerator>
#include <QStandardPaths>
#include <QSysInfo>
#include <QTemporaryFile>

static void writeXauthorityEntry(QDataStream &stream, quint16 family,
                                 const QByteArray &address, const QByteArray &display,
                                 const QByteArray &name, const QByteArray &cookie)
{
    stream << quint16(family);

    auto writeArray = [&stream](const QByteArray &str) {
        stream << quint16(str.size());
        stream.writeRawData(str.constData(), str.size());
    };

    writeArray(address);
    writeArray(display);
    writeArray(name);
    writeArray(cookie);
}

static QByteArray generateXauthorityCookie()
{
    QByteArray cookie;
    cookie.resize(16); // Cookie must be 128bits

    QRandomGenerator *generator = QRandomGenerator::system();
    for (int i = 0; i < cookie.size(); ++i) {
        cookie[i] = uint8_t(generator->bounded(256));
    }
    return cookie;
}

static bool writeXauthorityFile(const QList<int> &displays, QTemporaryFile *authorityFile)
{
    if (!authorityFile->open()) {
        return false;
    }

    const QByteArray hostname = QSysInfo::machineHostName().toUtf8();
    const QByteArray name = QByteArrayLiteral("MIT-MAGIC-COOKIE-1");
    const QByteArray cookie = generateXauthorityCookie();

    QDataStream stream(authorityFile);
    stream.setByteOrder(QDataStream::BigEndian);

    for (const int display : displays) {
        const QByteArray displayName = QByteArray::number(display);

        // Use the same cookie for every display Xwayland exposes during startup.
        writeXauthorityEntry(stream, 256 /* FamilyLocal */, hostname, displayName, name, cookie);
        writeXauthorityEntry(stream, 65535 /* FamilyWild */, QByteArray{}, displayName, name, cookie);
    }

    if (stream.status() != QDataStream::Ok || !authorityFile->flush()) {
        authorityFile->remove();
        return false;
    }

    return true;
}

bool generateXauthorityFile(const QList<int> &displays, QTemporaryFile *authorityFile)
{
    const QString runtimeDirectory = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    authorityFile->setFileTemplate(runtimeDirectory + QStringLiteral("/xauth_XXXXXX"));
    return writeXauthorityFile(displays, authorityFile);
}

bool installXauthorityFile(const QList<int> &displays, const QString &path)
{
    const QString runtime = QFile::decodeName(qgetenv("XDG_RUNTIME_DIR"));
    const QString name = QFileInfo(path).fileName();
    if (!QDir::isAbsolutePath(runtime) || name.isEmpty() || name == QStringLiteral(".") || name == QStringLiteral("..")
        || path != runtime + QLatin1Char('/') + name) {
        return false;
    }

    QTemporaryFile authorityFile(runtime + QStringLiteral("/xauth_XXXXXX"));
    if (!writeXauthorityFile(displays, &authorityFile)) {
        return false;
    }
    const auto temporaryPath = QFile::encodeName(authorityFile.fileName());
    authorityFile.close();
    // Replace the previous generation atomically. POSIX rename replaces a
    // symlink itself, rather than writing through it to another file.
    return std::rename(temporaryPath.constData(), QFile::encodeName(path).constData()) == 0;
}
