/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

/** @file
 * プロジェクト系のツール:
 * action_list / action_trigger / project_set_profile / project_set_proxy / project_notes /
 * sequence_create / sequence_list / sequence_open
 */

#include "toolhelpers.h"

#include "bin/bin.h"
#include "bin/clipcreator.hpp"
#include "bin/projectclip.h"
#include "bin/projectitemmodel.h"
#include "doc/docundostack.hpp"
#include "doc/kdenlivedoc.h"
#include "jobs/taskmanager.h"
#include "kdenlivesettings.h"
#include "macros.hpp"
#include "mainwindow.h"
#include "profiles/profilemodel.hpp"
#include "profiles/profilerepository.hpp"
#include "timeline2/model/timelinefunctions.hpp"
#include "timeline2/view/timelinecontroller.h"
#include "timeline2/view/timelinewidget.h"
#include "undohelper.hpp"

#include <KActionCategory>
#include <KActionCollection>
#include <QAction>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QMetaObject>
#include <QPointer>
#include <QSet>
#include <QTextDocumentFragment>
#include <QThread>
#include <QUuid>

namespace AiControl {

bool mediaJobsRunning()
{
    if (!pCore || !pCore->projectItemModel()) {
        return false;
    }
    for (const QString &id : pCore->projectItemModel()->getAllClipIds()) {
        if (pCore->taskManager.hasPendingJob(ObjectId(KdenliveObjectType::BinClip, id.toInt(), QUuid()))) {
            return true;
        }
    }
    return false;
}

namespace {
struct MediaJobKind
{
    AbstractTask::JOBTYPE type;
    const char *label;
    bool recreatable; // 止めても、必要になった時に作り直される（サムネイル・波形・キャッシュ）
};

const QList<MediaJobKind> &mediaJobKinds()
{
    static const QList<MediaJobKind> kinds = {
        {AbstractTask::PROXYJOB, "プロキシの作成", false},
        {AbstractTask::CUTJOB, "切り出し", false},
        {AbstractTask::STABILIZEJOB, "手ぶれ補正の解析", false},
        {AbstractTask::TRANSCODEJOB, "変換", false},
        {AbstractTask::FILTERCLIPJOB, "クリップの解析（エフェクト）", false},
        {AbstractTask::THUMBJOB, "サムネイルの作成", true},
        {AbstractTask::ANALYSECLIPJOB, "クリップの解析", false},
        {AbstractTask::LOADJOB, "素材の読み込み", false},
        {AbstractTask::AUDIOTHUMBJOB, "音の波形の作成", true},
        {AbstractTask::SPEEDJOB, "速度変更", false},
        {AbstractTask::CACHEJOB, "キャッシュの作成", true},
        {AbstractTask::MASKJOB, "マスクの作成", false},
        {AbstractTask::MELTJOB, "melt の処理", false},
    };
    return kinds;
}
} // namespace

QJsonArray runningJobsJson(bool *onlyRecreatable)
{
    QJsonArray jobs;
    bool recreatableOnly = true;
    auto addSimple = [&](const QString &kind, const QString &label, const QString &how, bool wait) {
        QJsonObject o;
        o.insert(QStringLiteral("kind"), kind);
        o.insert(QStringLiteral("label"), label);
        o.insert(wait ? QStringLiteral("wait_with") : QStringLiteral("abort_with"), how);
        o.insert(QStringLiteral("recreatable"), false);
        jobs.append(o);
        recreatableOnly = false;
    };
    if (renderJobsRunning()) {
        addSimple(QStringLiteral("render"), QStringLiteral("書き出し"), QStringLiteral("render_wait で待つか render_abort で止める"), true);
    }
    if (analysisJobsRunning()) {
        addSimple(QStringLiteral("analysis"), QStringLiteral("解析・文字起こし"), QStringLiteral("analysis_wait で待つか analysis_abort で止める"), true);
    }
    if (ttsJobsRunning()) {
        addSimple(QStringLiteral("tts"), QStringLiteral("VOICEVOX の読み上げ"), QStringLiteral("tts_wait で待つ"), true);
    }
    if (frameJobsRunning()) {
        addSimple(QStringLiteral("frame_render"), QStringLiteral("フレームの描画（frame_preview・contact_sheet）"), QStringLiteral("数秒で終わる"), true);
    }
    if (pCore && pCore->projectItemModel()) {
        const QStringList ids = [&] {
            QStringList l;
            for (const QString &id : pCore->projectItemModel()->getAllClipIds()) {
                l << id;
            }
            return l;
        }();
        for (const QString &id : ids) {
            const ObjectId owner(KdenliveObjectType::BinClip, id.toInt(), QUuid());
            if (!pCore->taskManager.hasPendingJob(owner)) {
                continue;
            }
            auto clip = pCore->projectItemModel()->getClipByBinID(id);
            const QString name = clip ? clip->clipName() : id;
            bool found = false;
            for (const MediaJobKind &k : mediaJobKinds()) {
                if (!pCore->taskManager.hasPendingJob(owner, k.type)) {
                    continue;
                }
                found = true;
                QJsonObject o;
                o.insert(QStringLiteral("kind"), QString::fromLatin1("media_job"));
                o.insert(QStringLiteral("label"), QString::fromUtf8(k.label));
                o.insert(QStringLiteral("target"), name);
                o.insert(QStringLiteral("bin_id"), id);
                o.insert(QStringLiteral("wait_with"), QStringLiteral("media_job_wait で待つ"));
                o.insert(QStringLiteral("recreatable"), k.recreatable);
                jobs.append(o);
                if (!k.recreatable) {
                    recreatableOnly = false;
                }
            }
            if (!found) {
                // 種類を特定できない（止まりかけのジョブ）。待てば消えるので、作り直せるものとは扱わない
                QJsonObject o;
                o.insert(QStringLiteral("kind"), QStringLiteral("media_job"));
                o.insert(QStringLiteral("label"), QStringLiteral("素材のジョブ（終わりかけ）"));
                o.insert(QStringLiteral("target"), name);
                o.insert(QStringLiteral("bin_id"), id);
                o.insert(QStringLiteral("wait_with"), QStringLiteral("media_job_wait で待つ"));
                o.insert(QStringLiteral("recreatable"), false);
                jobs.append(o);
                recreatableOnly = false;
            }
        }
    }
    if (onlyRecreatable) {
        *onlyRecreatable = recreatableOnly;
    }
    return jobs;
}

QString runningJobsText(const QJsonArray &jobs)
{
    QStringList parts;
    for (const QJsonValue &v : jobs) {
        const QJsonObject o = v.toObject();
        QString text = o.value(QStringLiteral("label")).toString();
        if (!o.value(QStringLiteral("target")).toString().isEmpty()) {
            text += QStringLiteral("（%1）").arg(o.value(QStringLiteral("target")).toString());
        }
        const QString how = o.value(QStringLiteral("wait_with")).toString(o.value(QStringLiteral("abort_with")).toString());
        if (!how.isEmpty()) {
            text += QStringLiteral("［%1］").arg(how);
        }
        parts << text;
    }
    return parts.join(QStringLiteral("、"));
}

int stopRecreatableMediaJobs()
{
    int stopped = 0;
    if (!pCore || !pCore->projectItemModel()) {
        return 0;
    }
    for (const QString &id : pCore->projectItemModel()->getAllClipIds()) {
        const ObjectId owner(KdenliveObjectType::BinClip, id.toInt(), QUuid());
        for (const MediaJobKind &k : mediaJobKinds()) {
            if (k.recreatable && pCore->taskManager.hasPendingJob(owner, k.type)) {
                pCore->taskManager.discardJobs(owner, k.type);
                ++stopped;
            }
        }
    }
    return stopped;
}

/** 素材の読み込みなどのジョブが全部終わるまで、イベントを回しながら待つ。
 *  プロファイルの変更はジョブを全部止めるが、読み込み中のジョブは画面のスレッドの応答を待っているので、
 *  ここで待たずに止めようとすると固まる（TaskManager::slotCancelJobs が実行中のジョブの終わりを待つため） */
bool waitTasksIdle(int ms)
{
    QElapsedTimer timer;
    timer.start();
    for (;;) {
        if (!mediaJobsRunning()) {
            return true;
        }
        if (timer.elapsed() > ms) {
            return false;
        }
        QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents, 50);
        QThread::msleep(20);
    }
}

