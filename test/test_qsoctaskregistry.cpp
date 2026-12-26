// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#include "agent/qsocbashtasksource.h"
#include "agent/qsoclooptasksource.h"
#include "agent/qsocsubagenttasksource.h"
#include "agent/services/qsocloopscheduler.h"
#include "common/qsoctaskregistry.h"
#include "common/qsoctasksource.h"
#include "qsoc_test.h"
#include "tui/qtuitaskoverlay.h"
#include "tui/qtuitodolist.h"

#include <QObject>
#include <QSignalSpy>
#include <QtTest>

namespace {

/* Minimal in-memory source for registry-aggregation tests so the cases
 * do not depend on scheduler or bash tool wiring. */
class FakeTaskSource : public QSocTaskSource
{
public:
    QString              tag;
    QList<QSocTask::Row> rows;
    QString              tailContent;
    bool                 killReturn = true;
    QString              lastKilledId;

    QString sourceTag() const override { return tag; }

    QList<QSocTask::Row> listTasks() const override { return rows; }

    QString tailFor(const QString &id, int /*maxBytes*/) const override
    {
        for (const auto &row : rows) {
            if (row.id == id)
                return tailContent;
        }
        return QString();
    }

    bool killTask(const QString &id) override
    {
        lastKilledId = id;
        if (killReturn) {
            rows.removeIf([&](const QSocTask::Row &row) { return row.id == id; });
            emit tasksChanged();
        }
        return killReturn;
    }

    void notifyChanged() { emit tasksChanged(); }
};

QSocTask::Row makeRow(
    const QString &id, QSocTask::Status status = QSocTask::Status::Running, qint64 startedAt = 0)
{
    QSocTask::Row row;
    row.id          = id;
    row.label       = QStringLiteral("label-%1").arg(id);
    row.summary     = QStringLiteral("summary-%1").arg(id);
    row.kind        = QSocTask::Kind::Loop;
    row.status      = status;
    row.startedAtMs = startedAt;
    row.canKill     = true;
    return row;
}

QString screenText(const QTuiScreen &screen)
{
    QString text;
    for (int y = 0; y < screen.height(); ++y) {
        for (int x = 0; x < screen.width(); ++x)
            text += screen.at(x, y).text();
        text += QLatin1Char('\n');
    }
    return text;
}

QString renderText(QTuiTaskOverlay &overlay, int width = 80)
{
    overlay.setTerminalWidth(width);
    QTuiScreen screen(width, overlay.lineCount());
    overlay.render(screen, 0, width);
    return screenText(screen);
}

QString previewText(QTuiTaskOverlay &overlay, int width = 67, int available = 25)
{
    QTuiScreen screen(width, overlay.previewHeight(width, available));
    overlay.renderPreview(screen, 0, width, screen.height());
    return screenText(screen);
}

} /* namespace */

class TestQSocTaskRegistry : public QObject
{
    Q_OBJECT

private slots:
    void todoRowsDoNotCountAsBackgroundExecutions()
    {
        QSocTaskRegistry registry;
        FakeTaskSource   source;
        source.tag = "todo";
        auto row   = makeRow("1");
        row.kind   = QSocTask::Kind::Todo;
        row.planId = "session";
        source.rows.append(row);
        registry.registerSource(&source);
        QTuiTaskOverlay overlay;
        overlay.setRegistry(&registry);
        QCOMPARE(overlay.previewHeight(120, 30), 0);
        source.rows.append(makeRow("worker"));
        source.notifyChanged();
        QCOMPARE(registry.activeCount(), 1);
        QTuiScreen screen(120, 10);
        overlay.renderPreview(screen, 0, 120, overlay.previewHeight(120, 30));
        QString text;
        for (int y = 0; y < 10; ++y)
            for (int x = 0; x < 120; ++x)
                text += screen.at(x, y).text();
        QVERIFY(text.contains("label-worker"));
        QVERIFY(!text.contains("label-1"));
        QVERIFY(!text.contains("Plan 0/1"));
    }

