/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "externaltools.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QStandardPaths>
#include <QStringList>

namespace AiControl {
namespace ExternalTools {
namespace {

QString fromEnv(const char *name)
{
    return QDir::fromNativeSeparators(qEnvironmentVariable(name).trimmed());
}

/** 配布物に同梱した物の場所（<インストール先>/bin/kdenlive.exe から見た <インストール先>/mcp） */
QString bundled(const QString &relative)
{
    return QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../mcp/") + relative);
}

/** 利用者が自分で置く物の場所。更新・アンインストールで消えない */
QString userData(const QString &relative)
{
    return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + QStringLiteral("/Kdenlive-MCP/") + relative;
}

/** 最初に見つかった物。無ければ fallback */
QString firstExisting(const QStringList &candidates, const QString &fallback)
{
    for (const QString &path : candidates) {
        if (QFileInfo::exists(path)) {
            return path;
        }
    }
    return fallback;
}

} // namespace

QString whisperCli()
{
    const QString env = fromEnv("KDENLIVE_AI_WHISPER_CLI");
    if (!env.isEmpty()) {
        return env;
    }
    const QString user = userData(QStringLiteral("whisper/whisper-cli.exe"));
    return firstExisting({bundled(QStringLiteral("whisper/whisper-cli.exe"))}, user);
}

QString whisperModel()
{
    const QString env = fromEnv("KDENLIVE_AI_WHISPER_MODEL");
    if (!env.isEmpty()) {
        return env;
    }
    return userData(QStringLiteral("whisper/ggml-large-v3-turbo.bin"));
}

QString voicevoxEngine()
{
    const QString env = fromEnv("KDENLIVE_AI_VOICEVOX_ENGINE");
    if (!env.isEmpty()) {
        // フォルダを渡された時は、その中の run.exe を使う
        return QFileInfo(env).isDir() ? QFileInfo(env).absoluteFilePath() + QStringLiteral("/run.exe") : env;
    }
    // 全員用と利用者ごとのインストール先。新しいバージョンはエンジンが vv-engine の中にある
    const QString machine = QStringLiteral("C:/Program Files/VOICEVOX");
    const QString perUser = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + QStringLiteral("/Programs/VOICEVOX");
    const QString standard = machine + QStringLiteral("/run.exe");
    return firstExisting(
        {standard, machine + QStringLiteral("/vv-engine/run.exe"), perUser + QStringLiteral("/run.exe"), perUser + QStringLiteral("/vv-engine/run.exe")},
        standard);
}

QString voicevoxCharacters()
{
    const QString env = fromEnv("KDENLIVE_AI_VOICEVOX_CHARACTERS");
    if (!env.isEmpty()) {
        return env;
    }
    return bundled(QStringLiteral("voicevox-characters.md"));
}

} // namespace ExternalTools
} // namespace AiControl
