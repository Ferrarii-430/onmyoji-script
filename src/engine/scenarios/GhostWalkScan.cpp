#include "GhostWalkScan.h"

#include "ScenarioRegistry.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSet>
#include <QThread>
#include <QFile>
#include <QFileInfo>
#include <QDateTime>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>
#include <QtGlobal>
#include <algorithm>

#include "src/core/AppPaths.h"
#include "src/core/EventLoopUtils.h"
#include "src/core/Logger.h"
#include "src/engine/TaskRunner.h"
#include "src/engine/ScriptActions.h"
#include "src/game/GameWindow.h"
#include "src/game/capture/CaptureService.h"
#include "src/game/capture/Dx11EntityScanner.h"
#include "src/platform/ClickMarker.h"
#include "src/vision/GhostMotion.h"

using core::waitWithEventProcessing;

namespace scenarios {

namespace {
    // 行走阶段自动投豆：检测到移动式神就点最左侧那只
    constexpr bool kAutoThrow      = true;
    // 视觉判定已停用：颜色/像素无法给出 id，改为全部走内存定位
    constexpr bool kUseVisionClick = false;
    // 行走路径的世界 x 两端（来自 EffectGhostStartPos / EffectGhostEndPos）
    constexpr double kPathStartX = 95.0;
    constexpr double kPathEndX   = -161.05;
    constexpr int  kAutoThrowMax   = 30;      // 本轮最多投几次
    constexpr int  kWaitWalkMaxMs  = 150000;  // 押注结束后等行走开始的上限
    constexpr double kAutoThrowLaneTop = 0.48;  // 车道带上沿（占画面高）
    constexpr double kAutoThrowLaneBot = 0.84;  // 车道带下沿

    static QHash<uint32_t, QString> heroNames();   // 定义在下方

    // 百鬼夜行方案的配置：优先式神列表 / 命中后行为
    struct GwCfg {
        QVector<uint32_t> ids;      // 按优先级排序的式神 id
        QString afterHit = QStringLiteral("等待下一个目标");
        int clickYPercent = 80;
        int leadMs = 260;
    };

    static GwCfg loadGwCfg()
    {
        GwCfg cfg;
        QJsonArray sc;
        QFile f(AppPaths::instance().configPath());
        if (f.open(QIODevice::ReadOnly)) {
            const QJsonArray arr = QJsonDocument::fromJson(f.readAll()).array();
            for (const QJsonValue& v : arr) {
                const QJsonObject o = v.toObject();
                const QJsonArray steps = o.value(QStringLiteral("steps")).toArray();
                bool isGw = false;
                for (const QJsonValue& sv : steps) {
                    if (sv.toObject().value(QStringLiteral("type")).toString()
                        == QLatin1String("SYSTEM_GHOSTWALK_SCAN")) { isGw = true; break; }
                }
                if (isGw) { sc = o.value(QStringLiteral("systemConfig")).toArray(); break; }
            }
        }
        QString priorityStr;
        for (const QJsonValue& v : sc) {
            const QJsonObject o = v.toObject();
            const QString k = o.value(QStringLiteral("key")).toString();
            if (k == QLatin1String("priorityNames")) {
                priorityStr = o.value(QStringLiteral("value")).toString();
            } else if (k == QLatin1String("afterHit")) {
                const QString v2 = o.value(QStringLiteral("value")).toString();
                if (!v2.isEmpty()) cfg.afterHit = v2;
            } else if (k == QLatin1String("clickYPercent")) {
                cfg.clickYPercent = qBound(20, o.value(QStringLiteral("value")).toInt(80), 95);
            } else if (k == QLatin1String("leadMs")) {
                cfg.leadMs = qBound(0, o.value(QStringLiteral("value")).toInt(260), 1200);
            }
        }

        // 名称 → id（shishen.json 的反查表），允许直接填 id
        const auto names = heroNames();
        QHash<QString, uint32_t> rev;
        for (auto it = names.constBegin(); it != names.constEnd(); ++it) {
            rev.insert(it.value(), it.key());
        }
        const QStringList toks = priorityStr.split(
            QRegularExpression(QStringLiteral("[,，\\s]+")), Qt::SkipEmptyParts);
        for (const QString& one : toks) {
            const QString t = one.trimmed();
            if (t.isEmpty()) continue;
            bool ok = false;
            const uint32_t id = t.toUInt(&ok);
            if (ok && id) { cfg.ids.push_back(id); continue; }
            const auto it2 = rev.constFind(t);
            if (it2 != rev.constEnd()) {
                cfg.ids.push_back(it2.value());
            } else {
                Logger::log(QString("百鬼夜行自动投豆: 无法识别的优先式神 <%1>").arg(t));
            }
        }
        return cfg;
    }

