#include "GhostWalkScan.h"

#include "ScenarioRegistry.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>
#include <QtGlobal>
#include <algorithm>

#include "src/core/EventLoopUtils.h"
#include "src/core/Logger.h"
#include "src/engine/TaskRunner.h"
#include "src/game/GameWindow.h"
#include "src/game/capture/CaptureService.h"
#include "src/game/capture/Dx11EntityScanner.h"

using core::waitWithEventProcessing;

namespace scenarios {

namespace {
    // 式神 id → 名字（src/resource/shishen.json，278 条，进程内只读一次）
    static QHash<uint32_t, QString> heroNames()
    {
        static const QHash<uint32_t, QString> table = []() {
            QHash<uint32_t, QString> m;
            QFile f(QCoreApplication::applicationDirPath()
                    + QStringLiteral("/src/resource/shishen.json"));
            if (!f.open(QIODevice::ReadOnly)) {
                return m;
            }
            const QJsonObject root = QJsonDocument::fromJson(f.readAll()).object();
            for (auto it = root.constBegin(); it != root.constEnd(); ++it) {
                const QString name = it.value().toObject().value(QStringLiteral("name")).toString();
                if (!name.isEmpty()) {
                    m.insert(it.key().toUInt(), name);
                }
            }
            return m;
        }();
        return table;
    }