    void singleBackgroundTaskAndPlanFitTwoRows()
    {
        QSocTaskRegistry registry;
        FakeTaskSource   source;
        source.tag  = "agent";
        source.rows = {makeRow("past", QSocTask::Status::Failed), makeRow("worker")};
        source.rows.last().waitingForPeer = true;
        registry.registerSource(&source);
        QTuiTaskOverlay overlay;
        overlay.setRegistry(&registry);
        QCOMPARE(overlay.previewHeight(80, 30), 1);
        QCOMPARE(overlay.previewHeight(80, 2), 0);

        QTuiTodoList plan;
        auto         pending = makeRow("2", QSocTask::Status::Pending);
        pending.kind         = QSocTask::Kind::Todo;
        pending.planId       = "session";
        pending.label        = "Run checks";
        auto blocked         = pending;
        blocked.id           = "3";
        blocked.dependsOn    = {"2"};
        plan.setPlanRows({pending, blocked}, true);
        QVERIFY(plan.hasOpenPlan());
        QCOMPARE(plan.lineCount(), 1);
        QTuiScreen screen(80, 2);
        overlay.renderPreview(screen, 0, 80, 1);
        plan.render(screen, 1, 80);
        QString task, todo;
        for (int x = 0; x < 80; ++x) {
            task += screen.at(x, 0).text();
            todo += screen.at(x, 1).text();
        }
        QVERIFY(task.contains("1 failed"));
        QVERIFY(task.contains("waiting"));
        QVERIFY(task.contains("label-worker"));
        QVERIFY(task.contains("Ctrl+B"));
        QVERIFY(todo.contains("0/2"));
        QVERIFY(todo.contains("Pending #2 | Run checks"));
        QVERIFY(todo.contains("#3 needs #2"));
        screen.clear();
        plan.render(screen, 1, 24);
        QVERIFY(screen.toAnsi().contains("Pending #2"));
        pending.status = QSocTask::Status::Completed;
        plan.setPlanRows({pending}, true);
        QVERIFY(!plan.hasOpenPlan());
        source.rows.last().status = QSocTask::Status::Completed;
        source.notifyChanged();
        QCOMPARE(overlay.previewHeight(80, 30), 0);
    }

    void planSummaryUsesTheSnapshotInsteadOfTransientTodos()
    {
        QTuiTodoList widget;
        auto         completed = makeRow("1", QSocTask::Status::Completed);
        completed.kind         = QSocTask::Kind::Todo;
        completed.planId       = "session";
        auto pending           = completed;
        pending.id             = "2";
        pending.status         = QSocTask::Status::Pending;
        widget.setPlanRows({completed, pending});
        widget.addItem({99, "unrelated", "medium", "pending"});
        widget.clearDone();
        QTuiScreen screen(80, 4);
        widget.render(screen, 0, 80);
        QString text;
        for (int x = 0; x < 80; ++x)
            text += screen.at(x, 0).text();
        QVERIFY(text.contains("Plan 1/2 done"));
        QCOMPARE(widget.lineCount(), 2);
        widget.setVisible(false);
        QCOMPARE(widget.lineCount(), 0);
    }

    void planSummaryDistinguishesPendingFromActiveWork()
    {
        QTuiTodoList widget;
        const auto   renderPlan = [&](const QList<QSocTask::Row> &rows, int width = 60) {
            widget.setPlanRows(rows);
            QTuiScreen screen(width, 2);
            widget.render(screen, 0, width);
            QString text;
            for (int y = 0; y < 2; ++y)
                for (int x = 0; x < width; ++x)
                    text += screen.at(x, y).text();
            return text;
        };
        auto waiting      = makeRow("1", QSocTask::Status::Pending);
        waiting.kind      = QSocTask::Kind::Todo;
        waiting.planId    = "session";
        waiting.dependsOn = {"2"};
        waiting.summary   = "Waiting for #2";
        auto ready        = waiting;
        ready.id          = "2";
        ready.label       = "Run checks";
        ready.dependsOn   = {"3"};
        ready.summary     = "Ready";
        auto done         = ready;
        done.id           = "3";
        done.dependsOn.clear();
        done.status        = QSocTask::Status::Completed;
        const QString text = renderPlan({waiting, ready, done});
        QVERIFY(text.contains("Plan 1/3 done | 1 ready | 1 blocked"));
        QVERIFY(text.contains("Pending #2 | Run checks"));
        QVERIFY(text.contains("#1 needs #2"));
        QVERIFY(!text.contains("In progress"));
        QVERIFY(!text.contains("Ready #"));
        QVERIFY(text.contains("Ctrl+B"));
        QVERIFY(renderPlan({ready, done}).contains("Pending #2 | Run checks"));
        QVERIFY(renderPlan({waiting}).contains("#1 needs #2"));
        waiting.summary   = "Ready";
        waiting.dependsOn = {"3", "2"};
        ready.label       = QString(80, QChar('x'));
        const auto narrow = renderPlan({waiting, ready, done}, 24);
        QVERIFY(narrow.contains("1/3 1 ready 1 blocked"));
        QVERIFY(narrow.contains("Pending #2"));
        QVERIFY(renderPlan({waiting, ready, done}).contains("#1 needs #2"));
        auto unblocked     = ready;
        unblocked.status   = QSocTask::Status::Completed;
        const auto updated = renderPlan({waiting, unblocked, done});
        QVERIFY(updated.contains("2/3 done | 1 ready"));
        QVERIFY(!updated.contains("blocked"));
        auto running      = ready;
        running.id        = "4";
        running.status    = QSocTask::Status::Running;
        running.summary   = "In progress";
        const auto marked = renderPlan({ready, running, done});
        QVERIFY(marked.contains("#4 marked in progress"));
        QVERIFY(marked.contains("1 ready | 1 marked"));
        QVERIFY(!marked.contains("Running"));
        auto error    = waiting;
        error.id      = "error";
        error.status  = QSocTask::Status::Failed;
        error.summary = "Cyclic dependency";
        QVERIFY(renderPlan({error, running}).contains("Cyclic dependency"));
        QVERIFY(renderPlan({done}).contains("Plan complete 1/1 | Ctrl+B"));
        QVERIFY(renderPlan({done}, 14).contains("Plan complete"));
        QCOMPARE(widget.lineCount(), 1);
    }