namespace {

using namespace H;

// ---- action_list / action_trigger ----

/**
 * action_trigger が実行を断る操作（作業を失う操作だけを止める）。
 * 未保存の変更を捨てうる・ファイルを消しうる・取り消せなくなる・設定を初期化するもの。
 * 名前は mainwindow.cpp / projectmanager.cpp の addAction と、KStandardAction の標準名による。
 */
const QSet<QString> &blockedActions()
{
    static const QSet<QString> blocked = {
        QStringLiteral("file_quit"),          // アプリの終了（app_quit を使う）
        QStringLiteral("file_new"),           // 新規（未保存の変更を捨てうる。project_new を使う）
        QStringLiteral("file_open"),          // 開く（同上。project_open を使う）
        QStringLiteral("file_open_recent"),   // 最近のファイルを開く（同上）
        QStringLiteral("file_revert"),        // 保存した版へ戻す（変更を捨てる）
        QStringLiteral("open_backup"),        // バックアップから戻す
        QStringLiteral("project_clean"),      // 使っていない素材をビンから消す（まとめて消える）
        QStringLiteral("clear_undo_history"), // 元に戻す履歴を消す
        QStringLiteral("reset_config"),       // 設定の初期化（アプリを再起動する）
    };
    return blocked;
}

QString plainText(QString text)
{
    text.remove(QLatin1Char('&'));
    return text.trimmed();
}

QString categoryOf(QAction *action)
{
    if (auto *category = qobject_cast<KActionCategory *>(action->parent())) {
        return category->text();
    }
    return QString();
}

QJsonObject actionJson(QAction *action)
{
    QJsonObject o;
    const QString name = action->objectName();
    const QString text = plainText(action->text());
    o.insert(QStringLiteral("name"), name);
    o.insert(QStringLiteral("text"), text);
    o.insert(QStringLiteral("category"), categoryOf(action));
    o.insert(QStringLiteral("enabled"), action->isEnabled());
    if (action->isCheckable()) {
        o.insert(QStringLiteral("checked"), action->isChecked());
    }
    const QString shortcut = action->shortcut().toString();
    if (!shortcut.isEmpty()) {
        o.insert(QStringLiteral("shortcut"), shortcut);
    }
    // 表示名が「…」で終わる操作は、慣習としてダイアログを開く。それ以外は、開くかどうか分からない（unknown）
    const bool ellipsis = text.endsWith(QStringLiteral("…")) || text.endsWith(QStringLiteral("..."));
    o.insert(QStringLiteral("opens_dialog"), ellipsis ? QStringLiteral("likely") : QStringLiteral("unknown"));
    o.insert(QStringLiteral("blocked"), blockedActions().contains(name));
    return o;
}

ToolResult actionList(const QJsonObject &args)
{
    auto *collection = pCore->window() ? pCore->window()->actionCollection() : nullptr;
    if (!collection) {
        return ToolResult::fail(Code::NotReady, QStringLiteral("アプリの画面がまだ作られていません"));
    }
    const QString filter = argString(args, QStringLiteral("filter")).trimmed();
    const bool onlyEnabled = argBool(args, QStringLiteral("only_enabled"), false);
    const int limit = qBound(1, argInt(args, QStringLiteral("limit"), 100), 1000);
    const int offset = qMax(0, argInt(args, QStringLiteral("offset"), 0));
    QList<QAction *> actions = collection->actions();
    std::sort(actions.begin(), actions.end(), [](QAction *a, QAction *b) { return a->objectName() < b->objectName(); });
    QJsonArray list;
    int matched = 0;
    for (QAction *action : std::as_const(actions)) {
        if (action->objectName().isEmpty()) {
            continue;
        }
        if (onlyEnabled && !action->isEnabled()) {
            continue;
        }
        if (!filter.isEmpty() && !action->objectName().contains(filter, Qt::CaseInsensitive) &&
            !plainText(action->text()).contains(filter, Qt::CaseInsensitive) && !categoryOf(action).contains(filter, Qt::CaseInsensitive)) {
            continue;
        }
        if (matched++ < offset) {
            continue;
        }
        if (list.size() < limit) {
            list.append(actionJson(action));
        }
    }
    QJsonObject data;
    data.insert(QStringLiteral("actions"), list);
    data.insert(QStringLiteral("total"), matched);
    data.insert(QStringLiteral("returned"), list.size());
    return ToolResult::ok(data, QStringLiteral("%1 件中 %2 件を返しました").arg(matched).arg(list.size()));
}

ToolResult actionTrigger(const QJsonObject &args)
{
    const QString name = argString(args, QStringLiteral("name"));
    auto *collection = pCore->window() ? pCore->window()->actionCollection() : nullptr;
    if (name.isEmpty() || !collection) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("name（action_list の name）を指定してください"));
    }
    QAction *action = collection->action(name);
    if (!action) {
        return ToolResult::fail(Code::NotFound, QStringLiteral("name=%1 の操作がありません。action_list（filter で絞れます）で確かめてください").arg(name));
    }
    if (blockedActions().contains(name)) {
        return ToolResult::fail(Code::Failed, QStringLiteral("「%1」（%2）は、未保存の変更やファイルを失いうる操作なので action_trigger では実行しません。"
                                                             "終了・新規・開くは app_quit・project_new・project_open（未保存の守りがあります）を使ってください")
                                                  .arg(plainText(action->text()), name));
    }
    if (!action->isEnabled()) {
        return ToolResult::fail(
            Code::Failed,
            QStringLiteral("「%1」は今は使えない状態です（対象が選ばれていない、プロジェクトが開かれていない等）").arg(plainText(action->text())));
    }
    QJsonObject data;
    data.insert(QStringLiteral("name"), name);
    if (action->isCheckable() && hasKey(args, QStringLiteral("checked"))) {
        const bool want = argBool(args, QStringLiteral("checked"), false);
        if (action->isChecked() == want) {
            data.insert(QStringLiteral("checked"), want);
            return ToolResult::ok(data, QStringLiteral("すでにその状態です（何もしませんでした）"));
        }
    }
    auto stack = pCore->undoStack();
    const int before = stack->index();
    action->trigger();
    data.insert(QStringLiteral("undo_index_before"), before);
    data.insert(QStringLiteral("undo_index_after"), stack->index());
    if (action->isCheckable()) {
        data.insert(QStringLiteral("checked"), action->isChecked());
    }
    return ToolResult::ok(data, QStringLiteral("「%1」を実行しました").arg(plainText(action->text())));
}