    // 帧坐标 → 屏幕坐标（用于画标记与 SendInput）
    static bool frameToScreen(const cv::Point& framePt, QPoint& out, QString& err)
    {
        GameWindow& gw = GameWindow::instance();
        HWND h = gw.handle();
        if (!IsWindow(h)) {
            err = QStringLiteral("无效窗口");
            return false;
        }
        const cv::Point client = gw.mapCapturePointToClient(framePt);
        POINT sp{ client.x, client.y };
        if (!ClientToScreen(h, &sp)) {
            err = QStringLiteral("ClientToScreen 失败");
            return false;
        }
        out = QPoint(sp.x, sp.y);
        return true;
    }

    // 硬件级点击：PostMessage 对 NeoX 无效（只认真实输入），走 SendInput。
    static bool hardwareClickScreen(const QPoint& screenPt, QString& detail)
    {
        GameWindow& gw = GameWindow::instance();
        HWND h = gw.handle();
        if (!IsWindow(h)) {
            detail = QStringLiteral("无效窗口");
            return false;
        }
        if (GetForegroundWindow() != h) {
            // Windows 有前台锁，单独 SetForegroundWindow 常静默失败。
            // 附加到当前前台线程的输入队列后再设置，成功率接近 100%。
            HWND fg = GetForegroundWindow();
            const DWORD fgThread = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
            const DWORD myThread = GetCurrentThreadId();
            if (fgThread && fgThread != myThread)
                AttachThreadInput(myThread, fgThread, TRUE);
            if (IsIconic(h)) ShowWindow(h, SW_RESTORE);
            SetWindowPos(h, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
            BringWindowToTop(h);
            SetForegroundWindow(h);
            SetFocus(h);
            if (fgThread && fgThread != myThread)
                AttachThreadInput(myThread, fgThread, FALSE);
            Sleep(120);
        }
        const bool fgOk = (GetForegroundWindow() == h);
        const bool ok = MouseSimulator::ClickAt(screenPt.x(), screenPt.y());
        detail = QStringLiteral("屏幕(%1,%2) %3 前台%4")
                     .arg(screenPt.x()).arg(screenPt.y())
                     .arg(ok ? QStringLiteral("SendInput成功") : QStringLiteral("SendInput失败"))
                     .arg(fgOk ? QStringLiteral("是") : QStringLiteral("否"));
        return ok;
    }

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
    const int waitEntitiesMs = kAutoThrow ? 25000 : kWaitRoundStartMs;
    waitWithEventProcessing(waitEntitiesMs, [&]() {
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
    if (!appeared && !kAutoThrow) {
        Logger::log(QString("百鬼夜行扫描: %1 秒内未见实体（等待回合开始）")
            .arg(waitEntitiesMs / 1000));
        return true;  // 未开启自动投豆时保持原行为
    }
    if (!appeared) {
        Logger::log(QString("百鬼夜行扫描: %1 秒内未拿到名单（行走阶段实体恒为 0），"
                            "直接进入自动投豆阶段").arg(waitEntitiesMs / 1000));
    }

    // 名单相关处理只在真的拿到实体时执行；行走阶段没有名单也要能继续投豆
    QVector<uint32_t> rosterOrder;   // FairGhostList 原始顺序 = 出场顺序
    if (appeared) {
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
        rosterOrder.push_back(e.heroId);        // 保持出场顺序，供行走阶段定位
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

    }  // end if (appeared)

    // ---- 阶段 3: 等待行走 + 自动投豆 ----
    if (kAutoThrow) {
        const QString statsPath = QCoreApplication::applicationDirPath()
            + QStringLiteral("/src/resource/hook/gw_stats.txt");
        // 奖励列表 = 真正砸中/收服的式神 id（hitCount 实测不增长，不能当判据）
        auto readReward = [&statsPath](int& n, QString& csv) -> bool {
            QFile f(statsPath);
            if (!f.open(QIODevice::ReadOnly)) return false;
            const QStringList parts =
                QString::fromLatin1(f.readAll()).trimmed().split(QLatin1Char('|'));
            if (parts.size() < 9) return false;
            n = parts[7].toInt();
            csv = parts[8];
            return true;
        };
        auto readStats = [&statsPath](int& walk, int& hit, int& throwN, int& bean) -> bool {
            QFile f(statsPath);
            if (!f.open(QIODevice::ReadOnly)) return false;
            const QStringList parts =
                QString::fromLatin1(f.readAll()).trimmed().split(QLatin1Char('|'));
            if (parts.size() < 6) return false;
            walk   = parts[0].toInt();
            hit    = parts[3].toInt();
            throwN = parts[4].toInt();
            bean   = parts[5].toInt();
            return true;
        };


        // 押注已就绪：只提示，不代按。手动点开始时机由你控制，
        // 脚本此时已拿到名单和豆子数，点下去就能正常接管投豆。
        Logger::log(QStringLiteral("百鬼夜行自动投豆: 押注已就绪，可以点击【开始】了"));

        // 押注结束后要等一会儿才开走，这里主动等，别让任务提前结束
        QElapsedTimer waitWalk;
        waitWalk.start();
        int walk = 0, hit0 = 0, throw0 = 0, bean0 = 0;
        while (TaskRunner::instance().isRunning() && waitWalk.elapsed() < kWaitWalkMaxMs) {
            if (readStats(walk, hit0, throw0, bean0) && walk == 1) break;
            QThread::msleep(400);
        }
        if (!TaskRunner::instance().isRunning()) return false;
        if (walk != 1) {
            Logger::log(QStringLiteral("百鬼夜行自动投豆: 等待行走开始超时，跳过"));
            return true;
        }

        Logger::log(QString("百鬼夜行自动投豆: 行走已开始 (命中%1 投掷%2 豆子%3)")
            .arg(hit0).arg(throw0).arg(bean0));



        // 目标跟踪表：同一只式神在不同帧之间靠 x 位置关联，
        // 点击后用奖励列表反推它的 heroId，从而实现「按 id 优先级砸指定式神」。
        struct Track {
            cv::Rect box;
            int      vx = 0;
            uint32_t heroId = 0;
            int      hits = 0;
            int      missed = 0;
            qint64   clickedMs = 0;   // 最近一次朝它投豆的时刻
            bool     assigned = false;
        };

        const GwCfg cfg = loadGwCfg();
        {
            QString s2;
            for (uint32_t id : cfg.ids) s2 += QString::number(id) + QLatin1Char(' ');
            Logger::log(cfg.ids.isEmpty()
                ? QStringLiteral("百鬼夜行自动投豆: 未配置优先式神，砸最左侧（最先离场）目标")
                : QString("百鬼夜行自动投豆: 优先顺序 [%1] 命中后=%2（砸到为止，砸不到则跟到出屏）")
                      .arg(s2.trimmed()).arg(cfg.afterHit));
        }
        int prioIdx = 0;
        int hitsOnPriority = 0;
        QSet<uint32_t> hitDone;   // 已经砸到过的 id，不再重复作为优先目标


        // 内存路径：Python 已按「出生时刻 × 速度 × 路径」算好每只的世界 x
        const QString targetsPath = QCoreApplication::applicationDirPath()
            + QStringLiteral("/src/resource/hook/gw_targets.txt");
        // 真实世界坐标（DLL 从实体对象直读）：减速、冰冻道具下仍然准确，
        // 也是判断「是否还在画面内」的唯一可靠依据。
        const QString posPath = QCoreApplication::applicationDirPath()
            + QStringLiteral("/src/resource/hook/gw_pos.txt");
        auto readRealPos = [&posPath](QHash<uint32_t, double>& out) -> bool {
            out.clear();
            QFile f(posPath);
            const QDateTime mt = QFileInfo(f).lastModified();
            if (!mt.isValid() || mt.secsTo(QDateTime::currentDateTime()) > 2)
                return false;
            if (!f.open(QIODevice::ReadOnly)) return false;
            const QStringList lines = QString::fromLatin1(f.readAll())
                                          .split(QLatin1Char('\n'), Qt::SkipEmptyParts);
            if (lines.size() < 2) return false;
            for (int i = 1; i < lines.size(); ++i) {
                const QStringList p = lines[i].trimmed().split(QLatin1Char('|'));
                if (p.size() < 4) continue;
                const uint32_t id = p[0].toUInt();
                if (!id) continue;
                out.insert(id, p[1].toDouble());   // worldX
            }
            return !out.isEmpty();
        };
        // 在场目标表：id|进度|存活秒数。DLL 只写「当前还在屏幕上」的式神，
        // 砸中后会立刻从表里消失 —— 这就是命中判据。
        auto readTargets = [&targetsPath](QHash<uint32_t, QPair<double, double>>& out) -> bool {
            out.clear();
            QFile f(targetsPath);
            // 只认 2 秒内的新数据：DLL 在结算界面不写目标表，
            // 读到上一局残留会让脚本对着早就没人的位置一直砸。
            const QDateTime mt = QFileInfo(f).lastModified();
            if (!mt.isValid() || mt.secsTo(QDateTime::currentDateTime()) > 2)
                return false;
            if (!f.open(QIODevice::ReadOnly)) return false;
            const QStringList lines = QString::fromLatin1(f.readAll())
                                          .split(QLatin1Char('\n'), Qt::SkipEmptyParts);
            for (const QString& ln : lines) {
                const QStringList p = ln.trimmed().split(QLatin1Char('|'));
                if (p.size() < 3) continue;
                const uint32_t id = p[0].toUInt();
                if (!id) continue;
                out.insert(id, {p[1].toDouble(), p[2].toDouble()});   // prog, age
            }
            return !out.isEmpty();
        };

        const auto heroLabel = [](uint32_t id) {
            if (!id) return QStringLiteral("未知");
            const QString n2 = heroNames().value(id);
            return n2.isEmpty() ? QString::number(id)
                                : QStringLiteral("%1(%2)").arg(id).arg(n2);
        };

        QVector<Track> tracks;
        int clicks = 0;
        int lastReward = 0;
        int orderOffset = 0;   // 屏幕顺序与列表位置的偏移校正
        QString lastAssignSig;
        int appeared = 0;   // 已进场领取过 id 的数量
        {
            QString csv0;
            if (readReward(lastReward, csv0) && lastReward > 0) {
                Logger::log(QString("百鬼夜行自动投豆: 已有战果 %1 个 [%2]")
                    .arg(lastReward).arg(csv0));
            }
        }

        QElapsedTimer runTimer;
        runTimer.start();
        // 真实坐标下的实测速度（world/s，负值向左）；减速/冰冻时它会掉下来，
        // 提前量随之收缩，这是纯时间推算做不到的。
        uint32_t velId = 0;
        double velPrevX = 0.0, velPrevT = 0.0, velReal = 0.0;
        uint32_t progId = 0;
        double progPrevProg = 0.0, progPrevT = 0.0;
        // 命中判定：跟踪目标从「在场表」里消失，且没走到终点 —— 就是砸中了。
        uint32_t trackId = 0;
        double trackProg = 0.0;
        int missStreak = 0;
        uint32_t stickyId = 0;      // afterHit = 继续砸同一只 时锁定它
        bool stopRun = false;
        while (TaskRunner::instance().isRunning() && clicks < kAutoThrowMax
               && runTimer.elapsed() < 90000) {
            int wk = 0, hit = 0, thr = 0, bn = 0;
            if (!readStats(wk, hit, thr, bn)) break;
            if (wk == 0) {
                Logger::log(QStringLiteral("百鬼夜行自动投豆: 行走结束"));
                break;
            }

            if (!kUseVisionClick) {
                QHash<uint32_t, QPair<double, double>> tg;   // id -> (prog, age)
                QHash<uint32_t, double> rp;                 // id -> 真实世界 x
                const bool hasReal = readRealPos(rp);
                // 表空也要放行：砸中最后一只时表会变空，命中判定必须能看到
                if (!readTargets(tg) && !trackId) { QThread::msleep(250); continue; }

                // ---- 命中判定：砸到为止，不看次数 ----
                if (trackId) {
                    if (!tg.contains(trackId)) {
                        ++missStreak;
                        if (missStreak >= 2) {          // 连续两帧都不在 = 真的没了
                            if (trackProg < 0.90) {
                                ++hitsOnPriority;
                                hitDone.insert(trackId);
                                Logger::log(QString("百鬼夜行自动投豆: 砸中 %1（消失时进度%2）")
                                    .arg(heroLabel(trackId)).arg(trackProg, 0, 'f', 2));
                                // 这个目标已经拿到，转到下一个优先目标
                                if (!cfg.ids.isEmpty() && cfg.ids.indexOf(trackId) == prioIdx
                                    && cfg.afterHit != QStringLiteral("继续砸同一只")) {
                                    ++prioIdx;
                                }
                                if (cfg.afterHit == QStringLiteral("停止任务")) {
                                    stopRun = true;
                                } else if (cfg.afterHit == QStringLiteral("继续砸同一只")) {
                                    stickyId = trackId;   // 等它再出场时优先砸它
                                }
                            }
                            trackId = 0;
                            missStreak = 0;
                        }
                    } else {
                        missStreak = 0;
                        trackProg = tg.value(trackId).first;
                    }
                }
                if (stopRun) break;
                if (stickyId && !tg.contains(stickyId)) stickyId = 0;   // 它已经不在场了

                // ---- 选目标 ----
                uint32_t wantId = 0;
                if (stickyId) wantId = stickyId;
                bool waitPrio = false;
                if (!wantId && !cfg.ids.isEmpty()) {
                    while (prioIdx < cfg.ids.size() && !cfg.ids.isEmpty()
                           && hitDone.contains(cfg.ids[prioIdx])
                           && cfg.afterHit != QStringLiteral("继续砸同一只")) {
                        ++prioIdx;
                    }
                    if (prioIdx < cfg.ids.size()) {
                        const uint32_t pid = cfg.ids[prioIdx];
                        if (tg.contains(pid)) wantId = pid;
                        else waitPrio = true;
                    }
                }
                if (waitPrio) {
                    static qint64 lastW = 0;
                    const qint64 nowMs2 = QDateTime::currentMSecsSinceEpoch();
                    if (nowMs2 - lastW > 5000) {
                        lastW = nowMs2;
                        QString ids;
                        for (auto it = tg.constBegin(); it != tg.constEnd(); ++it)
                            ids += QString::number(it.key()) + QLatin1Char(' ');
                        Logger::log(QString("百鬼夜行自动投豆: 等待优先式神 %1（场上: %2%3）")
                            .arg(heroLabel(cfg.ids[prioIdx])).arg(ids.trimmed())
                            .arg(hasReal ? QStringLiteral(" 真实坐标") : QString()));
                    }
                    QThread::msleep(250);
                    continue;
                }
                if (!wantId) {
                    // 没配优先 / 优先都已完成：砸进度最大的（最接近离场）
                    double bestProg = -1.0;
                    for (auto it = tg.constBegin(); it != tg.constEnd(); ++it) {
                        if (it.value().first > bestProg) {
                            bestProg = it.value().first;
                            wantId = it.key();
                        }
                    }
                }
                if (!wantId) { QThread::msleep(250); continue; }

                const double prog = tg.value(wantId).first;
                const double ageWanted = tg.value(wantId).second;
                trackId = wantId;
                trackProg = prog;

                if (prog >= 0.99) {   // 快到终点了，砸也来不及
                    QThread::msleep(150);
                    continue;
                }

                const double realX = rp.value(wantId);
                const bool haveX = hasReal && rp.contains(wantId);
                // 速度不再依赖配置的「行走时长」：优先用真实坐标差分，
                // 没有真实坐标时用进度差分，两者都能反映减速道具的效果。
                double vWorld = 0.0;
                double leadMs = cfg.leadMs;
                const double nowSec = runTimer.elapsed() / 1000.0;
                if (haveX) {
                    if (velId == wantId && velPrevT > 0.0 && (nowSec - velPrevT) > 0.04) {
                        velReal = (realX - velPrevX) / (nowSec - velPrevT);
                    }
                    if (velId != wantId) velReal = 0.0;
                    velId = wantId;
                    velPrevX = realX;
                    velPrevT = nowSec;
                    if (velReal < -0.5 && velReal > -80.0) vWorld = velReal;
                    leadMs = qMin(static_cast<double>(cfg.leadMs), 300.0);
                } else {
                    constexpr double kSpan = kPathEndX - kPathStartX;   // 负值，向左
                    if (progId == wantId && progPrevT > 0.0 && (nowSec - progPrevT) > 0.04) {
                        vWorld = (prog - progPrevProg) * kSpan / (nowSec - progPrevT);
                        if (vWorld > 0.0 || vWorld < -80.0) vWorld = 0.0;
                    }
                    progId = wantId;
                    progPrevProg = prog;
                    progPrevT = nowSec;
                }

                const double wx = haveX ? realX
                                        : (kPathStartX + (kPathEndX - kPathStartX) * prog);

                cv::Mat probe = capture::captureGameWindow();   // 仅用于取当前画幅尺寸
                if (probe.empty()) { QThread::msleep(200); continue; }
                cv::Size capSz = GameWindow::instance().lastCaptureSize();
                if (capSz.width <= 0 || capSz.height <= 0) capSz = probe.size();
                const double W = capSz.width;
                const double Hh = capSz.height;

                const double leadSec = (220 + leadMs) / 1000.0;
                const double wxPred = wx + vWorld * leadSec;
                // 落点取躯干偏左一点（模型自身有宽度），并夹在左边界内
                int sx = static_cast<int>(W * (wxPred - kPathEndX)
                                              / (kPathStartX - kPathEndX)
                                          - W * 0.012);
                sx = qBound(4, sx, static_cast<int>(W) - 4);
                const int yPct = cfg.clickYPercent + (QRandomGenerator::global()->bounded(7) - 3);
                const int sy = qBound(1, static_cast<int>(Hh * yPct / 100),
                                      static_cast<int>(Hh) - 2);

                {
                    static bool loggedY = false;
                    if (!loggedY) {
                        loggedY = true;
                        Logger::log(QString("百鬼夜行自动投豆: 画幅 %1x%2 高度%3%")
                            .arg(capSz.width).arg(capSz.height).arg(yPct));
                    }
                }

                QString err;
                QPoint screenPt;
                if (!frameToScreen(cv::Point(sx, sy), screenPt, err)) continue;

                {
                    const QPoint markerPt = screenPt;
                    QMetaObject::invokeMethod(qApp, [markerPt]() {
                        ClickMarker::instance().flashAt(markerPt, 1200);
                    }, Qt::QueuedConnection);
                }
                QThread::msleep(220);

                QString detail;
                const bool ok2 = hardwareClickScreen(screenPt, detail);
                ++clicks;
                Logger::log(QString("百鬼夜行自动投豆: 砸 %1 %2 进度%3 屏幕(%4,%5) y=%6% %7")
                    .arg(heroLabel(wantId))
                    .arg(haveX ? QString("x=%1 真实").arg(realX, 0, 'f', 1)
                               : QString("存活%1s").arg(ageWanted, 0, 'f', 1))
                    .arg(prog, 0, 'f', 2)
                    .arg(screenPt.x()).arg(screenPt.y()).arg(yPct).arg(detail));

                // 命中不在点击后立刻判定：砸中的式神会在下一帧从在场表里消失，
                // 由循环顶部的 trackId 消失检测统一处理。
                QThread::msleep(450);
                continue;
            }

        }

        // 结算：碎片列表通常在回合末才落账，结束时再读一次
        {
            int rn = 0;
            QString rcsv;
            if (readReward(rn, rcsv)) {
                QString pretty;
                QHash<uint32_t, int> count;
                for (const QString& one : rcsv.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
                    const uint32_t id = one.trimmed().toUInt();
                    if (id) ++count[id];
                }
                for (auto it = count.constBegin(); it != count.constEnd(); ++it) {
                    const QString n2 = heroNames().value(it.key());
                    pretty += QStringLiteral("%1(%2)x%3 ")
                                  .arg(it.key()).arg(n2).arg(it.value());
                }
                Logger::log(QString("百鬼夜行自动投豆: 本轮碎片 %1 个：%2")
                    .arg(rn).arg(pretty.trimmed()));
            }
        }
        Logger::log(QString("百鬼夜行自动投豆: 结束，共点击 %1 次，战果 %2 个，优先式神命中 %3 次")
            .arg(clicks).arg(lastReward).arg(hitsOnPriority));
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