    void dependencyGraphReturnsThroughDetailAndList()
    {
        QSocTaskRegistry registry;
        FakeTaskSource   source;
        source.tag         = "todo";
        source.tailContent = "Completion: verification passes";
        for (int i = 1; i <= 6; ++i) {
            auto row   = makeRow(QString::number(i), QSocTask::Status::Completed);
            row.kind   = QSocTask::Kind::Todo;
            row.planId = "session";
            if (i > 1)
                row.dependsOn.append(QString::number(i - 1));
            source.rows.append(row);
        }
        registry.registerSource(&source);
        FakeTaskSource executions;
        executions.tag   = "agent";
        auto execution   = makeRow("a1", QSocTask::Status::Completed);
        execution.todoId = 1;
        execution.planId = "session";
        executions.rows  = {execution};
        registry.registerSource(&executions);
        QTuiTaskOverlay overlay;
        overlay.setRegistry(&registry);
        overlay.open();
        QVERIFY(renderText(overlay).contains("Plan 6/6 done | Executions: 0 running | 1 done"));
        overlay.handleKey(Qt::Key_G, false);
        QVERIFY(renderText(overlay).contains("Task dependencies"));
        QVERIFY(renderText(overlay).contains("Dependencies connect"));
        overlay.handleKey(Qt::Key_X, false);
        QVERIFY(source.lastKilledId.isEmpty());
        overlay.handleKey(Qt::Key_Return, false);
        QVERIFY(renderText(overlay).contains("Completion: verification passes"));
        QVERIFY(renderText(overlay).contains("1 linked execution records."));
        QVERIFY(!renderText(overlay).contains("pending review"));
        QSocTask::Estimate estimate;
        estimate.summary          = "checking";
        executions.rows[0].status = QSocTask::Status::Running;
        registry.setEstimate("agent", "a1", estimate);
        executions.notifyChanged();
        QVERIFY(renderText(overlay).contains("Estimate: checking (execution a1)"));
        overlay.handleKey(Qt::Key_Escape, false);
        QVERIFY(renderText(overlay).contains("Task dependencies"));
        overlay.handleKey(Qt::Key_Escape, false);
        QCOMPARE(overlay.mode(), QTuiTaskOverlay::Mode::List);
        overlay.handleKey(Qt::Key_Escape, false);
        QCOMPARE(overlay.mode(), QTuiTaskOverlay::Mode::Hidden);
    }

    void cyclicGraphShowsTheProblemAndRemainsNavigable()
    {
        QSocTaskRegistry registry;
        FakeTaskSource   source;
        source.tag = "todo";
        for (int i = 1; i <= 2; ++i) {
            auto row      = makeRow(QString::number(i), QSocTask::Status::Pending);
            row.kind      = QSocTask::Kind::Todo;
            row.dependsOn = {QString::number(3 - i)};
            source.rows.append(row);
        }
        auto error    = makeRow("error", QSocTask::Status::Failed);
        error.kind    = QSocTask::Kind::Todo;
        error.summary = "Dependency cycle: #1, #2, #1";
        source.rows.append(error);
        registry.registerSource(&source);
        QTuiTaskOverlay overlay;
        overlay.setRegistry(&registry);
        overlay.open();
        QVERIFY(renderText(overlay).contains("Plan 0/2 done"));
        QVERIFY(!renderText(overlay).contains("0 running"));
        overlay.handleKey(Qt::Key_G, false);
        QVERIFY(renderText(overlay).contains("Dependency cycle:"));
        overlay.handleKey(Qt::Key_PageDown, false);
        overlay.handleKey(Qt::Key_Home, false);
        QVERIFY(renderText(overlay).contains("Dependency cycle:"));
        overlay.handleKey(Qt::Key_Escape, false);
        QCOMPARE(overlay.mode(), QTuiTaskOverlay::Mode::List);
    }

    void pageNavigation_data()
    {
        QTest::addColumn<int>("width");
        QTest::addColumn<int>("capacity");
        QTest::newRow("table") << 40 << 10;
        QTest::newRow("grid") << 120 << 15;
    }

