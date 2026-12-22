/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

/** @file
 * プロジェクト・アプリ全体のツール: kdenlive_status / app_quit / project_profiles / project_new / project_open / project_save /
 * undo / redo / history / batch
 */

#include "toolcore.h"

#include "core.h"
#include "doc/docundostack.hpp"
#include "doc/kdenlivedoc.h"
#include "kdenlivesettings.h"
#include "mainwindow.h"
#include "profiles/profilemodel.hpp"
#include "profiles/profilerepository.hpp"
#include "project/projectmanager.h"
#include "timeline2/model/timelineitemmodel.hpp"

#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QJsonArray>
#include <QPointer>
#include <QProgressDialog>
#include <QPushButton>
#include <QTimer>
#include <QUndoStack>
#include <QUrl>
#include <cmath>
#include <memory>

namespace AiControl {

namespace {

double round3(double v)
{
    return std::round(v * 1000.0) / 1000.0;
}

QJsonObject profileJson(const ProfileModel *profile)
{
    QJsonObject o;
    o.insert(QStringLiteral("path"), profile->path());
    o.insert(QStringLiteral("description"), profile->description());
    o.insert(QStringLiteral("width"), profile->width());
    o.insert(QStringLiteral("height"), profile->height());
    o.insert(QStringLiteral("fps"), round3(profile->fps()));
    o.insert(QStringLiteral("progressive"), profile->progressive());
    return o;
}

/** 開いているプロジェクトの概要 */
QJsonObject projectJson()
{
    QJsonObject p;
    KdenliveDoc *doc = (pCore && pCore->projectManager()) ? pCore->projectManager()->current() : nullptr;
    p.insert(QStringLiteral("open"), doc != nullptr);
    if (!doc) {
        // 開く途中で文書が無い間も loading を true にする（app_wait_ready が準備完了と取り違えないため）
        const bool loading = projectLoading();
        p.insert(QStringLiteral("loading"), loading);
        if (loading) {
            p.insert(QStringLiteral("loading_progress"), loadingProgressJson());
        }
        return p;
    }
    p.insert(QStringLiteral("name"), doc->projectName());
    p.insert(QStringLiteral("path"), doc->url().toLocalFile());
    p.insert(QStringLiteral("modified"), doc->isModified());
    p.insert(QStringLiteral("loading"), doc->loading);
    if (doc->loading) {
        p.insert(QStringLiteral("loading_progress"), loadingProgressJson());
    }
    if (!doc->loading && pCore->getCurrentProfile()) {
        p.insert(QStringLiteral("profile"), profileJson(pCore->getCurrentProfile().get()));
        p.insert(QStringLiteral("fps"), round3(pCore->getCurrentFps()));
        const QSize size = pCore->getCurrentFrameSize();
        p.insert(QStringLiteral("width"), size.width());
        p.insert(QStringLiteral("height"), size.height());
        if (auto timeline = pCore->projectManager()->getTimeline()) {
            putTime(p, QStringLiteral("duration"), timeline->duration());
        }
    }
    return p;
}

QJsonObject undoJson()
{
    QJsonObject u;
    auto stack = (pCore && pCore->projectManager() && pCore->projectManager()->current()) ? pCore->undoStack() : nullptr;
    if (!stack) {
        return u;
    }
    u.insert(QStringLiteral("index"), stack->index());
    u.insert(QStringLiteral("count"), stack->count());
    u.insert(QStringLiteral("can_undo"), stack->canUndo());
    u.insert(QStringLiteral("can_redo"), stack->canRedo());
    u.insert(QStringLiteral("undo_text"), stack->undoText());
    u.insert(QStringLiteral("redo_text"), stack->redoText());
    return u;
}

/** フレームの描画作業が動いている間は、プロジェクトを開き直さない（描画中の producer が使うプロファイルが壊れるため）。待って呼び直す */
std::optional<ToolResult> checkNoFrameJob()
{
    if (!frameJobsRunning()) {
        return std::nullopt;
    }
    QJsonObject extra;
    extra.insert(QStringLiteral("retry_after_seconds"), 2);
    return ToolResult::fail(
        Code::Busy,
        QStringLiteral("frame_preview・contact_sheet がフレームを描いている最中です。終わるまで 2 秒ほど待ってから同じ呼び出しをやり直してください"), extra);
}

/**
 * force で落とした「変更済み」の印の記録。開く・作る・終了が失敗・取り消しで終わった時に restore() で戻す
 * （戻さないと、その後の force 無しの app_quit・project_new が未保存の変更を黙って捨てる）
 */
struct ForcedDrop
{
    QPointer<KdenliveDoc> doc;
    bool dropped{false};
    /** 今も同じプロジェクトが開いていれば、変更済みの印を戻す */
    void restore()
    {
        if (dropped && doc && pCore && pCore->projectManager() && pCore->projectManager()->current() == doc.data()) {
            doc->setModified(true);
        }
        dropped = false;
    }
};

/** プロジェクトの未保存を確かめ、force なら変更済みの印を外す（閉じる時に確認のダイアログを出させないため）。守れない時は失敗を返す */
std::optional<ToolResult> guardUnsaved(const QJsonObject &args, const QString &what, ForcedDrop &drop)
{
    KdenliveDoc *doc = pCore->projectManager()->current();
    if (doc && doc->isModified()) {
        if (!argBool(args, QStringLiteral("force"), false)) {
            QJsonObject extra;
            extra.insert(QStringLiteral("project"), projectJson());
            return ToolResult::fail(Code::Unsaved,
                                    QStringLiteral("今のプロジェクト（%1）に未保存の変更があるため、%2ことはできません。project_save "
                                                   "で保存するか、捨ててよいなら force: true を付けてください")
                                        .arg(doc->projectName(), what),
                                    extra);
        }
        drop.doc = doc;
        drop.dropped = true;
        doc->setModified(false);
    }
    return std::nullopt;
}

// ---- dialog_respond ----

/** 開いているモーダルなダイアログのボタンを、名前で押す。どれを押すかは呼ぶ側が決める（自動では選ばない） */
ToolResult toolDialogRespond(const QJsonObject &args)
{
    QWidget *modal = QApplication::activeModalWidget();
    if (!modal) {
        return ToolResult::fail(Code::NotFound, QStringLiteral("開いているダイアログがありません。kdenlive_status の dialog.open で確かめてください"));
    }
    const QString wanted = args.value(QStringLiteral("button")).toString().remove(QLatin1Char('&')).trimmed();
    const QList<QPushButton *> buttons = dialogButtons(modal);
    QJsonArray names;
    QPushButton *target = nullptr;
    for (QPushButton *button : buttons) {
        names.append(dialogButtonText(button));
        if (!target && dialogButtonText(button).compare(wanted, Qt::CaseInsensitive) == 0) {
            target = button;
        }
    }
    QJsonObject extra;
    extra.insert(QStringLiteral("dialog"), dialogInfo());
    if (!target) {
        return ToolResult::fail(Code::BadArgument,
                                QStringLiteral("ボタン「%1」はこのダイアログにありません。dialog.buttons の名前をそのまま指定してください").arg(wanted), extra);
    }
    if (!target->isEnabled()) {
        return ToolResult::fail(Code::Failed, QStringLiteral("ボタン「%1」は今は押せません（無効になっています）").arg(wanted), extra);
    }
    // click() はダイアログを閉じて、ダイアログを開いた側の処理をその場で続けさせる。応答を返し終えてから押す
    QPointer<QPushButton> guard(target);
    QTimer::singleShot(0, target, [guard]() {
        if (guard) {
            guard->click();
        }
    });
    QJsonObject data;
    data.insert(QStringLiteral("clicked"), dialogButtonText(target));
    data.insert(QStringLiteral("dialog_title"), modal->windowTitle());
    data.insert(QStringLiteral("buttons"), names);
    return ToolResult::ok(data, QStringLiteral("ボタン「%1」を押します。結果は kdenlive_status で確かめてください").arg(dialogButtonText(target)));
}

// ---- kdenlive_status ----

ToolResult toolStatus(const QJsonObject &)
{
    QJsonObject app;
    app.insert(QStringLiteral("name"), QStringLiteral("Kdenlive"));
    app.insert(QStringLiteral("version"), QCoreApplication::applicationVersion());
    app.insert(QStringLiteral("pid"), double(QCoreApplication::applicationPid()));
    const ServerInfo &info = serverInfo();
    QJsonObject window;
    window.insert(QStringLiteral("listening"), info.listening);
    window.insert(QStringLiteral("port"), info.port);
    window.insert(QStringLiteral("token_file"), info.tokenFile);
    if (!info.message.isEmpty()) {
        window.insert(QStringLiteral("message"), info.message);
    }
    QJsonObject data;
    data.insert(QStringLiteral("app"), app);
    data.insert(QStringLiteral("window"), window);
    data.insert(QStringLiteral("project"), projectJson());
    data.insert(QStringLiteral("dialog"), dialogInfo());
    data.insert(QStringLiteral("undo"), undoJson());
    return ToolResult::ok(data);
}

// ---- project_profiles ----

ToolResult toolProfiles(const QJsonObject &args)
{
    const int width = argInt(args, QStringLiteral("width"), 0);
    const int height = argInt(args, QStringLiteral("height"), 0);
    const double fps = args.value(QStringLiteral("fps")).toDouble(0);
    const int limit = qBound(1, argInt(args, QStringLiteral("limit"), 50), 500);
    QJsonArray list;
    int total = 0;
    auto &repo = ProfileRepository::get();
    const auto profiles = repo->getAllProfiles();
    for (const auto &entry : profiles) {
        const auto &profile = repo->getProfile(entry.second);
        if (!profile) {
            continue;
        }
        if (width > 0 && profile->width() != width) {
            continue;
        }
        if (height > 0 && profile->height() != height) {
            continue;
        }
        if (fps > 0 && std::abs(profile->fps() - fps) > 0.01) {
            continue;
        }
        ++total;
        if (list.size() < limit) {
            list.append(profileJson(profile.get()));
        }
    }
    QJsonObject data;
    data.insert(QStringLiteral("profiles"), list);
    data.insert(QStringLiteral("matched"), total);
    return ToolResult::ok(data);
}

/** 解像度と fps からプロファイルを選ぶ。複数あれば、プログレッシブで画素が正方形のものを優先 */
QString findProfile(int width, int height, double fps)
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

// ---- project_new ----

ToolResult toolProjectNew(const QJsonObject &args)
{
    QString profilePath = argString(args, QStringLiteral("profile"));
    if (profilePath.isEmpty()) {
        const int width = argInt(args, QStringLiteral("width"), 0);
        const int height = argInt(args, QStringLiteral("height"), 0);
        const double fps = args.value(QStringLiteral("fps")).toDouble(0);
        if (width <= 0 || height <= 0 || fps <= 0) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("profile か、width・height・fps の3つを指定してください（一覧は project_profiles）"));
        }
        profilePath = findProfile(width, height, fps);
        if (profilePath.isEmpty()) {
            return ToolResult::fail(
                Code::NotFound,
                QStringLiteral("%1x%2・%3fps のプロファイルがありません。project_profiles で一覧を確かめてください").arg(width).arg(height).arg(fps));
        }
    } else if (!ProfileRepository::get()->profileExists(profilePath)) {
        return ToolResult::fail(Code::NotFound, QStringLiteral("プロファイルが見つかりません: %1").arg(profilePath));
    }