// ---- project_set_profile ----

QString findProfilePath(int width, int height, double fps)
{
    auto &repo = ProfileRepository::get();
    QString best;
    int bestScore = -1;
    const auto profiles = repo->getAllProfiles();
    for (const auto &entry : profiles) {
        const auto &profile = repo->getProfile(entry.second);
        if (!profile || profile->width() != width || profile->height() != height || std::abs(profile->fps() - fps) > 0.01) {
            continue;
        }
        int score = 0;
        if (profile->progressive()) {
            score += 2;
        }
        if (std::abs(profile->sar() - 1.0) < 0.001) {
            score += 1;
        }
        if (score > bestScore) {
            bestScore = score;
            best = entry.second;
        }
    }
    return best;
}

QJsonObject currentProfileJson()
{
    QJsonObject o;
    const auto &profile = pCore->getCurrentProfile();
    if (profile) {
        o.insert(QStringLiteral("path"), profile->path());
        o.insert(QStringLiteral("description"), profile->description());
        o.insert(QStringLiteral("width"), profile->width());
        o.insert(QStringLiteral("height"), profile->height());
        o.insert(QStringLiteral("fps"), std::round(profile->fps() * 1000.0) / 1000.0);
    }
    return o;
}

ToolResult projectSetProfile(const QJsonObject &args)
{
    QString path = argString(args, QStringLiteral("profile"));
    if (path.isEmpty()) {
        const int width = argInt(args, QStringLiteral("width"), 0);
        const int height = argInt(args, QStringLiteral("height"), 0);
        const double fps = args.value(QStringLiteral("fps")).toDouble(0);
        if (width <= 0 || height <= 0 || fps <= 0) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("profile か、width・height・fps の3つを指定してください（一覧は project_profiles）"));
        }
        path = findProfilePath(width, height, fps);
        if (path.isEmpty()) {
            return ToolResult::fail(
                Code::NotFound,
                QStringLiteral("%1x%2・%3fps のプロファイルがありません。project_profiles で一覧を確かめてください").arg(width).arg(height).arg(fps));
        }
    } else if (!ProfileRepository::get()->profileExists(path)) {
        return ToolResult::fail(Code::NotFound, QStringLiteral("プロファイルが見つかりません: %1").arg(path));
    }
    KdenliveDoc *doc = pCore->currentDoc();
    const auto &current = pCore->getCurrentProfile();
    const auto &target = ProfileRepository::get()->getProfile(path);
    if (!doc || !current || !target) {
        return ToolResult::fail(Code::NoProject, QStringLiteral("プロジェクトが開かれていません"));
    }
    if (current->path() == path && !doc->profileChanged(path)) {
        QJsonObject data;
        data.insert(QStringLiteral("profile"), currentProfileJson());
        return ToolResult::ok(data, QStringLiteral("すでにそのプロファイルです（何もしませんでした）"));
    }
    if (frameJobsRunning()) {
        QJsonObject busyInfo;
        busyInfo.insert(QStringLiteral("retry_after_seconds"), 2);
        busyInfo.insert(QStringLiteral("jobs"), runningJobsJson());
        return ToolResult::fail(
            Code::Busy, QStringLiteral("frame_preview・contact_sheet がフレームを描いている最中です。2 秒ほど待ってから同じ呼び出しをやり直してください"),
            busyInfo);
    }
    if (!waitTasksIdle(60000)) {
        return ToolResult::fail(
            Code::NotReady,
            QStringLiteral("素材の読み込みなどのジョブが 60 秒待っても終わりません。media_job_wait で終わりを待ってからもう一度呼んでください"));
    }
    ProjectManager *manager = pCore->projectManager();
    const bool fpsChanged = std::abs(current->fps() - target->fps()) > 0.001;
    if (fpsChanged) {
        // fps が変わる時、Kdenlive は変換したプロジェクトのファイルを保存して開き直す（素材のある時）。素材が無ければ作り直す
        if (!pCore->bin()->hasUserClip()) {
            if (doc->isModified() && !argBool(args, QStringLiteral("force"), false)) {
                return ToolResult::fail(
                    Code::Unsaved,
                    QStringLiteral("未保存の変更があるため、作り直せません。project_save で保存するか、捨ててよいなら force: true を付けてください"));
            }
            // 変更済みの印は、作り直しが成功するまでの間だけ落とす（失敗・キャンセルなら元の印とプロファイルに戻す）
            const QString oldProfilePath = current->path();
            const bool wasModified = doc->isModified();
            QPointer<KdenliveDoc> keep(doc);
            doc->setModified(false);
            pCore->setCurrentProfile(path);
            manager->newFile(path, false);
            if (manager->current() == keep.data()) {
                if (keep && wasModified) {
                    keep->setModified(true);
                }
                pCore->setCurrentProfile(oldProfilePath);
                return ToolResult::fail(
                    Code::Failed,
                    QStringLiteral("プロジェクトを作り直せませんでした（実行中の処理があるか、ダイアログでキャンセルされました）。元のプロジェクトのままです"));
            }
        } else {
            if (doc->url().isEmpty() || doc->isModified()) {
                return ToolResult::fail(Code::Unsaved,
                                        QStringLiteral("fps を変えるにはプロジェクトの保存が要ります（変換したファイルを保存して開き直すため）。project_save "
                                                       "で保存してからもう一度呼んでください"));
            }
            manager->saveWithUpdatedProfile(path);
        }
    } else {
        const bool darChanged = std::abs(current->dar() - target->dar()) > 0.0001;
        pCore->setCurrentProfile(path);
        manager->slotResetProfiles(darChanged);
        if (pCore->currentDoc()) {
            pCore->currentDoc()->setModified();
        }
    }
    QJsonObject data;
    data.insert(QStringLiteral("profile"), currentProfileJson());
    data.insert(QStringLiteral("reloaded"), fpsChanged);
    return ToolResult::ok(data, fpsChanged ? QStringLiteral("プロファイルを変えて、プロジェクトを開き直しました（元に戻す履歴は消えます）")
                                           : QStringLiteral("プロファイル（解像度）を変えました"));
}