    void pageNavigation()
    {
        QFETCH(int, width);
        QFETCH(int, capacity);
        QSocTaskRegistry registry;
        FakeTaskSource   source;
        source.tag = "fake";
        for (int i = 0; i < 40; ++i)
            source.rows.append(makeRow(QString::number(i), QSocTask::Status::Running, 40 - i));
        registry.registerSource(&source);
        QTuiTaskOverlay overlay;
        overlay.setRegistry(&registry);
        overlay.setTerminalWidth(width);
        overlay.open();
        overlay.handleKey(Qt::Key_PageDown, false);
        overlay.handleKey(Qt::Key_Return, false);
        QVERIFY(renderText(overlay, width).contains(QStringLiteral("fake / %1").arg(capacity)));
        overlay.handleKey(Qt::Key_Escape, false);
        overlay.handleKey(Qt::Key_PageUp, false);
        overlay.handleKey(Qt::Key_PageUp, false);
        overlay.handleKey(Qt::Key_X, false);
        QCOMPARE(source.lastKilledId, QStringLiteral("0"));
        overlay.handleKey(Qt::Key_End, false);
        overlay.handleKey(Qt::Key_X, false);
        QCOMPARE(source.lastKilledId, QStringLiteral("39"));
        overlay.handleKey(Qt::Key_Home, false);
        overlay.handleKey(Qt::Key_X, false);
        QCOMPARE(source.lastKilledId, QStringLiteral("1"));
    }

    void interruptRequiresAnExplicitConfirmation()
    {
        QTuiTaskOverlay overlay;
        QSignalSpy      confirmed(&overlay, &QTuiTaskOverlay::interruptConfirmed);
        for (const int key :
             {int(Qt::Key_Escape), int(Qt::Key_Return), int(Qt::Key_N), int(Qt::CTRL) | Qt::Key_C}) {
            overlay.confirmInterrupt();
            QCOMPARE(overlay.lineCount(), 2);
            const auto text = renderText(overlay);
            QVERIFY(text.contains(QStringLiteral("[Y] Interrupt")));
            QVERIFY(text.contains(QStringLiteral("[Enter/Esc] Keep running")));
            QVERIFY(text.contains(QStringLiteral("Changes remain")));
            overlay.handleKey(key, false);
            QCOMPARE(overlay.mode(), QTuiTaskOverlay::Mode::Hidden);
            QCOMPARE(confirmed.size(), 0);
        }
        overlay.confirmInterrupt(true);
        QVERIFY(renderText(overlay).contains("Queued input runs next"));
        overlay.handleKey(Qt::Key_X, false);
        QCOMPARE(overlay.mode(), QTuiTaskOverlay::Mode::ConfirmInterrupt);
        overlay.handleKey(Qt::Key_Y, false);
        QCOMPARE(confirmed.size(), 1);
        overlay.handleKey(Qt::Key_Y, false);
        QCOMPARE(confirmed.size(), 1);
    }

    void interruptNeedsVisibleActions()
    {
        QTuiTaskOverlay overlay;
        QSignalSpy      confirmed(&overlay, &QTuiTaskOverlay::interruptConfirmed);
        overlay.confirmInterrupt();
        overlay.handleKey(Qt::Key_Y, false);
        QCOMPARE(confirmed.size(), 0);
        for (int width : {16, 24, 39, 40, 80}) {
            overlay.setMaxHeight(2);
            const auto text = renderText(overlay, width);
            QVERIFY(text.contains("Esc"));
            QVERIFY(text.contains("Y stop") || text.contains("[Y] Interrupt"));
        }
        const auto compact = renderText(overlay, 24);
        QVERIFY(compact.contains("Stop? Changes remain"));
        QVERIFY(compact.contains("Esc continue"));
        for (int height : {1, 0}) {
            overlay.setMaxHeight(height);
            renderText(overlay);
            overlay.handleKey(Qt::Key_Y, false);
            QCOMPARE(confirmed.size(), 0);
        }
        overlay.setMaxHeight(2);
        QVERIFY(renderText(overlay, 12).contains("Esc back"));
        overlay.handleKey(Qt::Key_Y, false);
        QCOMPARE(confirmed.size(), 0);
        overlay.handleKey(Qt::Key_Escape, false);
        QCOMPARE(overlay.mode(), QTuiTaskOverlay::Mode::Hidden);
    }

    void hiddenTaskListCannotStopTheSelection()
    {
        QSocTaskRegistry registry;
        FakeTaskSource   source;
        source.tag = "fake";
        source.rows.append(makeRow("job"));
        registry.registerSource(&source);
        QTuiTaskOverlay overlay;
        overlay.setRegistry(&registry);
        overlay.open();
        overlay.setMaxHeight(4);
        QCOMPARE(overlay.lineCount(), 0);
        overlay.handleKey(Qt::Key_X, false);
        QVERIFY(source.lastKilledId.isEmpty());
        overlay.handleKey(Qt::Key_Escape, false);
        QCOMPARE(overlay.mode(), QTuiTaskOverlay::Mode::Hidden);
    }