    ProjectManager *manager = pCore->projectManager();
    KdenliveDoc *previous = manager->current();
    const QUuid previousUuid = previous ? previous->uuid() : QUuid();
    if (auto busy = checkNoFrameJob()) {
        return *busy;
    }
    if (!waitTasksIdle(60000)) {
        return ToolResult::fail(Code::Busy, QStringLiteral("素材の読み込みがまだ終わっていません。少し待ってから、もう一度呼んでください"));
    }
    ForcedDrop drop;
    if (auto problem = guardUnsaved(args, QStringLiteral("新しいプロジェクトを作る"), drop)) {
        return *problem;
    }

    // トラック数は、新規作成の既定の設定を一時的に書き換えて渡す（終わったら戻す）
    const int oldVideo = KdenliveSettings::videotracks();
    const int oldAudio = KdenliveSettings::audiotracks();
    if (args.contains(QStringLiteral("video_tracks"))) {
        KdenliveSettings::setVideotracks(qBound(1, argInt(args, QStringLiteral("video_tracks"), oldVideo), 16));
    }
    if (args.contains(QStringLiteral("audio_tracks"))) {
        KdenliveSettings::setAudiotracks(qBound(1, argInt(args, QStringLiteral("audio_tracks"), oldAudio), 16));
    }
    manager->newFile(profilePath, false);
    KdenliveSettings::setVideotracks(oldVideo);
    KdenliveSettings::setAudiotracks(oldAudio);

