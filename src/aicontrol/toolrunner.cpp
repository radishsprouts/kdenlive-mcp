/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "calllog.h"
#include "toolcore.h"

#include "core.h"
#include "doc/docundostack.hpp"
#include "doc/kdenlivedoc.h"
#include "project/projectmanager.h"
#include "timeline2/model/timelineitemmodel.hpp"

#include <QApplication>
#include <QJsonArray>
#include <QLabel>
#include <QMessageBox>
#include <QProgressDialog>
#include <QPushButton>
#include <QUndoCommand>
#include <QWidget>

namespace AiControl {

ServerInfo &serverInfo()
{
    static ServerInfo info;
    return info;
}

/** ショートカットの「&」を除いたボタンの文字 */
static QString plainButtonText(const QAbstractButton *button)
{
    QString text = button->text();
    text.remove(QLatin1Char('&'));
    return text.trimmed();
}

QList<QPushButton *> dialogButtons(QWidget *dialog)
{
    QList<QPushButton *> out;
    if (!dialog) {
        return out;
    }
    const QList<QPushButton *> all = dialog->findChildren<QPushButton *>();
    for (QPushButton *button : all) {
        if (button->isVisible() && !plainButtonText(button).isEmpty()) {
            out.append(button);
        }
    }
    return out;
}

QString dialogButtonText(const QPushButton *button)
{
    return plainButtonText(button);
}

QJsonObject dialogInfo()
{
    QJsonObject info;
    QWidget *modal = QApplication::activeModalWidget();
    info.insert(QStringLiteral("open"), modal != nullptr);
    if (modal) {
        info.insert(QStringLiteral("title"), modal->windowTitle());
        info.insert(QStringLiteral("class"), QString::fromLatin1(modal->metaObject()->className()));
        // 本文: QMessageBox は本文と補足、それ以外は見えているラベルの文字
        QStringList texts;
        if (auto *box = qobject_cast<QMessageBox *>(modal)) {
            texts << box->text();
            if (!box->informativeText().isEmpty()) {
                texts << box->informativeText();
            }
        } else {
            const QList<QLabel *> labels = modal->findChildren<QLabel *>();
            for (const QLabel *label : labels) {
                if (label->isVisible() && !label->text().trimmed().isEmpty()) {
                    texts << label->text().trimmed();
                }
            }
        }
        info.insert(QStringLiteral("text"), texts.join(QLatin1Char('\n')));
        QJsonArray buttons;
        const QList<QPushButton *> found = dialogButtons(modal);
        for (const QPushButton *button : found) {
            buttons.append(dialogButtonText(button));
        }
        info.insert(QStringLiteral("buttons"), buttons);
    }
    return info;
}

/** プロジェクトを読み込み中か（起動時の自動オープン・project_open・メニューから開く操作の最中。古い文書を閉じてから新しい文書が立つまでの文書が無い間も含む）
 */
bool projectLoading()
{
    if (!pCore || !pCore->projectManager()) {
        return false;
    }
    if (pCore->projectManager()->isOpeningFile()) {
        return true;
    }
    KdenliveDoc *doc = pCore->projectManager()->current();
    return doc && doc->loading;
}

namespace {
/** 読み込みの進み具合（今の段の記録）。GUI のスレッドだけが触る */
struct LoadingState
{
    QString stage;
    QString current;
    int total{0};
    int done{0};
};
LoadingState &loadingState()
{
    static LoadingState state;
    return state;
}
} // namespace

void connectLoadingProgress()
{
    static bool connected = false;
    if (connected || !pCore) {
        return;
    }
    connected = true;
    QObject::connect(
        pCore.get(), &Core::loadingMessageNewStage, qApp,
        [](const QString &message, int max) {
            LoadingState &s = loadingState();
            if (!message.isEmpty()) {
                s.stage = message;
            }
            if (max > -1) {
                s.total = max;
                s.done = 0;
                s.current.clear();
            }
        },
        Qt::DirectConnection);
    QObject::connect(pCore.get(), &Core::loadingMessageIncrease, qApp, []() { loadingState().done++; }, Qt::DirectConnection);
    QObject::connect(pCore.get(), &Core::loadingMessageHide, qApp, []() { loadingState() = LoadingState(); }, Qt::DirectConnection);
}

void setLoadingCurrentItem(const QString &name)
{
    loadingState().current = name;
}

QJsonObject loadingProgressJson()
{
    QJsonObject o;
    if (!projectLoading()) {
        return o;
    }
    const LoadingState &s = loadingState();
    const int total = qMax(s.total, 0);
    const int done = qBound(0, s.done, total > 0 ? total : s.done);
    o.insert(QStringLiteral("percent"), total > 0 ? qMin(100, done * 100 / total) : 0);
    o.insert(QStringLiteral("done"), done);
    o.insert(QStringLiteral("total"), total);
    o.insert(QStringLiteral("current"), s.current);
    o.insert(QStringLiteral("stage"), s.stage);
    return o;
}

ToolResult dialogOpenResult()
{
    const QJsonObject info = dialogInfo();
    const QString title = info.value(QStringLiteral("title")).toString();
    QJsonObject extra;
    extra.insert(QStringLiteral("dialog_title"), title);
    extra.insert(QStringLiteral("dialog_class"), info.value(QStringLiteral("class")).toString());
    // 読み込みの進み具合のダイアログは、待てば自分で消える。利用者の操作は要らないので BUSY（待って呼び直す）で答える
    if (qobject_cast<QProgressDialog *>(QApplication::activeModalWidget()) || projectLoading()) {
        extra.insert(QStringLiteral("retry_after_seconds"), 2);
        return ToolResult::fail(
            Code::Busy,
            QStringLiteral("Kdenlive がプロジェクトを読み込み中です（%1）。利用者の操作は要りません。2 秒ほど待ってから同じ呼び出しをやり直してください。"
                           "kdenlive_status の project.loading が false になり dialog.open が false になれば編集できます")
                .arg(title.isEmpty() ? QStringLiteral("進み具合のダイアログ") : title),
            extra);
    }
    return ToolResult::fail(Code::DialogOpen,
                            QStringLiteral("Kdenlive でダイアログ（%1）が開いているため、編集できません。利用者に、このダイアログを閉じるよう伝えてください")
                                .arg(title.isEmpty() ? QStringLiteral("題名なし") : title),
                            extra);
}

std::optional<ToolResult> checkProject()
{
    if (projectLoading()) {
        QJsonObject extra;
        extra.insert(QStringLiteral("retry_after_seconds"), 2);
        return ToolResult::fail(
            Code::Busy, QStringLiteral("プロジェクトの読み込み中です。利用者の操作は要りません。2 秒ほど待ってから同じ呼び出しをやり直してください"), extra);
    }
    if (!pCore || !pCore->projectManager() || !pCore->projectManager()->current()) {
        return ToolResult::fail(Code::NoProject, QStringLiteral("プロジェクトが開かれていません。project_new か project_open を先に呼んでください"));
    }
    KdenliveDoc *doc = pCore->projectManager()->current();
    if (doc->loading) {
        QJsonObject extra;
        extra.insert(QStringLiteral("retry_after_seconds"), 2);
        return ToolResult::fail(
            Code::Busy, QStringLiteral("プロジェクトの読み込み中です。利用者の操作は要りません。2 秒ほど待ってから同じ呼び出しをやり直してください"), extra);
    }
    if (!pCore->projectManager()->getTimeline()) {
        return ToolResult::fail(Code::NoProject, QStringLiteral("タイムラインが開かれていません"));
    }
    return std::nullopt;
}

namespace {
/** 履歴に残さない空のコマンド。push すると、取り消した後のやり直し用の履歴を捨てる */
class DiscardCommand : public QUndoCommand
{
public:
    DiscardCommand() = default;
    void redo() override { setObsolete(true); }
};

/** ツールの処理が動いている間、本体が人に確かめるダイアログを開かないようにする（開くと呼び出しが返らない） */
class UnattendedScope
{
public:
    UnattendedScope()
        : m_previous(pCore->isUnattended())
    {
        pCore->setUnattended(true);
    }
    ~UnattendedScope() { pCore->setUnattended(m_previous); }
    Q_DISABLE_COPY_MOVE(UnattendedScope)

private:
    const bool m_previous;
};
} // namespace

UndoMacro::UndoMacro(const QString &title)
{
    pCore->undoStack()->beginMacro(QStringLiteral("AI: ") + title);
}

UndoMacro::~UndoMacro()
{
    if (!m_done) {
        rollback();
    }
}

void UndoMacro::commit()
{
    if (m_done) {
        return;
    }
    m_done = true;
    auto stack = pCore->undoStack();
    stack->endMacro();
    const QUndoCommand *macro = stack->command(stack->index() - 1);
    if (macro && macro->childCount() == 0) {
        // 何も積まれなかった。空の履歴を残さない
        stack->undo();
        stack->push(new DiscardCommand);
    }
}

void UndoMacro::rollback()
{
    if (m_done) {
        return;
    }
    m_done = true;
    auto stack = pCore->undoStack();
    stack->endMacro();
    stack->undo();
    stack->push(new DiscardCommand);
}

ToolResult runSyncTool(const ToolDef &def, const QJsonObject &args)
{
    if (!def.sync) {
        return ToolResult::fail(Code::Failed, QStringLiteral("このツールは同期では実行できません: %1").arg(def.name));
    }
    const UnattendedScope unattended;
    // Kdenlive は例外を無効にしてビルドされる（-fno-exceptions）ので、例外の捕捉はしない
    if (!def.edits) {
        return def.sync(args);
    }
    UndoMacro macro(def.undoTitle.isEmpty() ? def.name : def.undoTitle);
    ToolResult result = def.sync(args);
    if (result.isError) {
        macro.rollback();
    } else {
        macro.commit();
    }
    return result;
}

ToolResult runInnerTool(const QString &name, const QJsonObject &args)
{
    const ToolDef *def = ToolRegistry::instance().find(name);
    if (!def) {
        return ToolResult::fail(Code::NotFound, QStringLiteral("不明なツールです: %1").arg(name));
    }
    if (def->async || def->mayOpenDialog || !def->sync) {
        return ToolResult::fail(Code::BadArgument, QStringLiteral("batch の中では使えないツールです（長い処理かダイアログを出しうる処理）: %1").arg(name));
    }
    if (auto problem = validateArguments(*def, args)) {
        return *problem;
    }
    if (def->needsProject) {
        if (auto problem = checkProject()) {
            return *problem;
        }
    }
    CallLog::inner(name, args);
    const UnattendedScope unattended;
    return def->sync(args);
}

} // namespace AiControl