    void logReadingSurvivesRefreshAndTaskRemoval()
    {
        QSocTaskRegistry registry;
        FakeTaskSource   source;
        source.tag = "fake";
        source.rows.append(makeRow("log"));
        for (int i = 0; i < 80; ++i)
            source.tailContent += QStringLiteral("line %1\n").arg(i, 3, 10, QLatin1Char('0'));
        registry.registerSource(&source);
        QTuiTaskOverlay overlay;
        overlay.setRegistry(&registry);
        overlay.open();
        overlay.handleKey(Qt::Key_Return, false);
        QVERIFY(renderText(overlay).contains(QStringLiteral("line 079")));
        overlay.handleKey(Qt::Key_PageUp, false);
        const auto before = renderText(overlay).section(QLatin1Char('\n'), 1, 9);
        source.tailContent += QStringLiteral("new output\n");
        source.notifyChanged();
        QCOMPARE(renderText(overlay).section(QLatin1Char('\n'), 1, 9), before);
        source.rows.clear();
        source.notifyChanged();
        QCOMPARE(renderText(overlay).section(QLatin1Char('\n'), 1, 9), before);
        overlay.handleKey(Qt::Key_Home, false);
        QVERIFY(renderText(overlay).contains(QStringLiteral("line 000")));
        overlay.handleKey(Qt::Key_End, false);
        QVERIFY(renderText(overlay).contains(QStringLiteral("new output")));
    }

    /* ---- registry merging ---- */

    void matrixClipsWideTitlesAndPreservesBorders()
    {
        QSocTaskRegistry registry;
        FakeTaskSource   source;
        source.tag = "agent";
        for (int i = 0; i < 64; ++i) {
            auto row  = makeRow(QStringLiteral("a%1").arg(i));
            row.label = QStringLiteral("中文长标题接口兼容性检查与集成验证");
            source.rows.append(row);
        }
        registry.registerSource(&source);
        QTuiTaskOverlay overlay;
        overlay.setRegistry(&registry);
        overlay.setMaxHeight(14);
        overlay.setTerminalWidth(120);
        overlay.open();
        QTuiScreen screen(120, 24);
        overlay.render(screen, 0, 120);
        for (int y = 1; y < overlay.lineCount() - 1; ++y) {
            QCOMPARE(screen.at(0, y).character, QChar('|'));
            QCOMPARE(screen.at(119, y).character, QChar('|'));
        }
        for (int x = 0; x < 120; ++x)
            QCOMPARE(screen.at(x, 14).character, QChar(' '));
        overlay.handleKey(Qt::Key_V, false);
        screen.clear();
        overlay.render(screen, 0, 120);
        QString title;
        for (int x = 0; x < 120; ++x)
            title += screen.at(x, 0).character;
        QVERIFY(title.contains(QStringLiteral("Table")));

        overlay.setMaxHeight(4);
        QCOMPARE(overlay.lineCount(), 0);
        overlay.setMaxHeight(14);
        QVERIFY(overlay.lineCount() > 0);
    }

    void previewReclaimsFinishedRows()
    {
        using QSocTask::Status;
        QSocTaskRegistry registry;
        FakeTaskSource   source;
        source.tag = "bg";
        for (int i = 0; i < 22; ++i)
            source.rows.append(
                makeRow(QString::number(i), i < 3 ? Status::Failed : Status::Completed));
        registry.registerSource(&source);
        QTuiTaskOverlay overlay;
        overlay.setRegistry(&registry);
        QCOMPARE(overlay.previewHeight(67, 25), 0);

        const auto firstJob = source.rows.size();
        for (int i = 0; i < 5; ++i)
            source.rows.append(makeRow(QStringLiteral("run%1").arg(i)));
        source.notifyChanged();
        QCOMPARE(overlay.previewHeight(67, 25), 6);
        const QString text = previewText(overlay);
        QVERIFY(text.contains("5 running"));
        QVERIFY(text.contains("! 3 failed"));
        QVERIFY(text.contains("19 done"));
        QCOMPARE(text.count("Ctrl+B"), 1);
        QCOMPARE(text.count("label-run"), 5);
        QVERIFY(!text.contains("bg/0"));

        for (int i = 5; i < 15; ++i)
            source.rows.append(makeRow(QStringLiteral("run%1").arg(i)));
        source.notifyChanged();
        QCOMPARE(overlay.previewHeight(67, 25), 8);
        const QString crowded = previewText(overlay);
        QVERIFY(crowded.contains("15 running (7 shown)"));
        QCOMPARE(crowded.count("label-run"), 7);
        QVERIFY(!crowded.contains("label-run7"));
        QCOMPARE(previewText(overlay, 120).count("label-run"), 15);

        const QString narrow = previewText(overlay, 38);
        QVERIFY(narrow.contains("15 running (7 shown)"));
        QVERIFY(narrow.contains("!3"));
        QVERIFY(narrow.contains("Ctrl+B"));

        source.rows[firstJob].status = Status::Completed;
        source.notifyChanged();
        const QString next = previewText(overlay);
        QVERIFY(!next.contains("label-run0"));
        QVERIFY(next.contains("label-run7"));
        QVERIFY(next.indexOf("label-run1") < next.indexOf("label-run7"));
    }