    KdenliveDoc *created = manager->current();
    if (!created || created->uuid() == previousUuid) {
        drop.restore();
        return ToolResult::fail(Code::Failed, QStringLiteral("新しいプロジェクトを作れませんでした（実行中の処理があると、今のプロジェクトを閉じられません）"));
    }
    return ToolResult::ok(projectJson(), QStringLiteral("新しいプロジェクトを作りました"));
}

// ---- project_open ----

void toolProjectOpen(const QJsonObject &args, ToolReply reply)
{
    const QString raw = argString(args, QStringLiteral("path"));
    if (raw.isEmpty() || QFileInfo(raw).isRelative()) {
        reply(ToolResult::fail(Code::BadArgument, QStringLiteral("path に、開く .kdenlive ファイルの絶対パスを指定してください")));
        return;
    }
    const QString path = QDir::cleanPath(raw);
    if (!path.endsWith(QLatin1String(".kdenlive"), Qt::CaseInsensitive)) {
        reply(ToolResult::fail(Code::BadArgument, QStringLiteral("開けるのは .kdenlive ファイルだけです: %1").arg(path)));
        return;
    }
    if (!QFileInfo::exists(path)) {
        reply(ToolResult::fail(Code::NotFound, QStringLiteral("ファイルがありません: %1").arg(path)));
        return;
    }
    if (auto busy = checkNoFrameJob()) {
        reply(*busy);
        return;
    }
    if (!waitTasksIdle(60000)) {
        reply(ToolResult::fail(Code::Busy, QStringLiteral("素材の読み込みがまだ終わっていません。少し待ってから、もう一度呼んでください")));
        return;
    }
    auto drop = std::make_shared<ForcedDrop>();
    if (auto problem = guardUnsaved(args, QStringLiteral("別のプロジェクトを開く"), *drop)) {
        reply(*problem);
        return;
    }
    KdenliveDoc *previous = pCore->projectManager()->current();
    const QUuid previousUuid = previous ? previous->uuid() : QUuid();

    auto replied = std::make_shared<bool>(false);
    ToolReply once = [replied, reply](const ToolResult &result) {
        if (*replied) {
            return;
        }
        *replied = true;
        reply(result);
    };
    // 開く処理は、自動保存の復旧の確認などでダイアログを出しうる。次のイベントで始め、開き終わるまで見張る
    auto returned = std::make_shared<bool>(false);
    QTimer::singleShot(0, qApp, [path, returned]() {
        pCore->projectManager()->openFile(QUrl::fromLocalFile(path));
        *returned = true;
    });
    auto clock = std::make_shared<QElapsedTimer>();
    clock->start();
    auto finished = std::make_shared<bool>(false);
    QTimer *timer = new QTimer(qApp);
    QObject::connect(timer, &QTimer::timeout, qApp, [timer, clock, once, finished, returned, drop, previousUuid, path]() {
        if (*finished) {
            timer->stop();
            timer->deleteLater();
            return;
        }
        KdenliveDoc *doc = pCore->projectManager()->current();
        const bool opened = doc && !doc->loading && QDir::cleanPath(doc->url().toLocalFile()) == path && pCore->projectManager()->getTimeline();
        if (opened) {
            drop->dropped = false;
            *finished = true;
            once(ToolResult::ok(projectJson(), QStringLiteral("プロジェクトを開きました")));
        } else if (*returned && !(doc && doc->loading) && ((!doc && previousUuid.isNull()) || (doc && doc->uuid() == previousUuid))) {
            // 開く処理が戻ったのに、前のプロジェクトのまま（ダイアログでキャンセルされた・読めなかった）。force で落とした変更済みの印を戻す
            drop->restore();
            *finished = true;
            once(ToolResult::fail(
                Code::Failed,
                QStringLiteral(
                    "プロジェクトを開けませんでした（途中のダイアログでキャンセルされたか、ファイルを読めませんでした）。元のプロジェクトのままです")));
        } else if (clock->elapsed() > 300 && QApplication::activeModalWidget() && !qobject_cast<QProgressDialog *>(QApplication::activeModalWidget())) {
            // 開いた後もダイアログの結果を見張るので、finished にはしない（キャンセルされたら上の分岐で印を戻す）
            once(dialogOpenResult());
        } else if (clock->elapsed() > 120000) {
            drop->restore();
            *finished = true;
            once(ToolResult::fail(Code::NotReady,
                                  QStringLiteral("プロジェクトを開き終わりませんでした（2分待ちました）。kdenlive_status で状態を確かめてください")));
        }
    });
    timer->start(100);
}