// ---- project_set_proxy ----

struct ProxyKey
{
    const char *arg;
    const char *property;
    bool boolean;
};

const QList<ProxyKey> &proxyKeys()
{
    static const QList<ProxyKey> keys = {
        {"enabled", "enableproxy", true},
        {"generate_video", "generateproxy", true},
        {"generate_image", "generateimageproxy", true},
        {"external_enabled", "enableexternalproxy", true},
        {"min_size", "proxyminsize", false},
        {"image_min_size", "proxyimageminsize", false},
        {"image_size", "proxyimagesize", false},
        {"resize", "proxyresize", false},
        {"params", "proxyparams", false},
        {"extension", "proxyextension", false},
        {"external_params", "externalproxyparams", false},
    };
    return keys;
}

ToolResult projectSetProxy(const QJsonObject &args)
{
    KdenliveDoc *doc = pCore->currentDoc();
    if (!doc) {
        return ToolResult::fail(Code::NoProject, QStringLiteral("プロジェクトが開かれていません"));
    }
    bool modified = false;
    bool enableChanged = false;
    for (const ProxyKey &key : proxyKeys()) {
        const QString arg = QString::fromLatin1(key.arg);
        if (!hasKey(args, arg)) {
            continue;
        }
        const QString property = QString::fromLatin1(key.property);
        QString value;
        if (key.boolean) {
            value = argBool(args, arg, false) ? QStringLiteral("1") : QStringLiteral("0");
        } else if (args.value(arg).isDouble()) {
            value = QString::number(argInt(args, arg, 0));
        } else {
            value = argString(args, arg);
        }
        if (doc->getDocumentProperty(property) == value) {
            continue;
        }
        doc->setDocumentProperty(property, value);
        modified = true;
        if (property == QLatin1String("enableproxy")) {
            enableChanged = true;
        }
    }
    if (modified) {
        doc->setModified();
    }
    if (enableChanged && pCore->window()) {
        // Kdenlive 自身が、プロキシの有効・無効を切り替えた時に呼ぶスロット（private のため、Qt のスロット呼び出しで呼ぶ）
        QMetaObject::invokeMethod(pCore->window(), "slotUpdateProxySettings", Qt::DirectConnection);
    }
    QJsonObject data;
    for (const ProxyKey &key : proxyKeys()) {
        const QString value = doc->getDocumentProperty(QString::fromLatin1(key.property));
        data.insert(QString::fromLatin1(key.arg), key.boolean ? QJsonValue(value == QLatin1String("1")) : QJsonValue(value));
    }
    data.insert(QStringLiteral("changed"), modified);
    return ToolResult::ok(data,
                          modified ? QStringLiteral("プロキシの設定を変えました（作り直すには media_proxy）") : QStringLiteral("プロキシの現在の設定です"));
}

