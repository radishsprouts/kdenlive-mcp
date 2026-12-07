/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "relaytoken.h"

#include <QDir>
#include <QFile>
#include <QRandomGenerator>
#include <QRegularExpression>

#ifdef Q_OS_WIN
// clang-format off
#include <windows.h>
#include <aclapi.h>
// clang-format on
#endif

namespace AiControl::RelayToken {

QString generate()
{
    QByteArray bytes(32, Qt::Uninitialized);
    quint32 *words = reinterpret_cast<quint32 *>(bytes.data());
    // OS の乱数源（QRandomGenerator::system）から取る
    QRandomGenerator::system()->fillRange(words, 8);
    return QString::fromLatin1(bytes.toHex());
}

QString defaultDir()
{
    const QString overridden = qEnvironmentVariable("KDENLIVE_AI_TOKEN_DIR");
    if (!overridden.trimmed().isEmpty()) {
        return QDir::cleanPath(overridden.trimmed());
    }
    return QDir::cleanPath(QDir::homePath() + QStringLiteral("/.mcp-debugbridge/tokens"));
}

QString fileName(const QString &appName, int port)
{
    static const QRegularExpression valid(QStringLiteral("^[A-Za-z0-9_-]{1,32}$"));
    if (!valid.match(appName).hasMatch()) {
        return QString();
    }
    return QStringLiteral("app-%1-%2.token").arg(appName).arg(port);
}

/** ファイルの権限を、今のユーザーだけにする。絞れなければ false */
static bool restrictToOwner(const QString &path)
{
#ifdef Q_OS_WIN
    HANDLE processToken = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &processToken)) {
        return false;
    }
    DWORD needed = 0;
    GetTokenInformation(processToken, TokenUser, nullptr, 0, &needed);
    if (needed == 0) {
        CloseHandle(processToken);
        return false;
    }
    QByteArray buffer(int(needed), Qt::Uninitialized);
    const BOOL got = GetTokenInformation(processToken, TokenUser, buffer.data(), needed, &needed);
    CloseHandle(processToken);
    if (!got) {
        return false;
    }
    const TOKEN_USER *user = reinterpret_cast<const TOKEN_USER *>(buffer.constData());

    EXPLICIT_ACCESS_W access;
    ZeroMemory(&access, sizeof(access));
    access.grfAccessPermissions = FILE_ALL_ACCESS;
    access.grfAccessMode = SET_ACCESS;
    access.grfInheritance = NO_INHERITANCE;
    access.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    access.Trustee.TrusteeType = TRUSTEE_IS_USER;
    access.Trustee.ptstrName = reinterpret_cast<LPWSTR>(user->User.Sid);

    PACL acl = nullptr;
    if (SetEntriesInAclW(1, &access, nullptr, &acl) != ERROR_SUCCESS) {
        return false;
    }
    std::wstring wide = QDir::toNativeSeparators(path).toStdWString();
    // 継承を切り（PROTECTED）、所有者の1件だけの ACL にする
    const DWORD result =
        SetNamedSecurityInfoW(wide.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr, acl, nullptr);
    LocalFree(acl);
    return result == ERROR_SUCCESS;
#else
    return QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
#endif
}

bool write(const QString &dir, const QString &appName, int port, const QString &token, QString *error)
{
    auto fail = [error](const QString &message) {
        if (error) {
            *error = message;
        }
        return false;
    };
    const QString name = fileName(appName, port);
    if (name.isEmpty()) {
        return fail(QStringLiteral("アプリの名前は英数字・_・- の32字までです"));
    }
    if (token.isEmpty()) {
        return fail(QStringLiteral("トークンが空です"));
    }
    if (!QDir().mkpath(dir)) {
        return fail(QStringLiteral("トークンの置き場所を作れません: %1").arg(dir));
    }
    const QString destination = QDir(dir).absoluteFilePath(name);
    const QString temporary = destination + QStringLiteral(".tmp");
    QFile::remove(temporary);

    // 空の一時ファイルを作り、権限を所有者だけに絞ってから中身を書く（広い権限のまま値がディスクに載る瞬間を作らない）
    {
        QFile file(temporary);
        if (!file.open(QIODevice::WriteOnly)) {
            return fail(QStringLiteral("トークンのファイルを作れません: %1").arg(temporary));
        }
    }
    if (!restrictToOwner(temporary)) {
        QFile::remove(temporary);
        return fail(QStringLiteral("トークンのファイルを所有者だけに絞れませんでした: %1").arg(temporary));
    }
    {
        QFile file(temporary);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            QFile::remove(temporary);
            return fail(QStringLiteral("トークンのファイルへ書けません: %1").arg(temporary));
        }
        const QByteArray bytes = token.toUtf8();
        if (file.write(bytes) != bytes.size()) {
            file.close();
            QFile::remove(temporary);
            return fail(QStringLiteral("トークンのファイルへ書き切れませんでした: %1").arg(temporary));
        }
    }
    QFile::remove(destination);
    if (!QFile::rename(temporary, destination)) {
        QFile::remove(temporary);
        return fail(QStringLiteral("トークンのファイルを置き換えられません: %1").arg(destination));
    }
    return true;
}

void remove(const QString &dir, const QString &appName, int port)
{
    const QString name = fileName(appName, port);
    if (!name.isEmpty()) {
        QFile::remove(QDir(dir).absoluteFilePath(name));
    }
}

} // namespace AiControl::RelayToken