// ---- project_save ----

ToolResult toolProjectSave(const QJsonObject &args)
{
    ProjectManager *manager = pCore->projectManager();
    KdenliveDoc *doc = manager->current();
    const QString raw = argString(args, QStringLiteral("path"));
    bool saved = false;
    QString path;
    if (raw.isEmpty()) {
        if (doc->url().isEmpty()) {
            return ToolResult::fail(Code::BadArgument,
                                    QStringLiteral("このプロジェクトはまだ保存先がありません。path に .kdenlive ファイルの絶対パスを指定してください"));
        }
        path = doc->url().toLocalFile();
        saved = manager->saveFile();
    } else {
        if (QFileInfo(raw).isRelative()) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("path は絶対パスで指定してください"));
        }
        path = QDir::cleanPath(raw);
        if (!path.endsWith(QLatin1String(".kdenlive"), Qt::CaseInsensitive)) {
            path += QStringLiteral(".kdenlive");
        }
        // 今開いているプロジェクト自身への保存は上書きではない。それ以外で既にあるファイルは、overwrite: true が無ければ拒否する
        const bool sameAsCurrent = doc && !doc->url().isEmpty() && QFileInfo(doc->url().toLocalFile()) == QFileInfo(path);
        if (QFileInfo::exists(path) && !sameAsCurrent && !argBool(args, QStringLiteral("overwrite"), false)) {
            return ToolResult::fail(
                Code::Failed,
                QStringLiteral("保存先に別のファイルが既にあります: %1。上書きしてよい時だけ overwrite: true を付けるか、別の名前にしてください").arg(path));
        }
        if (!QDir().mkpath(QFileInfo(path).absolutePath())) {
            return ToolResult::fail(Code::Failed, QStringLiteral("保存先のフォルダを作れません: %1").arg(QFileInfo(path).absolutePath()));
        }
        saved = manager->saveFileAs(path, true, false);
    }
    if (!saved) {
        return ToolResult::fail(Code::Failed, QStringLiteral("プロジェクトを保存できませんでした: %1").arg(path));
    }
    return ToolResult::ok(projectJson(), QStringLiteral("保存しました: %1").arg(path));
}