// ---- project_notes ----

QString notesPlain()
{
    return QTextDocumentFragment::fromHtml(pCore->projectManager()->documentNotes()).toPlainText();
}

ToolResult projectNotes(const QJsonObject &args)
{
    const bool hasText = args.contains(QStringLiteral("text"));
    if (hasText) {
        const QString mode = argString(args, QStringLiteral("mode")).isEmpty() ? QStringLiteral("replace") : argString(args, QStringLiteral("mode"));
        if (mode != QLatin1String("replace") && mode != QLatin1String("append")) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("mode は replace か append にしてください"));
        }
        QString text = args.value(QStringLiteral("text")).toString();
        if (mode == QLatin1String("append") && !notesPlain().isEmpty()) {
            text = notesPlain() + QLatin1Char('\n') + text;
        }
        // ノートは HTML で持つので、プレーンテキストはエスケープして改行を <br> にする。空文字は反映されないので空白 1 つにする
        QString html = text.isEmpty() ? QStringLiteral(" ") : text.toHtmlEscaped().replace(QLatin1Char('\n'), QStringLiteral("<br/>"));
        pCore->projectManager()->setDocumentNotes(html);
        if (pCore->currentDoc()) {
            pCore->currentDoc()->setModified();
        }
    }
    QJsonObject data;
    data.insert(QStringLiteral("text"), notesPlain());
    return ToolResult::ok(data, hasText ? QStringLiteral("プロジェクトのメモを書きました") : QStringLiteral("プロジェクトのメモです"));
}

// ---- sequence_* ----

QJsonObject sequenceJson(const std::shared_ptr<ProjectClip> &clip, const QUuid &active)
{
    QJsonObject o;
    o.insert(QStringLiteral("bin_id"), clip->clipId());
    o.insert(QStringLiteral("name"), clip->name());
    const QUuid uuid = clip->getSequenceUuid();
    o.insert(QStringLiteral("uuid"), uuid.toString(QUuid::WithoutBraces));
    o.insert(QStringLiteral("active"), uuid == active);
    putTime(o, QStringLiteral("duration"), int(clip->frameDuration()));
    return o;
}

QUuid activeSequence()
{
    if (pCore->window() && pCore->window()->getCurrentTimeline()) {
        return pCore->window()->getCurrentTimeline()->getUuid();
    }
    return QUuid();
}

std::vector<std::shared_ptr<ProjectClip>> allSequences()
{
    std::vector<std::shared_ptr<ProjectClip>> result;
    auto model = pCore->projectItemModel();
    for (const QString &id : model->getAllClipIds()) {
        auto clip = model->getClipByBinID(id);
        if (clip && clip->clipType() == ClipType::Timeline) {
            result.push_back(clip);
        }
    }
    return result;
}

ToolResult sequenceList(const QJsonObject &)
{
    const QUuid active = activeSequence();
    QJsonArray list;
    for (const auto &clip : allSequences()) {
        list.append(sequenceJson(clip, active));
    }
    QJsonObject data;
    data.insert(QStringLiteral("sequences"), list);
    data.insert(QStringLiteral("active_uuid"), active.toString(QUuid::WithoutBraces));
    return ToolResult::ok(data, QStringLiteral("%1 件のシーケンスがあります").arg(list.size()));
}

ToolResult sequenceOpen(const QJsonObject &args)
{
    const QString binId = argString(args, QStringLiteral("bin_id"));
    auto model = pCore->projectItemModel();
    std::shared_ptr<ProjectClip> clip;
    if (!binId.isEmpty() && model->hasClip(binId)) {
        clip = model->getClipByBinID(binId);
    } else if (!argString(args, QStringLiteral("name")).isEmpty()) {
        for (const auto &c : allSequences()) {
            if (c->name() == argString(args, QStringLiteral("name"))) {
                clip = c;
                break;
            }
        }
    }
    if (!clip || clip->clipType() != ClipType::Timeline) {
        return ToolResult::fail(Code::NotFound, QStringLiteral("シーケンスが見つかりません。sequence_list の bin_id か name を指定してください"));
    }
    const QUuid uuid = clip->getSequenceUuid();
    // ビンのダブルクリックと同じ呼び方（bin.cpp）。すでに開いていれば、そのタブへ切り替わる
    pCore->projectManager()->openTimeline(clip->binId(), -1, uuid);
    pCore->projectManager()->activateDocument(uuid);
    QJsonObject data;
    data.insert(QStringLiteral("sequence"), sequenceJson(clip, activeSequence()));
    return ToolResult::ok(data, QStringLiteral("シーケンス「%1」に切り替えました。以後の timeline_* はこのシーケンスに効きます").arg(clip->name()));
}