    constexpr int kWaitRoundStartMs = 120000;  // 等待回合开始上限
    constexpr int kCollectRoundMs   = 8000;    // 收集阶段上限（名单一次即完整，短采后即汇总）
    constexpr int kEmptyEndStreak   = 2;       // 连续空帧判回合结束
}

// 系统方案-百鬼夜行扫描。
// 数据来源：注入 DLL (dx11_hook) 内的进程内差分扫描线程，实体表经
// OnmyojiDx11EntityShared_{pid} 共享内存直传，无截图识别环节。
// heroId 为 DLL 侧邻近归属参考值（0x100=256 等常量会污染），仅供观察。
bool executeGhostWalkScan()
{
    auto& scanner = Dx11EntityScanner::instance();

    DWORD pid = GameWindow::instance().currentPid();
    if (pid == 0) pid = GameWindow::instance().boundPid();
    if (pid == 0) {
        Logger::log(QString("百鬼夜行扫描: 未定位到游戏进程"));
        return false;
    }
    if (!scanner.ensureOpen(pid)) {
        // DLL 未注入时实体映射不存在。先触发一次截图完成注入（截图结果不参与
        // 扫描），再重试映射——否则纯扫描方案在刚启动游戏的场景下永远无数据。
        Logger::log(QString("百鬼夜行扫描: 实体共享内存未找到 (PID=%1)，尝试注入 hook DLL").arg(pid));
        capture::captureGameWindow();
        if (!scanner.ensureOpen(pid)) {
            Logger::log(QString("百鬼夜行扫描: 注入后仍未找到实体共享内存 (PID=%1)"
                " —— DLL 版本过旧（需含实体扫描子系统）或注入失败").arg(pid));
            return false;
        }
        Logger::log(QString("百鬼夜行扫描: hook DLL 已注入，开始等待扫描线程出帧"));
    }

    // ---- 阶段 1: 等待实体出现（回合开始）----
    // 注意 waitWithEventProcessing 的谓词约定：返回 true 表示「继续等待」，
    // 返回 false 表示「结束等待」。写反会让 120 秒的等待变成一次轮询就返回。
    Dx11EntityScanner::Snapshot snap;
    const uint32_t baseSeq = scanner.readCurrent().sequence;
    bool appeared = false;
    QElapsedTimer waitTimer;
    waitTimer.start();
    qint64 lastProgressMs = -5000;   // 首轮立即打一条，便于确认链路是否活
    uint32_t lastSeq = baseSeq;
    bool warnedNoSeq = false;
    waitWithEventProcessing(kWaitRoundStartMs, [&]() {
        if (!TaskRunner::instance().isRunning()) return false;

        const auto s = scanner.readCurrent();
        if (s.sequence != baseSeq && !s.entities.isEmpty()) {
            snap = s;
            appeared = true;
            return false;
        }

        const qint64 elapsed = waitTimer.elapsed();
        if (elapsed - lastProgressMs >= 5000) {
            lastProgressMs = elapsed;
            Logger::log(QString("百鬼夜行扫描: 等待实体 %1s | seq=%2(+%3) status=%4 实体=%5 轨迹=%6 扫描=%7ms")
                .arg(elapsed / 1000)
                .arg(s.sequence)
                .arg(s.sequence - baseSeq)
                .arg(s.status)
                .arg(s.entities.size())
                .arg(s.trackTotal)
                .arg(s.scanMs));
            // seq 一直不动 = DLL 扫描线程没出帧（未启动/卡住/协议不匹配），只提示一次
            if (!warnedNoSeq && s.sequence == lastSeq && elapsed >= 10000) {
                warnedNoSeq = true;
                Logger::log(QString("百鬼夜行扫描: seq 已 %1s 未前进，DLL 扫描线程未出帧，"
                    "查看 dx11_log_%2.txt 的「实体扫描」相关行").arg(elapsed / 1000).arg(pid));
            }
        }
        lastSeq = s.sequence;
        return true;
    });
    if (!TaskRunner::instance().isRunning()) return false;
    if (!appeared) {
        Logger::log(QString("百鬼夜行扫描: %1 秒内未见实体（等待回合开始）")
            .arg(kWaitRoundStartMs / 1000));
        return true;  // 继续下一轮等待
    }

    Logger::log(QString("百鬼夜行扫描: 回合开始，检测到 %1 个实体"
        " (累计轨迹 %2, 本轮扫描耗时 %3ms)")
        .arg(snap.entities.size())
        .arg(snap.trackTotal)
        .arg(snap.scanMs));

    // ---- 阶段 2: 持续收集直到实体清空（回合结束）----
    QHash<uint64_t, Dx11EntityScanner::Entity> lastByAddr;   // 按 addr 保留最后状态
    QHash<uint32_t, int> idVotes;                            // heroId 出现投票（多数派参考）
    int emptyStreak = 0;
    int frames = 0;
    waitWithEventProcessing(kCollectRoundMs, [&]() {
        if (!TaskRunner::instance().isRunning()) return false;
        Dx11EntityScanner::Snapshot s;
        if (scanner.poll(s)) {
            ++frames;
            if (frames >= 5) return false;   // 名单已完整，5 帧足够确认
            if (s.entities.isEmpty()) {
                // 连续空帧 = 回合结束
                if (++emptyStreak >= kEmptyEndStreak) return false;
            } else {
                emptyStreak = 0;
                for (const auto& e : s.entities) {
                    lastByAddr[e.addr] = e;
                    if (e.heroId) ++idVotes[e.heroId];
                }
            }
        }
        return true;   // 继续收集
    });

    // ---- 汇总 ----
    QVector<Dx11EntityScanner::Entity> roster;
    for (const auto& e : lastByAddr) roster.push_back(e);
    std::sort(roster.begin(), roster.end(),
        [](const auto& a, const auto& b) { return a.x < b.x; });

    Logger::log(QString("百鬼夜行扫描: 回合结束, 帧 %1, 实体 %2")
        .arg(frames).arg(roster.size()));

    // 名单一次性完整（DLL 侧读的是本局 FairGhostList），直接按序输出
    const auto names = heroNames();
    auto label = [&names](uint32_t id) {
        const QString n = names.value(id);
        return n.isEmpty() ? QString::number(id)
                           : QStringLiteral("%1(%2)").arg(id).arg(n);
    };
    QString idLine;
    for (const auto& e : roster) {
        if (!e.heroId) continue;
        idLine += label(e.heroId) + QStringLiteral(",");
    }
    if (!idLine.isEmpty()) {
        idLine.chop(1);
        Logger::log(QString("百鬼夜行扫描: 名单(%1): %2").arg(roster.size()).arg(idLine));
    }

    // 押注状态：豆子数 + 3 选 1 候选 + 当前选择
    // GhostList 在游戏里是从右往左存的（界面显示 404,208,401 对应存储 401,208,404），
    // 这里统一反转成界面顺序，chooseIndex 也跟着按界面 0 基解释。
    const auto s2 = scanner.readCurrent();
    QString optLine;
    const int optN = s2.options.size();
    for (int i = optN - 1; i >= 0; --i) {
        if (s2.options[i]) optLine += label(s2.options[i]) + QStringLiteral(",");
    }
    if (!optLine.isEmpty()) {
        optLine.chop(1);
        QString picked = QStringLiteral("?");
        if (s2.chooseIndex < static_cast<uint32_t>(optN)) {
            const uint32_t id = s2.options[optN - 1 - s2.chooseIndex];
            picked = label(id);
        }
        Logger::log(QString("百鬼夜行扫描: 豆子=%1 选择=%2(第%3个) 候选=%4 选中=%5")
            .arg(s2.beanNum)
            .arg(s2.chooseIndex)
            .arg(s2.chooseIndex + 1)
            .arg(optLine)
            .arg(picked));
    }

    // heroId 投票 top（参考：多数派归属，常量污染者会被多地址稀释）
    QVector<QPair<uint32_t, int>> votes;
    for (auto it = idVotes.constBegin(); it != idVotes.constEnd(); ++it)
        votes.push_back({ it.key(), it.value() });
    std::sort(votes.begin(), votes.end(),
        [](const auto& a, const auto& b) { return a.second > b.second; });
    if (!votes.isEmpty()) {
        QString voteStr;
        for (int i = 0; i < qMin(votes.size(), 8); ++i)
            voteStr += QString("%1(%2) ").arg(votes[i].first).arg(votes[i].second);
        Logger::log(QString("百鬼夜行扫描: heroId 投票 top: %1").arg(voteStr));
    }

    return TaskRunner::instance().isRunning();
}

void resetGhostWalkScanStatus()
{
    // 当前实现所有状态均为 execute() 局部变量，无跨轮状态需要重置
}

REGISTER_SCENARIO("SYSTEM_GHOSTWALK_SCAN", executeGhostWalkScan,
    resetGhostWalkScanStatus, false)

} // namespace scenarios