// ---- app_quit ----

void toolAppQuit(const QJsonObject &args, ToolReply reply)
{
    const bool force = argBool(args, QStringLiteral("force"), false);
    KdenliveDoc *doc = (pCore && pCore->projectManager()) ? pCore->projectManager()->current() : nullptr;
    const bool unsaved = doc && doc->isModified();
    int stoppedJobs = 0;
    if (!force) {
        // 動いているジョブがあれば終了しない（render と同じ。捨ててよい時だけ force）。ただし、未保存の変更が無く、残っているのが
        // 後で作り直せるジョブ（サムネイル・波形・キャッシュ）だけなら、それを止めて閉じる
        bool onlyRecreatable = false;
        const QJsonArray jobs = runningJobsJson(&onlyRecreatable);
        if (!jobs.isEmpty()) {
            if (!onlyRecreatable) {
                QJsonObject extra;
                extra.insert(QStringLiteral("jobs"), jobs);
                reply(ToolResult::fail(
                    Code::Failed,
                    QStringLiteral("実行中のジョブがあるため、終了しません: %1。終わるのを待つか止めてください（捨ててよい時だけ force: true）")
                        .arg(runningJobsText(jobs)),
                    extra));
                return;
            }
            if (!unsaved) {
                stoppedJobs = stopRecreatableMediaJobs();
            }
        }
    }
    if (unsaved && !force) {
        QJsonObject extra;
        extra.insert(QStringLiteral("project"), projectJson());
        reply(ToolResult::fail(Code::Unsaved,
                               QStringLiteral("未保存の変更があるため、終了しません。project_save で保存するか、捨ててよいなら force: true を付けてください"),
                               extra));
        return;
    }
    QJsonObject data;
    data.insert(QStringLiteral("quitting"), true);
    // 終わったことは、終わった本人は返せない。呼ぶ側（中継サーバー）が、このプロセスが消えるのを待つ
    data.insert(QStringLiteral("pid"), QCoreApplication::applicationPid());
    if (stoppedJobs > 0) {
        data.insert(QStringLiteral("stopped_recreatable_jobs"), stoppedJobs);
    }
    reply(ToolResult::ok(data, QStringLiteral("Kdenlive を終了します")));
    // 応答を送ってから終了する。force の「変更済み」の印は、閉じる直前まで落とさない（閉じられなかった時は戻す）
    QPointer<KdenliveDoc> quitDoc(doc);
    QTimer::singleShot(300, qApp, [force, quitDoc]() {
        ForcedDrop drop;
        if (force && quitDoc && quitDoc->isModified()) {
            drop.doc = quitDoc;
            drop.dropped = true;
            quitDoc->setModified(false);
        }
        // 読み込み中のジョブは画面のスレッドの応答を待つので、閉じる前に終わらせる（待たずに閉じると固まる）
        waitTasksIdle(10000);
        if (pCore && pCore->window()) {
            if (!pCore->window()->close()) {
                drop.restore();
            }
        } else {
            QCoreApplication::quit();
        }
        if (force) {
            // 実行中の処理などで閉じられなかった時の最後の手段（force は、捨ててよいという明示の指示）
            QTimer::singleShot(8000, qApp, []() { QCoreApplication::exit(0); });
        }
    });
}