    void previewSeparatesWaitingAndKeepsCommandEnds()
    {
        using QSocTask::Status;
        QSocTaskRegistry registry;
        FakeTaskSource   source;
        source.tag          = "bg";
        auto plan           = makeRow("plan");
        plan.kind           = QSocTask::Kind::Todo;
        auto peer           = makeRow("peer");
        peer.waitingForPeer = true;
        auto job            = makeRow("job");
        job.kind            = QSocTask::Kind::BackgroundBash;
        job.label           = QStringLiteral("build ") + QString(60, QChar(u'界')) + " target";
        source.rows
            = {plan, peer, makeRow("slow", Status::Stuck), makeRow("queue", Status::Pending), job};
        registry.registerSource(&source);
        QTuiTaskOverlay overlay;
        overlay.setRegistry(&registry);
        const auto lines = previewText(overlay).split('\n');
        QCOMPARE(lines.size(), 6);
        QVERIFY(lines[0].contains("1 running"));
        QVERIFY(lines[0].contains("1 waiting"));
        QVERIFY(lines[0].contains("1 stuck"));
        QVERIFY(lines[1].contains("bg/job"));
        QVERIFY(lines[1].contains("build"));
        QVERIFY(lines[1].contains("target"));
        QVERIFY(lines[2].contains("stuck"));
        QVERIFY(lines[3].contains("waiting"));
        QVERIFY(lines[4].contains("queued"));

        overlay.open();
        QVERIFY(renderText(overlay, 67).section('\n', 2, 2).contains("target"));
        overlay.handleKey(Qt::Key_V, false);
        QVERIFY(renderText(overlay, 120).section('\n', 2, 2).contains("target"));
    }

    void openListKeepsOrderUntilClosed()
    {
        using QSocTask::Status;
        QSocTaskRegistry registry;
        FakeTaskSource   source;
        source.tag  = "bg";
        source.rows = {makeRow("first"), makeRow("second"), makeRow("past", Status::Completed)};
        registry.registerSource(&source);
        QTuiTaskOverlay overlay;
        overlay.setRegistry(&registry);
        overlay.open();
        source.rows[0].status = Status::Completed;
        source.rows.append(makeRow("third", Status::Running, 100));
        source.notifyChanged();
        const QString list = renderText(overlay);
        QVERIFY(list.section('\n', 2, 2).contains("> [+] bg/first"));
        QVERIFY(list.section('\n', 3, 3).contains("bg/second"));
        QVERIFY(list.section('\n', 5, 5).contains("bg/third"));
        overlay.close();
        const QString preview = previewText(overlay);
        QVERIFY(!preview.contains("bg/first"));
        QVERIFY(preview.contains("bg/third"));
        overlay.open();
        const QString reopened = renderText(overlay);
        QVERIFY(reopened.section('\n', 2, 2).contains("bg/second"));
        QVERIFY(reopened.section('\n', 3, 3).contains("bg/third"));
        QVERIFY(reopened.section('\n', 4, 4).contains("bg/first"));
        overlay.handleKey(Qt::Key_X, false);
        QCOMPARE(source.lastKilledId, QString("second"));
    }

    void matrixAnimationStopsForTerminalTasks()
    {
        QSocTaskRegistry registry;
        FakeTaskSource   source;
        source.tag = "agent";
        source.rows
            = {makeRow("run", QSocTask::Status::Running),
               makeRow("queued", QSocTask::Status::Pending)};
        registry.registerSource(&source);
        QTuiTaskOverlay overlay;
        overlay.setRegistry(&registry);
        QTuiScreen first(80, 12);
        overlay.renderPreview(first, 0, 80, 4);
        QCOMPARE(first.at(1, 1).character, QChar('-'));
        QCOMPARE(first.at(41, 1).character, QChar('.'));
        overlay.tick();
        QTuiScreen next(80, 12);
        overlay.renderPreview(next, 0, 80, 4);
        QCOMPARE(next.at(1, 1).character, QChar('\\'));
        QCOMPARE(next.at(41, 1).character, QChar('.'));
        source.rows[0].status = QSocTask::Status::Failed;
        source.notifyChanged();
        overlay.tick();
        next.clear();
        overlay.renderPreview(next, 0, 80, 4);
        QCOMPARE(next.at(1, 1).character, QChar('.'));
        QVERIFY(screenText(next).contains("1 failed"));
        QVERIFY(!screenText(next).contains("label-run"));
        overlay.setAnimationEnabled(false);
        source.rows[0].status = QSocTask::Status::Running;
        source.notifyChanged();
        overlay.tick();
        next.clear();
        overlay.renderPreview(next, 0, 80, 4);
        QCOMPARE(next.at(1, 1).character, QChar('*'));
        source.rows[0].waitingForPeer = true;
        source.notifyChanged();
        overlay.setAnimationEnabled(true);
        for (int i = 0; i < 8; ++i) {
            overlay.tick();
            next.clear();
            overlay.renderPreview(next, 0, 80, 4);
            QCOMPARE(next.at(1, 1).character, QChar('.'));
        }
        QString summary;
        for (int col = 0; col < 80; ++col)
            summary += next.at(col, 0).character;
        QVERIFY(summary.contains("1 waiting"));
        QVERIFY(summary.contains("1 queued"));
    }