/**
 * 選んだクリップから新しいシーケンスを作る。画面の「選択からシーケンスを作る」（projectmanager.cpp の slotCreateSequenceFromSelection と
 * slotCopyAndCreateSequenceFromSelection）と同じ手順で、名前を聞くダイアログ（Bin::buildSequenceClipWithUndo）だけを
 * ClipCreator::createPlaylistClipWithUndo の直接呼びに置き換えている。
 * mode=move（既定）は選んだクリップをシーケンスに入れ替え、元の位置に入れ子のクリップを置く。mode=copy はコピーを新しいシーケンスへ入れる
 */
ToolResult sequenceFromClips(const QJsonObject &args, const QString &name, const QString &folderArg)
{
    auto tl = timeline();
    std::unordered_set<int> ids;
    const QJsonArray array = args.value(QStringLiteral("clip_ids")).toArray();
    for (const QJsonValue &value : array) {
        const int id = value.toInt(-1);
        if (!isPlacedClip(tl, id)) {
            return clipNotFound(id);
        }
        ids.insert(id);
    }
    if (ids.empty()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("clip_ids にはタイムラインに置いたクリップの id を 1 つ以上入れてください"));
    }
    const QString mode = argString(args, QStringLiteral("mode"));
    if (!mode.isEmpty() && mode != QLatin1String("move") && mode != QLatin1String("copy")) {
        return ToolResult::fail(
            Code::BadArgument,
            QStringLiteral("mode は move（選んだクリップをシーケンスへ入れ替える。既定）か copy（コピーを新しいシーケンスへ入れる）にしてください"));
    }
    const bool copy = mode == QLatin1String("copy");
    auto model = pCore->projectItemModel();
    const QUuid sourceSequence = activeSequence();

    tl->requestClearSelection();
    if (!tl->requestSetSelection(ids)) {
        return ToolResult::fail(Code::Failed, QStringLiteral("クリップを選択できませんでした（ロックされたトラックのクリップなど）"));
    }
    auto *controller = pCore->window()->getCurrentTimeline()->controller();
    const std::pair<int, QString> copiedData = controller->getCopyItemData();
    if (copiedData.first == -1) {
        tl->requestClearSelection();
        return ToolResult::fail(Code::Failed, QStringLiteral("選んだクリップを読み取れませんでした"));
    }
    int aTracks = -1;
    int vTracks = -1;
    const std::pair<int, int> vPosition = controller->selectionPosition(&aTracks, &vTracks);

    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    if (!copy && !tl->requestItemDeletion(copiedData.first, undo, redo, true)) {
        undo();
        return ToolResult::fail(Code::Failed,
                                QStringLiteral("選んだクリップを取り除けませんでした（ロックされたトラックのクリップが含まれる可能性があります）"));
    }
    QString parent = folderArg;
    if (parent.isEmpty()) {
        parent = model->defaultSequencesFolder() > -1 ? QString::number(model->defaultSequencesFolder()) : QStringLiteral("-1");
    }
    const int videoTracks = vTracks == -1 ? KdenliveSettings::videotracks() : vTracks;
    const int audioTracks = aTracks == -1 ? KdenliveSettings::audiotracks() : aTracks;
    const QString newSequenceId = ClipCreator::createPlaylistClipWithUndo(name, {audioTracks, videoTracks}, parent, model, undo, redo);
    if (newSequenceId.isEmpty() || newSequenceId == QLatin1String("-1")) {
        undo();
        return ToolResult::fail(Code::Failed, QStringLiteral("シーケンスを作れませんでした（何も変えていません）"));
    }
    const QUuid destSequence = activeSequence();
    if (destSequence == sourceSequence) {
        undo();
        return ToolResult::fail(Code::Failed, QStringLiteral("新しいシーケンスへ切り替わりませんでした（何も変えていません）"));
    }
    const int trackId = pCore->window()->getCurrentTimeline()->controller()->activeTrack();
    Fun toDest = [destSequence]() {
        pCore->window()->raiseTimeline(destSequence);
        return true;
    };
    toDest();
    if (!TimelineFunctions::pasteClipsWithUndo(pCore->window()->getCurrentTimeline()->model(), copiedData.second, trackId, 0, undo, redo)) {
        pCore->window()->raiseTimeline(sourceSequence);
        undo();
        return ToolResult::fail(Code::Failed, QStringLiteral("選んだクリップを新しいシーケンスへ貼れませんでした（何も変えていません）"));
    }
    PUSH_LAMBDA(toDest, redo);
    QJsonObject data;
    if (!copy) {
        Fun toSource = [sourceSequence]() {
            pCore->window()->raiseTimeline(sourceSequence);
            return true;
        };
        toSource();
        PUSH_LAMBDA(toSource, redo);
        int newId = -1;
        if (!tl->requestClipInsertion(newSequenceId, vPosition.second, vPosition.first, newId, false, true, false, undo, redo, {}, 1)) {
            undo();
            return ToolResult::fail(Code::Failed, QStringLiteral("元の位置にシーケンスのクリップを置けませんでした（何も変えていません）"));
        }
        data.insert(QStringLiteral("clip_id"), newId);
        AiControlAccess::updateDuration(tl);
    } else {
        AiControlAccess::updateDuration(pCore->window()->getCurrentTimeline()->model());
    }
    pCore->pushUndo(undo, redo, copy ? QStringLiteral("選んだクリップを新しいシーケンスへコピー") : QStringLiteral("選んだクリップからシーケンスを作る"));
    auto clip = model->getClipByBinID(newSequenceId);
    if (clip) {
        data.insert(QStringLiteral("sequence"), sequenceJson(clip, activeSequence()));
    }
    data.insert(QStringLiteral("bin_id"), newSequenceId);
    return ToolResult::ok(data, copy ? QStringLiteral("シーケンス「%1」へクリップをコピーしました（今開いているのは新しいシーケンス）").arg(name)
                                     : QStringLiteral("選んだクリップをシーケンス「%1」に入れ替えました（今開いているのは元のシーケンス）").arg(name));
}