// ---- undo / redo / history ----

ToolResult toolUndoRedo(const QJsonObject &args, bool undo)
{
    const int steps = argInt(args, QStringLiteral("steps"), 1);
    if (steps < 1 || steps > 100) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("steps は 1〜100 で指定してください"));
    }
    auto stack = pCore->undoStack();
    QJsonArray names;
    for (int i = 0; i < steps; ++i) {
        if (undo ? !stack->canUndo() : !stack->canRedo()) {
            break;
        }
        names.append(undo ? stack->undoText() : stack->redoText());
        if (undo) {
            stack->undo();
        } else {
            stack->redo();
        }
    }
    if (names.isEmpty()) {
        return ToolResult::fail(Code::Failed, undo ? QStringLiteral("これ以上、元に戻せません") : QStringLiteral("これ以上、やり直せません"));
    }
    QJsonObject data;
    data.insert(undo ? QStringLiteral("undone") : QStringLiteral("redone"), names);
    data.insert(QStringLiteral("undo"), undoJson());
    return ToolResult::ok(data);
}

ToolResult toolHistory(const QJsonObject &args)
{
    const int limit = qBound(1, argInt(args, QStringLiteral("limit"), 30), 500);
    auto stack = pCore->undoStack();
    const int count = stack->count();
    QJsonArray items;
    for (int i = qMax(0, count - limit); i < count; ++i) {
        QJsonObject item;
        const QString text = stack->text(i);
        item.insert(QStringLiteral("position"), i + 1); // この項目まで適用した時の undo の位置（index と同じ数え方）
        item.insert(QStringLiteral("text"), text);
        item.insert(QStringLiteral("ai"), text.startsWith(QLatin1String("AI: ")));
        item.insert(QStringLiteral("applied"), i < stack->index());
        items.append(item);
    }
    QJsonObject data;
    data.insert(QStringLiteral("items"), items);
    data.insert(QStringLiteral("index"), stack->index());
    data.insert(QStringLiteral("count"), count);
    return ToolResult::ok(data);
}

// ---- batch ----

ToolResult toolBatch(const QJsonObject &args)
{
    const QJsonValue callsValue = args.value(QStringLiteral("calls"));
    if (!callsValue.isArray() || callsValue.toArray().isEmpty()) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("calls に、呼び出し（{tool, arguments}）の配列を指定してください"));
    }
    const QJsonArray calls = callsValue.toArray();
    // 外側の batch 自身を入れ子にしない（取り消しの範囲が分かりにくくなる）
    for (const QJsonValue &c : calls) {
        if (c.toObject().value(QStringLiteral("tool")).toString() == QLatin1String("batch")) {
            return ToolResult::fail(Code::BadArgument, QStringLiteral("batch の中で batch は呼べません"));
        }
    }
    const QString title = argString(args, QStringLiteral("title"));
    UndoMacro macro(title.isEmpty() ? QStringLiteral("まとめて編集（%1件）").arg(calls.size()) : title);
    QJsonArray results;
    for (int i = 0; i < calls.size(); ++i) {
        const QJsonObject call = calls.at(i).toObject();
        const QString tool = call.value(QStringLiteral("tool")).toString();
        const ToolResult result = runInnerTool(tool, call.value(QStringLiteral("arguments")).toObject());
        if (result.isError) {
            macro.rollback();
            QJsonObject extra;
            extra.insert(QStringLiteral("failed_index"), i);
            extra.insert(QStringLiteral("failed_tool"), tool);
            extra.insert(QStringLiteral("inner_error"), result.data);
            extra.insert(QStringLiteral("results_before_failure"), results);
            extra.insert(QStringLiteral("rolled_back"), true);
            return ToolResult::fail(result.data.value(QStringLiteral("code")).toString(Code::Failed),
                                    QStringLiteral("batch の %1 番目（%2）が失敗したため、それまでの操作を取り消しました: %3")
                                        .arg(i + 1)
                                        .arg(tool, result.data.value(QStringLiteral("message")).toString()),
                                    extra);
        }
        QJsonObject entry;
        entry.insert(QStringLiteral("tool"), tool);
        entry.insert(QStringLiteral("result"), result.data);
        results.append(entry);
    }
    macro.commit();
    QJsonObject data;
    data.insert(QStringLiteral("results"), results);
    data.insert(QStringLiteral("undo"), undoJson());
    return ToolResult::ok(data, QStringLiteral("%1 件の操作を、undo 1回にまとめて実行しました").arg(calls.size()));
}

} // namespace