    void matrixNavigationStopsTheSelectedPageMember()
    {
        QSocTaskRegistry registry;
        FakeTaskSource   source;
        source.tag = "agent";
        for (int i = 0; i < 1000; ++i)
            source.rows.append(
                makeRow(QStringLiteral("a%1").arg(i), QSocTask::Status::Running, 1000 - i));
        registry.registerSource(&source);
        QTuiTaskOverlay overlay;
        overlay.setRegistry(&registry);
        overlay.setTerminalWidth(120);
        overlay.setMaxHeight(14);
        overlay.open();
        for (int i = 0; i < 7; ++i)
            overlay.handleKey(Qt::Key_Down, false);
        overlay.handleKey(Qt::Key_Right, false);
        overlay.handleKey(Qt::Key_X, false);
        QCOMPARE(source.lastKilledId, QStringLiteral("a22"));
    }

    void activeCountExcludesTerminalRows()
    {
        QSocTaskRegistry registry;
        FakeTaskSource   src;
        src.tag = "fake";
        for (const auto status :
             {QSocTask::Status::Running,
              QSocTask::Status::Pending,
              QSocTask::Status::Idle,
              QSocTask::Status::Stuck,
              QSocTask::Status::Completed,
              QSocTask::Status::Failed,
              QSocTask::Status::Aborted})
            src.rows.append(makeRow(QSocTask::statusWord(status), status));
        registry.registerSource(&src);
        QCOMPARE(registry.activeCount(), 4);
        QCOMPARE(registry.listAll().size(), 7);
    }

    void selectionSurvivesStatusReordering()
    {
        QSocTaskRegistry registry;
        FakeTaskSource   one;
        FakeTaskSource   two;
        one.tag = "one";
        two.tag = "two";
        one.rows.append(makeRow("same", QSocTask::Status::Running, 200));
        two.rows.append(makeRow("same", QSocTask::Status::Running, 100));
        registry.registerSource(&one);
        registry.registerSource(&two);
        QTuiTaskOverlay overlay;
        overlay.setRegistry(&registry);
        overlay.open();
        one.rows[0].status = QSocTask::Status::Completed;
        one.notifyChanged();
        overlay.handleKey(Qt::Key_X, false);
        QCOMPARE(one.lastKilledId, QString("same"));
        QVERIFY(two.lastKilledId.isEmpty());
    }

    void vanishedSelectionDoesNotStopItsReplacement()
    {
        QSocTaskRegistry registry;
        FakeTaskSource   src;
        src.tag = "fake";
        src.rows
            = {makeRow("first", QSocTask::Status::Running, 200),
               makeRow("second", QSocTask::Status::Running, 100)};
        registry.registerSource(&src);
        QTuiTaskOverlay overlay;
        overlay.setRegistry(&registry);
        overlay.open();
        src.rows.removeFirst();
        src.notifyChanged();
        overlay.handleKey(Qt::Key_X, false);
        QVERIFY(src.lastKilledId.isEmpty());
        overlay.handleKey(Qt::Key_Down, false);
        overlay.handleKey(Qt::Key_X, false);
        QCOMPARE(src.lastKilledId, QString("second"));
    }

    void singleSourceListsAllRows()
    {
        QSocTaskRegistry registry;
        FakeTaskSource   src;
        src.tag = "fake";
        src.rows.append(makeRow("a", QSocTask::Status::Running, 100));
        src.rows.append(makeRow("b", QSocTask::Status::Pending, 200));
        registry.registerSource(&src);

        const auto rows = registry.listAll();
        QCOMPARE(rows.size(), 2);
        QCOMPARE(rows[0].sourceTag, QString("fake"));
    }

    void multipleSourcesUnioned()
    {
        QSocTaskRegistry registry;
        FakeTaskSource   one;
        FakeTaskSource   two;
        one.tag = "one";
        two.tag = "two";
        one.rows.append(makeRow("x", QSocTask::Status::Running, 100));
        two.rows.append(makeRow("y", QSocTask::Status::Running, 200));
        registry.registerSource(&one);
        registry.registerSource(&two);
        QCOMPARE(registry.activeCount(), 2);
        const auto rows = registry.listAll();
        QCOMPARE(rows.size(), 2);
    }

    void sortOrderRunningFirstThenStartedAtDesc()
    {
        QSocTaskRegistry registry;
        FakeTaskSource   src;
        src.tag = "fake";
        src.rows.append(makeRow("old-running", QSocTask::Status::Running, 100));
        src.rows.append(makeRow("new-pending", QSocTask::Status::Pending, 200));
        src.rows.append(makeRow("new-running", QSocTask::Status::Running, 300));
        src.rows.append(makeRow("stuck-bash", QSocTask::Status::Stuck, 50));
        registry.registerSource(&src);

        const auto rows = registry.listAll();
        QCOMPARE(rows.size(), 4);
        /* Running > Stuck > Pending; within Running, newer first. */
        QCOMPARE(rows[0].row.id, QString("new-running"));
        QCOMPARE(rows[1].row.id, QString("old-running"));
        QCOMPARE(rows[2].row.id, QString("stuck-bash"));
        QCOMPARE(rows[3].row.id, QString("new-pending"));
    }