ToolResult sequenceCreate(const QJsonObject &args)
{
    auto model = pCore->projectItemModel();
    KdenliveDoc *doc = pCore->currentDoc();
    const QStringList names = doc->getSequenceNames();
    QString name = argString(args, QStringLiteral("name")).trimmed();
    if (name.isEmpty()) {
        int n = pCore->projectManager()->getTimelinesCount() + 1;
        name = QStringLiteral("Sequence %1").arg(n);
        while (names.contains(name)) {
            name = QStringLiteral("Sequence %1").arg(++n);
        }
    } else if (names.contains(name)) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("「%1」という名前のシーケンスがすでにあります").arg(name));
    }
    if (args.contains(QStringLiteral("clip_ids"))) {
        return sequenceFromClips(args, name, argString(args, QStringLiteral("folder_id")));
    }
    const int video = qBound(0, argInt(args, QStringLiteral("video_tracks"), KdenliveSettings::videotracks()), 16);
    const int audio = qBound(0, argInt(args, QStringLiteral("audio_tracks"), KdenliveSettings::audiotracks()), 16);
    if (video + audio < 1) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("トラックは 1 本以上にしてください"));
    }
    QString parent = argString(args, QStringLiteral("folder_id"));
    if (parent.isEmpty()) {
        parent = model->defaultSequencesFolder() > -1 ? QString::number(model->defaultSequencesFolder()) : QStringLiteral("-1");
    } else if (!model->getFolderByBinId(parent)) {
        return ToolResult::fail(Code::NotFound, QStringLiteral("folder_id=%1 のフォルダがありません").arg(parent));
    }
    const QString binId = ClipCreator::createPlaylistClip(name, {audio, video}, parent, model);
    if (binId.isEmpty() || binId == QLatin1String("-1")) {
        return ToolResult::fail(Code::Failed, QStringLiteral("シーケンスを作れませんでした"));
    }
    QJsonObject data;
    auto clip = model->getClipByBinID(binId);
    if (clip) {
        data.insert(QStringLiteral("sequence"), sequenceJson(clip, activeSequence()));
    }
    data.insert(QStringLiteral("bin_id"), binId);
    return ToolResult::ok(data, QStringLiteral("シーケンス「%1」を作り、切り替えました。timeline_insert で入れ子にできます").arg(name));
}

} // namespace