void registerProjectTools(ToolRegistry &registry)
{
    using namespace Schema;
    {
        ToolDef d;
        d.name = QStringLiteral("kdenlive_status");
        d.description = QStringLiteral(
            "Kdenlive の状態を返す: "
            "バージョン・pid・待ち受けのポート・開いているプロジェクト（保存先・未保存か・解像度・fps・長さ）・開いているダイアログ・undo の位置。"
            "ダイアログが開いていても答える。何かを始める前の確認に使う。");
        d.inputSchema = object({});
        d.readOnly = true;
        d.needsProject = false;
        d.sync = toolStatus;
        registry.add(d);
    }
    {
        ToolDef d;
        d.name = QStringLiteral("dialog_respond");
        d.description = QStringLiteral("開いているダイアログ（kdenlive_status の dialog に題名・本文・ボタンの名前が出る）のボタンを、名前で押す。"
                                       "起動時の「File Recovery」（Auto-saved file exists. Do you want to recover "
                                       "now?）のように、開いている間は他の編集ツールが DIALOG_OPEN / BUSY になるダイアログを閉じるのに使う。"
                                       "どのボタンを押すか（回復する・しないなど）は自動では決めない。本文を読んで、呼ぶ側が選ぶ。"
                                       "押した後の結果（ダイアログが閉じたか、次のダイアログが出たか）は kdenlive_status で確かめる");
        d.inputSchema = object(
            {{QStringLiteral("button"), str(QStringLiteral("押すボタンの名前（kdenlive_status の dialog.buttons のとおり。大文字小文字は区別しない）"))}},
            {QStringLiteral("button")});
        // ダイアログが開いていても答える必要があるので readOnly 扱い（ディスパッチャーがモーダルの間も受け付ける）。実際にはボタンを押すので sideEffects
        // を付ける
        d.readOnly = true;
        d.sideEffects = true;
        d.needsProject = false;
        d.sync = toolDialogRespond;
        registry.add(d);
    }
    {
        ToolDef d;
        d.name = QStringLiteral("app_quit");
        d.description =
            QStringLiteral("Kdenlive を終了する。未保存の変更があれば UNSAVED を返して終了しない（project_save で保存するか、捨ててよい時だけ force: true）。"
                           "中継サーバー経由では、プロセスが消えるまで待って quit・exited・waited_seconds を返す（消えなければ exited: false・pid・reason）。"
                           "窓口へ直接つなぐ時は待たずに pid を返すので、そのプロセスが消えるのを待つ");
        d.inputSchema = object({{QStringLiteral("force"), boolean(QStringLiteral("true なら未保存の変更を捨てて終了する"))},
                                {QStringLiteral("wait"), boolean(QStringLiteral("プロセスが消えるまで待つか（待つのは中継サーバー）。省略は true"))},
                                {QStringLiteral("timeout_sec"), integer(QStringLiteral("待つ秒数 1〜300（中継サーバー）。省略は 60"))}});
        d.needsProject = false;
        d.async = toolAppQuit;
        registry.add(d);
    }
    {
        ToolDef d;
        d.name = QStringLiteral("project_profiles");
        d.description = QStringLiteral(
            "使えるプロジェクトのプロファイル（解像度・fps の組）を返す。width・height・fps で絞れる。project_new の profile に path を渡せる。");
        d.inputSchema = object({{QStringLiteral("width"), integer(QStringLiteral("横幅で絞る"))},
                                {QStringLiteral("height"), integer(QStringLiteral("縦で絞る"))},
                                {QStringLiteral("fps"), num(QStringLiteral("fps で絞る（例: 29.97）"))},
                                {QStringLiteral("limit"), integer(QStringLiteral("最大件数（既定 50）"))}});
        d.readOnly = true;
        d.needsProject = false;
        d.sync = toolProfiles;
        registry.add(d);
    }
    {
        ToolDef d;
        d.name = QStringLiteral("project_new");
        d.description = QStringLiteral(
            "新しいプロジェクトを作る。解像度と fps（width・height・fps）か、プロファイルの path（profile）で指定する。"
            "今のプロジェクトに未保存の変更があれば UNSAVED を返して作らない（force: true で捨てる）。トラック数は video_tracks・audio_tracks で指定できる。");
        d.inputSchema =
            object({{QStringLiteral("width"), integer(QStringLiteral("横幅（例: 1920）"))},
                    {QStringLiteral("height"), integer(QStringLiteral("縦（例: 1080）"))},
                    {QStringLiteral("fps"), num(QStringLiteral("フレームレート（例: 60、29.97）"))},
                    {QStringLiteral("profile"), str(QStringLiteral("プロファイルの path（project_profiles の値）。指定した時は width・height・fps は不要"))},
                    {QStringLiteral("video_tracks"), integer(QStringLiteral("映像トラックの数（既定は Kdenlive の設定）"))},
                    {QStringLiteral("audio_tracks"), integer(QStringLiteral("音声トラックの数（既定は Kdenlive の設定）"))},
                    {QStringLiteral("force"), boolean(QStringLiteral("true なら未保存の変更を捨てる"))}});
        d.needsProject = false;
        d.mayOpenDialog = true;
        d.sync = toolProjectNew;
        registry.add(d);
    }
    {
        ToolDef d;
        d.name = QStringLiteral("project_open");
        d.description =
            QStringLiteral("既存の .kdenlive プロジェクトを開く。開き終わってから結果を返す。未保存の変更があれば UNSAVED（force: true で捨てる）。");
        d.inputSchema = object({{QStringLiteral("path"), str(QStringLiteral("開く .kdenlive ファイルの絶対パス"))},
                                {QStringLiteral("force"), boolean(QStringLiteral("true なら未保存の変更を捨てる"))}},
                               {QStringLiteral("path")});
        d.needsProject = false;
        d.async = toolProjectOpen;
        registry.add(d);
    }
    {
        ToolDef d;
        d.name = QStringLiteral("project_save");
        d.description =
            QStringLiteral("プロジェクトを保存する。path "
                           "を指定すると、そこへ名前を付けて保存する（フォルダは作る。別のファイルが既にあれば、overwrite: true が無い限り拒否する）。"
                           "省略すると今の保存先へ上書きする。");
        d.inputSchema = object({{QStringLiteral("path"), str(QStringLiteral("保存先の絶対パス（.kdenlive）。省略で今の保存先"))},
                                {QStringLiteral("overwrite"), boolean(QStringLiteral("path に別のファイルが既にある時、上書きしてよいか。省略は false"))}});
        d.mayOpenDialog = true;
        d.sync = toolProjectSave;
        registry.add(d);
    }
    {
        ToolDef d;
        d.name = QStringLiteral("undo");
        d.description = QStringLiteral("直前の操作を元に戻す（利用者の手作業も含む履歴を戻す）。steps で複数回。AI の編集ツール1回は undo 1回。");
        d.inputSchema = object({{QStringLiteral("steps"), integer(QStringLiteral("戻す回数（既定 1）"))}});
        d.sync = [](const QJsonObject &a) { return toolUndoRedo(a, true); };
        registry.add(d);
    }
    {
        ToolDef d;
        d.name = QStringLiteral("redo");
        d.description = QStringLiteral("元に戻した操作をやり直す。steps で複数回。");
        d.inputSchema = object({{QStringLiteral("steps"), integer(QStringLiteral("やり直す回数（既定 1）"))}});
        d.sync = [](const QJsonObject &a) { return toolUndoRedo(a, false); };
        registry.add(d);
    }
    {
        ToolDef d;
        d.name = QStringLiteral("history");
        d.description = QStringLiteral("undo の履歴を返す。AI が行った操作の題名は「AI: 」で始まる（ai: true）。applied は今も適用されているか。");
        d.inputSchema = object({{QStringLiteral("limit"), integer(QStringLiteral("新しい方から数えた最大件数（既定 30）"))}});
        d.readOnly = true;
        d.sync = toolHistory;
        registry.add(d);
    }
    {
        ToolDef d;
        d.name = QStringLiteral("batch");
        d.description = QStringLiteral(
            "編集ツールの呼び出しを配列で受け、1つのまとまり（undo 1回）として順に実行する。途中で失敗したら、そこまでをすべて取り消して失敗を返す。"
            "batch・project_new・project_open・project_save・app_quit・media_import は中に入れられない。");
        d.inputSchema = object({{QStringLiteral("calls"), array(object({{QStringLiteral("tool"), str(QStringLiteral("ツール名（例: timeline_insert）"))},
                                                                        {QStringLiteral("arguments"), any(QStringLiteral("そのツールの引数（オブジェクト）"))}},
                                                                       {QStringLiteral("tool")}),
                                                                QStringLiteral("順に実行する呼び出し"))},
                                {QStringLiteral("title"), str(QStringLiteral("undo の履歴に出す題名（「AI: 」は自動で付く）"))}},
                               {QStringLiteral("calls")});
        d.sync = toolBatch;
        registry.add(d);
    }
}

} // namespace AiControl