    void tailRoutingByTag()
    {
        QSocTaskRegistry registry;
        FakeTaskSource   one;
        FakeTaskSource   two;
        one.tag = "one";
        two.tag = "two";
        one.rows.append(makeRow("a"));
        one.tailContent = "tail-from-one";
        two.rows.append(makeRow("a"));
        two.tailContent = "tail-from-two";
        registry.registerSource(&one);
        registry.registerSource(&two);

        QCOMPARE(registry.tailFor("one", "a", 1024), QString("tail-from-one"));
        QCOMPARE(registry.tailFor("two", "a", 1024), QString("tail-from-two"));
        QVERIFY(registry.tailFor("missing", "a", 1024).isEmpty());
    }

    void killRoutingAndChangeFanout()
    {
        QSocTaskRegistry registry;
        FakeTaskSource   src;
        src.tag = "fake";
        src.rows.append(makeRow("victim"));
        registry.registerSource(&src);
        QSignalSpy fanoutSpy(&registry, &QSocTaskRegistry::anySourceChanged);

        QVERIFY(registry.killTask("fake", "victim"));
        QCOMPARE(src.lastKilledId, QString("victim"));
        QCOMPARE(registry.activeCount(), 0);
        QVERIFY(fanoutSpy.count() >= 1);

        QVERIFY(!registry.killTask("missing", "x"));
    }

    void emptyRegistryAcceptsFirstTask()
    {
        QSocTaskRegistry registry;
        QCOMPARE(registry.activeCount(), 0);
        QCOMPARE(registry.listAll().size(), 0);
        QVERIFY(registry.tailFor("x", "y", 1024).isEmpty());
        QVERIFY(!registry.killTask("x", "y"));

        FakeTaskSource src;
        src.tag = "fake";
        registry.registerSource(&src);
        QTuiTaskOverlay overlay;
        overlay.setRegistry(&registry);
        overlay.open();
        src.rows.append(makeRow("stored", QSocTask::Status::Completed));
        src.notifyChanged();
        overlay.handleKey(Qt::Key_Return, false);
        QCOMPARE(overlay.mode(), QTuiTaskOverlay::Mode::Detail);
    }

    /* ---- concrete adapters ---- */

    void loopSourceMapsScheduler()
    {
        QSocLoopScheduler  sched;
        QSocLoopTaskSource src(&sched);
        QCOMPARE(src.sourceTag(), QString("loop"));

        const QString jobId = sched.addJob("*/5 * * * *", "ping", true, false);
        QVERIFY(!jobId.isEmpty());
        const auto rows = src.listTasks();
        QCOMPARE(rows.size(), 1);
        QCOMPARE(rows[0].id, jobId);
        QCOMPARE(rows[0].label, QString("ping"));
        QVERIFY(rows[0].canKill);

        const QString tail = src.tailFor(jobId, 1024);
        QVERIFY(tail.contains("Cron:"));
        QVERIFY(tail.contains("*/5 * * * *"));
        QVERIFY(tail.contains("ping"));

        QVERIFY(src.killTask(jobId));
        QCOMPARE(src.listTasks().size(), 0);
    }

    void loopSourceTailReturnsEmptyForMissingId()
    {
        QSocLoopScheduler  sched;
        QSocLoopTaskSource src(&sched);
        QVERIFY(src.tailFor("nope", 1024).isEmpty());
    }

    void loopSourceFiresChanged()
    {
        QSocLoopScheduler  sched;
        QSocLoopTaskSource src(&sched);
        QSignalSpy         spy(&src, &QSocTaskSource::tasksChanged);
        sched.addJob("*/5 * * * *", "ping", true, false);
        QVERIFY(spy.count() >= 1);
    }

    void subAgentStubReturnsEmptyButFitsAggregation()
    {
        /* Validate the third concrete source: present in the abstraction
         * but contributes no rows. Unioning with a real source must not
         * shadow the real source's rows. */
        QSocLoopScheduler      sched;
        QSocLoopTaskSource     loopSrc(&sched);
        QSocSubAgentTaskSource agentSrc;
        QSocTaskRegistry       registry;
        registry.registerSource(&loopSrc);
        registry.registerSource(&agentSrc);
        QCOMPARE(agentSrc.sourceTag(), QString("agent"));
        QVERIFY(agentSrc.listTasks().isEmpty());
        QVERIFY(agentSrc.tailFor("anything", 1024).isEmpty());
        QVERIFY(!agentSrc.killTask("anything"));

        const QString id = sched.addJob("*/5 * * * *", "ping", true, false);
        QVERIFY(!id.isEmpty());
        QCOMPARE(registry.activeCount(), 1);
        const auto rows = registry.listAll();
        QCOMPARE(rows.size(), 1);
        QCOMPARE(rows[0].sourceTag, QString("loop"));
    }
};

QSOC_TEST_MAIN(TestQSocTaskRegistry)
#include "test_qsoctaskregistry.moc"