void registerExtraProjectTools(ToolRegistry &registry)
{
    {
        ToolDef d;
        d.name = QStringLiteral("action_list");
        d.description = QStringLiteral(
            "Kdenlive の画面の操作（メニュー・ショートカットの 600 件以上）の一覧。name・表示名・分野・今使えるか・ダイアログを開きそうか（opens_dialog）・"
            "止められているか（blocked）を返す。filter で名前・表示名・分野を絞る。実行は action_trigger");
        d.inputSchema = Schema::object({{QStringLiteral("filter"), Schema::str(QStringLiteral("名前・表示名・分野に含まれる語"))},
                                        {QStringLiteral("only_enabled"), Schema::boolean(QStringLiteral("今使えるものだけ"))},
                                        {QStringLiteral("limit"), Schema::integer(QStringLiteral("返す件数の上限（既定 100、最大 1000）"))},
                                        {QStringLiteral("offset"), Schema::integerRange(QStringLiteral("読み飛ばす件数（0 以上）"), 0)}});
        d.readOnly = true;
        d.needsProject = false;
        d.sync = actionList;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("action_trigger");
        d.description = QStringLiteral("Kdenlive の画面の操作を名前で実行する（action_list の name）。専用のツールが無い操作もこれで呼べる。"
                                       "ダイアログが開く操作は、開いたところで DIALOG_OPEN と題名を返す（中の操作は利用者が行う）。"
                                       "壊す操作（終了・新規・開く・保存した版へ戻す・素材の整理・履歴の消去・設定の初期化）は断る。"
                                       "元に戻す履歴の題名は、その操作自身のもの（「AI: 」は付かない）");
        d.inputSchema = Schema::object(
            {{QStringLiteral("name"), Schema::str(QStringLiteral("action_list の name"))},
             {QStringLiteral("checked"), Schema::boolean(QStringLiteral("オン・オフの操作で、この状態にしたい時（すでにその状態なら何もしない）"))}},
            {QStringLiteral("name")});
        d.needsProject = false;
        d.mayOpenDialog = true;
        d.sync = actionTrigger;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("project_set_profile");
        d.description = QStringLiteral(
            "今のプロジェクトの解像度・fps（プロファイル）を変える。profile か width・height・fps で指定する。"
            "fps が変わる時は、保存したプロジェクトを変換して開き直す（元に戻す履歴は消える。未保存なら UNSAVED）。解像度だけの変更はそのまま反映する");
        d.inputSchema = Schema::object({{QStringLiteral("profile"), Schema::str(QStringLiteral("プロファイルの path（project_profiles の値）"))},
                                        {QStringLiteral("width"), Schema::integer(QStringLiteral("横"))},
                                        {QStringLiteral("height"), Schema::integer(QStringLiteral("縦"))},
                                        {QStringLiteral("fps"), Schema::num(QStringLiteral("フレームレート"))},
                                        {QStringLiteral("force"), Schema::boolean(QStringLiteral("素材が無い未保存のプロジェクトを作り直してよい時"))}});
        d.mayOpenDialog = true;
        d.sync = projectSetProfile;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("project_set_proxy");
        d.description = QStringLiteral("プロキシ（軽い代わりの素材）の設定を読む・変える。何も渡さなければ今の設定を返す。作り直しは media_proxy");
        d.inputSchema = Schema::object({{QStringLiteral("enabled"), Schema::boolean(QStringLiteral("プロキシを使う"))},
                                        {QStringLiteral("generate_video"), Schema::boolean(QStringLiteral("大きい動画のプロキシを自動で作る"))},
                                        {QStringLiteral("generate_image"), Schema::boolean(QStringLiteral("大きい画像のプロキシを自動で作る"))},
                                        {QStringLiteral("min_size"), Schema::integer(QStringLiteral("この横幅以上の動画をプロキシにする（px）"))},
                                        {QStringLiteral("image_min_size"), Schema::integer(QStringLiteral("この横幅以上の画像をプロキシにする（px）"))},
                                        {QStringLiteral("image_size"), Schema::integer(QStringLiteral("画像のプロキシの横幅（px）"))},
                                        {QStringLiteral("resize"), Schema::integer(QStringLiteral("動画のプロキシの横幅（px）"))},
                                        {QStringLiteral("params"), Schema::str(QStringLiteral("プロキシのエンコード設定（ffmpeg の引数）"))},
                                        {QStringLiteral("extension"), Schema::str(QStringLiteral("プロキシの拡張子"))},
                                        {QStringLiteral("external_enabled"), Schema::boolean(QStringLiteral("カメラが作ったプロキシを使う"))},
                                        {QStringLiteral("external_params"), Schema::str(QStringLiteral("カメラのプロキシの対応の設定"))}});
        d.sync = projectSetProxy;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("project_notes");
        d.description = QStringLiteral("プロジェクトのメモを読む・書く。text を渡すと書き換え（mode=append で末尾へ追記）。渡さなければ今のメモを返す");
        d.inputSchema = Schema::object(
            {{QStringLiteral("text"), Schema::str(QStringLiteral("書くメモ（プレーンテキスト）"))},
             {QStringLiteral("mode"), Schema::enumStr({QStringLiteral("replace"), QStringLiteral("append")}, QStringLiteral("省略は replace"))}});
        d.sync = projectNotes;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("sequence_create");
        d.description =
            QStringLiteral("空のシーケンス（入れ子にできる別のタイムライン）を作り、そこへ切り替える。作ったシーケンスはビンの素材として "
                           "timeline_insert で今のタイムラインへ入れ子にできる。clip_ids（タイムラインのクリップの id）を渡すと、"
                           "そのクリップを入れたシーケンスを作る（画面の「選択からシーケンスを作る」と同じ。mode=move は元の位置に入れ子のクリップを置く。"
                           "mode=copy はコピーを新しいシーケンスへ入れ、新しいシーケンスを開いたままにする）");
        d.inputSchema = Schema::object(
            {{QStringLiteral("name"), Schema::str(QStringLiteral("名前（省略は Sequence N）"))},
             {QStringLiteral("video_tracks"), Schema::integer(QStringLiteral("映像トラックの数（既定は設定どおり）"))},
             {QStringLiteral("audio_tracks"), Schema::integer(QStringLiteral("音声トラックの数（既定は設定どおり）"))},
             {QStringLiteral("folder_id"), Schema::str(QStringLiteral("入れるビンのフォルダ（省略は既定のシーケンスのフォルダか一番上）"))},
             {QStringLiteral("clip_ids"),
              Schema::array(Schema::integer(QStringLiteral("clip_id")), QStringLiteral("シーケンスへ入れるタイムラインのクリップ（選択として扱う）"))},
             {QStringLiteral("mode"), Schema::enumStr({QStringLiteral("move"), QStringLiteral("copy")}, QStringLiteral("clip_ids と使う。省略は move"))}});
        d.edits = true;
        d.undoTitle = QStringLiteral("シーケンスを作る");
        d.sync = sequenceCreate;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("sequence_list");
        d.description = QStringLiteral("プロジェクトのシーケンスの一覧（bin_id・名前・uuid・今開いているもの）");
        d.inputSchema = Schema::object({});
        d.readOnly = true;
        d.sync = sequenceList;
        registry.add(std::move(d));
    }
    {
        ToolDef d;
        d.name = QStringLiteral("sequence_open");
        d.description = QStringLiteral("シーケンスのタブへ切り替える（開いていなければ開く）。以後の timeline_* はそのシーケンスに効く。bin_id か name で指定");
        d.inputSchema = Schema::object({{QStringLiteral("bin_id"), Schema::str(QStringLiteral("sequence_list の bin_id"))},
                                        {QStringLiteral("name"), Schema::str(QStringLiteral("シーケンスの名前（bin_id の代わり）"))}});
        d.sync = sequenceOpen;
        registry.add(std::move(d));
    }
}

} // namespace AiControl
