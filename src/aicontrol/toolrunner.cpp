/*
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "toolcore.h"

#include "core.h"
#include "doc/docundostack.hpp"
#include "doc/kdenlivedoc.h"
#include "project/projectmanager.h"
#include "timeline2/model/timelineitemmodel.hpp"

#include <QApplication>
#include <QUndoCommand>
#include <QWidget>

namespace AiControl {

ServerInfo &serverInfo()
{
    static ServerInfo info;
    return info;
}

QJsonObject dialogInfo()
{
    QJsonObject info;
    QWidget *modal = QApplication::activeModalWidget();
    info.insert(QStringLiteral("open"), modal != nullptr);
    if (modal) {
        info.insert(QStringLiteral("title"), modal->windowTitle());
        info.insert(QStringLiteral("class"), QString::fromLatin1(modal->metaObject()->className()));
    }
    return info;
}

ToolResult dialogOpenResult()
{
    const QJsonObject info = dialogInfo();
    const QString title = info.value(QStringLiteral("title")).toString();
    QJsonObject extra;
    extra.insert(QStringLiteral("dialog_title"), title);
    extra.insert(QStringLiteral("dialog_class"), info.value(QStringLiteral("class")).toString());
    return ToolResult::fail(Code::DialogOpen,
                            QStringLiteral("Kdenlive でダイアログ（%1）が開いているため、編集できません。利用者に、このダイアログを閉じるよう伝えてください")
                                .arg(title.isEmpty() ? QStringLiteral("題名なし") : title),
                            extra);
}

std::optional<ToolResult> checkProject()
{
    if (!pCore || !pCore->projectManager() || !pCore->projectManager()->current()) {
        return ToolResult::fail(Code::NoProject, QStringLiteral("プロジェクトが開かれていません。project_new か project_open を先に呼んでください"));
    }
    KdenliveDoc *doc = pCore->projectManager()->current();
    if (doc->loading) {
        return ToolResult::fail(Code::NotReady, QStringLiteral("プロジェクトの読み込み中です。少し待ってからもう一度呼んでください"));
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
    if (def->needsProject) {
        if (auto problem = checkProject()) {
            return *problem;
        }
    }
    return def->sync(args);
}

} // namespace AiControl
