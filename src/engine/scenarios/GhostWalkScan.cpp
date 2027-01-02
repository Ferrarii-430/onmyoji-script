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
#include <QDebug>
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
#include "src/core/ProfileStore.h"
#include "src/engine/TaskRunner.h"
#include "src/engine/ScriptActions.h"
#include "src/game/GameWindow.h"
#include "src/game/capture/CaptureService.h"
#include "src/game/capture/Dx11HookCapture.h"
#include "src/game/capture/Dx11CaptureShared.h"
#include "src/game/capture/Dx11EntityScanner.h"
#include "src/game/ShishenTable.h"
#include "src/platform/ClickMarker.h"
#include "src/core/SettingManager.h"
#include "src/vision/GhostMotion.h"

using core::waitWithEventProcessing;
using core::waitRandomWithEventProcessing;

namespace scenarios {

namespace {
    ScriptActions& actions = ScriptActions::instance();
    // 行走阶段自动投豆：检测到移动式神就点最左侧那只
    constexpr bool kAutoThrow      = true;
    // 视觉判定已停用：颜色/像素无法给出 id，改为全部走内存定位
    constexpr bool kUseVisionClick = false;
    // 行走路径的世界 x 两端（来自 EffectGhostStartPos / EffectGhostEndPos）
    // 真实坐标 → 屏幕的线性映射：rx ∈ [kRxLeft, kRxRight] 对应屏幕 [0, W]
    // 数值来自 PAIR2 实测（最左约 -1537、最右约 -706），先给保守区间，跑完按日志微调
    // 由 11 组实测 (rx, prog) 拟合：rx = 68.4 - 189.4 * prog
    //   prog=0（右边缘入画） -> rx =  68.4
    //   prog=1（左边缘离场） -> rx = -121.0
    constexpr double kRxLeft  = -121.0;
    constexpr double kRxRight = 68.4;
    constexpr bool   kUseRxClick = true;
    constexpr double kPathStartX = 95.0;
    constexpr double kPathEndX   = -161.05;
    constexpr int  kAutoThrowMax   = 30;      // 兜底上限；实际按豆子数放宽
    constexpr int  kWaitWalkMaxMs  = 150000;  // 押注结束后等行走开始的上限
    constexpr double kAutoThrowLaneTop = 0.48;  // 车道带上沿（占画面高）
    constexpr double kAutoThrowLaneBot = 0.84;  // 车道带下沿
    constexpr ClickExclude commonExclude{0.2, 0.2, 0.2, 0.2};

    // 跨轮次碎片统计：每轮结算后累加，任务结束由 resetGhostWalkScanStatus 汇总打印并清零
    thread_local QHash<uint32_t, int> gwTotalFragments;
    thread_local int gwTotalRounds = 0;

    static QHash<uint32_t, QString> heroNames();   // 定义在下方

    // 百鬼夜行方案的配置：优先式神列表 / 命中后行为
    struct ItemHit {
        double x = 0.0;
        double y = 0.0;
        QString type;
    };

    // 优先列表的一项：式神 或 道具类型，混在同一张表里按顺序判断
    struct PrioEntry {
        bool isItem = false;
        uint32_t id = 0;
        QString itemType;
    };

    struct GwCfg {
        QVector<uint32_t> ids;      // 仅式神部分，兼容旧逻辑
        QVector<PrioEntry> prio;    // 完整优先列表（式神 + 道具混排）
        int clickYPercent = 80;
        int leadMs = 260;
        QString runMode = QStringLiteral("优先级模式");   // 优先级/稀有度/队首
        int rarityMin = 4;                                // 2:N 3:R 4:SR 5:SSR 6:SP
        QStringList itemPrio;                             // 道具优先顺序（仅稀有度/队首模式）
        bool exitWhenNoTargetBoss = false;                // 本局无目标式神时直接退出
    };

    static QString itemLabel(const QString& key)
    {
        static const QHash<QString, QString> m = {
            { QStringLiteral("bingdong"), QStringLiteral("冻结") },
            { QStringLiteral("jiansu"),   QStringLiteral("减速") },
            { QStringLiteral("jiasu"),    QStringLiteral("加速撒豆") },
            { QStringLiteral("up"),       QStringLiteral("概率up") },
            { QStringLiteral("haoyouup"), QStringLiteral("好友概率up") },
            { QStringLiteral("douzi"),    QStringLiteral("获取豆子") },
        };
        return m.value(key, key);
    }

    // 道具类型别名：英文 key 与游戏里的中文显示名都认
    static QHash<QString, QString> itemAlias()
    {
        static const QHash<QString, QString> m = {
            { QStringLiteral("bingdong"), QStringLiteral("bingdong") },
            { QStringLiteral("冻结"),     QStringLiteral("bingdong") },
            { QStringLiteral("冰冻"),     QStringLiteral("bingdong") },
            { QStringLiteral("jiansu"),   QStringLiteral("jiansu") },
            { QStringLiteral("减速"),     QStringLiteral("jiansu") },
            { QStringLiteral("jiasu"),    QStringLiteral("jiasu") },
            { QStringLiteral("加速撒豆"), QStringLiteral("jiasu") },
            { QStringLiteral("加速"),     QStringLiteral("jiasu") },
            { QStringLiteral("up"),       QStringLiteral("up") },
            { QStringLiteral("概率up"),   QStringLiteral("up") },
            { QStringLiteral("haoyouup"), QStringLiteral("haoyouup") },
            { QStringLiteral("好友概率up"), QStringLiteral("haoyouup") },
            { QStringLiteral("douzi"),    QStringLiteral("douzi") },
            { QStringLiteral("豆子"),     QStringLiteral("douzi") },
            { QStringLiteral("获取豆子"), QStringLiteral("douzi") },
        };
        return m;
    }

    static GwCfg loadGwCfg()
    {
        GwCfg cfg;
        // 用当前运行上下文的配置副本：TaskRunner 启动时已把本标签页在界面上
        // 修改的 systemConfig（如 exitWhenNoTargetBoss）合并进 m_configArray；
        // 直接读磁盘 config.json 只能拿到方案默认值，界面上的修改不会生效。
        const QJsonArray sc = getSystemConfig(currentItem.id);
        QString priorityStr;
        QString itemPrioStr;
        for (const QJsonValue& v : sc) {
            const QJsonObject o = v.toObject();
            const QString k = o.value(QStringLiteral("key")).toString();
            if (k == QLatin1String("priorityNames")) {
                priorityStr = o.value(QStringLiteral("value")).toString();
            } else if (k == QLatin1String("clickYPercent")) {
                cfg.clickYPercent = qBound(20, o.value(QStringLiteral("value")).toInt(80), 95);
            } else if (k == QLatin1String("leadMs")) {
                cfg.leadMs = qBound(0, o.value(QStringLiteral("value")).toInt(260), 1200);
            } else if (k == QLatin1String("runMode")) {
                const QString v2 = o.value(QStringLiteral("value")).toString();
                if (v2 == QStringLiteral("稀有度模式") || v2 == QStringLiteral("队首模式"))
                    cfg.runMode = v2;
                else
                    cfg.runMode = QStringLiteral("优先级模式");
            } else if (k == QLatin1String("rarityMin")) {
                const QString v2 = o.value(QStringLiteral("value")).toString();
                if (v2 == QStringLiteral("N")) cfg.rarityMin = 2;
                else if (v2 == QStringLiteral("R")) cfg.rarityMin = 3;
                else if (v2 == QStringLiteral("SR")) cfg.rarityMin = 4;
                else if (v2 == QStringLiteral("SSR")) cfg.rarityMin = 5;
                else if (v2 == QStringLiteral("SP")) cfg.rarityMin = 6;
            } else if (k == QLatin1String("itemPriority")) {
                itemPrioStr = o.value(QStringLiteral("value")).toString();
            } else if (k == QLatin1String("exitWhenNoTargetBoss")) {
                cfg.exitWhenNoTargetBoss = o.value(QStringLiteral("value")).toBool(false);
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
        const auto alias = itemAlias();
        for (const QString& one : toks) {
            const QString t = one.trimmed();
            if (t.isEmpty()) continue;
            // 先看是不是道具类型（中英文都认），是就作为道具项进列表
            const auto own = alias.constFind(t);
            if (own != alias.constEnd()) {
                PrioEntry e;
                e.isItem = true;
                e.itemType = own.value();
                cfg.prio.push_back(e);
                continue;
            }
            bool ok = false;
            const uint32_t id = t.toUInt(&ok);
            if (ok && id) {
                cfg.ids.push_back(id);
                PrioEntry e;
                e.id = id;
                cfg.prio.push_back(e);
                continue;
            }
            const auto it2 = rev.constFind(t);
            if (it2 != rev.constEnd()) {
                cfg.ids.push_back(it2.value());
                PrioEntry e;
                e.id = it2.value();
                cfg.prio.push_back(e);
            } else {
                Logger::log(QString("百鬼夜行自动投豆: 无法识别的优先项 <%1>").arg(t));
            }
        }

        // 道具优先级（稀有度/队首模式）：只认道具类型，式神项忽略
        const auto itemAlias2 = [&]() {
            static const QHash<QString, QString> m = {
                { QStringLiteral("冻结"), QStringLiteral("bingdong") },
                { QStringLiteral("减速"), QStringLiteral("jiansu") },
                { QStringLiteral("加速撒豆"), QStringLiteral("jiasu") },
                { QStringLiteral("概率up"), QStringLiteral("up") },
                { QStringLiteral("好友概率up"), QStringLiteral("haoyouup") },
                { QStringLiteral("获取豆子"), QStringLiteral("douzi") },
            };
            return m;
        }();
        for (const QString& one : itemPrioStr.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
            const QString t = one.trimmed();
            if (t.isEmpty()) continue;
            QString key = t;
            if (itemAlias2.contains(t)) key = itemAlias2.value(t);
            static const QStringList keys = { QStringLiteral("bingdong"), QStringLiteral("jiansu"),
                                              QStringLiteral("jiasu"), QStringLiteral("up"),
                                              QStringLiteral("haoyouup"), QStringLiteral("douzi") };
            if (keys.contains(key) && !cfg.itemPrio.contains(key)) cfg.itemPrio << key;
        }
        return cfg;
    }

    // 本局目标式神判定结果：
    // rosterHits     本局式神名单中命中的优先列表式神（按优先顺序）
    // candidateIndex 3 选 1 鬼王候选中命中的优先列表式神索引（界面从左到右），未命中为 -1
    struct GwTargetJudge {
        QVector<uint32_t> rosterHits;
        int candidateIndex = -1;

        bool hasTarget() const { return !rosterHits.isEmpty() || candidateIndex >= 0; }
    };

    // 判断本局是否存在优先列表里的式神：
    // 命中本局完整名单（roster）或 3 选 1 鬼王候选（candidate）任一即视为有目标；
    // 两者都未命中时，再由 exitWhenNoTargetBoss 决定是否退出本局。
    static GwTargetJudge judgeGwTargets(const GwCfg& cfg,
                                        const QVector<uint32_t>& rosterIds,
                                        const QVector<uint32_t>& candidateIds)
    {
        GwTargetJudge result;
        for (const PrioEntry& e : cfg.prio) {
            if (e.isItem || !e.id) continue;
            if (rosterIds.contains(e.id) && !result.rosterHits.contains(e.id)) {
                result.rosterHits.push_back(e.id);
            }
            if (result.candidateIndex < 0) {
                const int idx = candidateIds.indexOf(e.id);
                if (idx >= 0) result.candidateIndex = idx;
            }
        }
        return result;
    }

    // 式神稀有度：2:N 3:R 4:SR 5:SSR 6:SP（shishen.json 的 rarity 字段）
    static int heroRarity(uint32_t id)
    {
        // N=2 R=3 SR=4 SSR=5 SP=6 UR=7（UR 视为高于 SP）
        return shishen::rarities().value(id, 0);
    }

    // 获取当前游戏画面（后备缓冲区/截图）尺寸。
    // 高 DPI 缩放下脚本进程看到的物理客户区可能是游戏后备缓冲区的整数倍
    // （例如 4K 200% 缩放：客户区 2300x1296，后备缓冲区 1150x648）。
    // Hook 点击、截图 ROI 都使用后备缓冲区坐标系，所有落点必须按该尺寸换算。
    static cv::Size currentCaptureSize()
    {
        GameWindow& gw = GameWindow::instance();
        cv::Size size;
        const QString pid = gw.processId();
        if (!pid.isEmpty() && capture::getDx11CaptureSize(pid, size)) {
            gw.setLastCaptureSize(size);
            return size;
        }
        // DLL 共享内存尚未就绪时回退到最近一次截图尺寸（通常由进入/开始按钮的识别刷新）
        size = gw.lastCaptureSize();
        if (size.width > 0 && size.height > 0) {
            return size;
        }
        // 最后兜底：按客户区尺寸（100% 缩放下与后备缓冲区一致）
        RECT rc{};
        const HWND hw = gw.handle();
        if (hw && GetClientRect(hw, &rc) && rc.right > 0 && rc.bottom > 0) {
            size = cv::Size(rc.right - rc.left, rc.bottom - rc.top);
            gw.setLastCaptureSize(size);
            return size;
        }
        return cv::Size();
    }

    // 按「截图/后备缓冲区」坐标执行一次点击。
    // 点击模式分发由 GameWindow::clickInWindow 负责：
    //    Hook        -> DLL 直接使用后备缓冲区坐标（后台，不抢前台）
    //    PostMessage -> 映射为客户区坐标后投递
    //    InputMouse  -> 映射为客户区并转屏幕坐标后 SendInput
    static bool clickCapturePoint(const QPoint& capturePt, QString& detail)
    {
        GameWindow& gw = GameWindow::instance();
        if (!IsWindow(gw.handle())) {
            detail = QStringLiteral("无效窗口");
            return false;
        }
        const cv::Size captureSize = currentCaptureSize();
        if (captureSize.width <= 0 || captureSize.height <= 0) {
            detail = QStringLiteral("无法获取画面尺寸");
            return false;
        }
        const int x = qBound(0, capturePt.x(), captureSize.width - 1);
        const int y = qBound(0, capturePt.y(), captureSize.height - 1);
        gw.setLastCaptureSize(captureSize);
        gw.clickInWindow(cv::Point(x, y), QString());

        detail = QStringLiteral("画面%1x%2 模式=%3")
                     .arg(captureSize.width).arg(captureSize.height)
                     .arg(SETTING_CONFIG.getMouseClickMode());
        return true;
    }

    // 百鬼实时状态快照（共享内存，DLL 侧 Python 每轮写一次）
    struct GwLiveSnap {
        QHash<uint32_t, QPair<double, double>> tg;
        QHash<uint32_t, double> mul;
        QHash<uint32_t, double> rx;     // 真实世界 x（0 = 无）
        QVector<ItemHit> items;
        QStringList rewards;
        int bean = 0;
        int alive = 0;
        int born = 0;
        int walkStart = 0;
    };

    // 读共享内存：OpenFileMapping 按 PID 缓存，之后只做指针读，无系统调用开销。
    // seqlock：前后各读一次 sequence，不一致就丢弃这一帧（写入中）。
    static bool readGwLive(GwLiveSnap& out)
    {
        // 按 PID 缓存映射：一个脚本实例只绑一个窗口，但切换窗口时旧句柄要能复用/清理，
        // 多游戏窗口并存时也不会互相踩。
        struct Entry { HANDLE h = nullptr; GwLiveShared* v = nullptr; };
        static QHash<DWORD, Entry> cache;
        static bool sawLiveLog = false;

        const QString pidStr = GameWindow::instance().processId();
        const DWORD pid = pidStr.isEmpty() ? 0 : pidStr.toULong();
        if (!pid) return false;

        static bool loggedFail = false;
        Entry& e = cache[pid];
        if (!e.v) {
            const QString name = QStringLiteral("OnmyojiGwLive_%1").arg(pid);
            e.h = OpenFileMappingW(FILE_MAP_READ, FALSE,
                                   reinterpret_cast<LPCWSTR>(name.utf16()));
            const DWORD errOpen = e.h ? 0 : GetLastError();
            if (e.h) {
                e.v = static_cast<GwLiveShared*>(
                    MapViewOfFile(e.h, FILE_MAP_READ, 0, 0, sizeof(GwLiveShared)));
                if (!e.v) {
                    CloseHandle(e.h);
                    e.h = nullptr;
                }
            }
            if (!e.v) {
                if (!loggedFail) {
                    loggedFail = true;
                    Logger::log(QString("百鬼夜行自动投豆: 无法读取数据 pid=%1 name=%2 err=%3")
                        .arg(pid).arg(name).arg(errOpen));
                }
                return false;
            }
            Logger::log(QString("百鬼夜行自动投豆: 数据读取就绪 pid=%1 name=%2")
                .arg(pid).arg(name));
        }
        if (cache.size() > 8) {          // 兜底：避免长时间运行堆积句柄
            for (auto it = cache.begin(); it != cache.end();) {
                if (it.key() != pid) {
                    if (it->v) UnmapViewOfFile(it->v);
                    if (it->h) CloseHandle(it->h);
                    it = cache.erase(it);
                } else {
                    ++it;
                }
            }
        }
        GwLiveShared* view = e.v;

        if (!view || view->magic != GW_LIVE_MAGIC
            || view->version != GW_LIVE_VERSION) {
            return false;
        }

        const uint32_t s1 = view->sequence;
        if (s1 == 0) return false;

        out.tg.clear();
        out.mul.clear();
        out.rx.clear();
        out.items.clear();
        out.rewards.clear();

        const uint32_t n = qMin(view->targetCount, (uint32_t)GW_LIVE_TARGET_CAP);
        for (uint32_t i = 0; i < n; ++i) {
            const GwLiveTarget& t = view->targets[i];
            if (!t.heroId) continue;
            out.tg.insert(t.heroId, { t.prog, t.age });
            out.mul.insert(t.heroId, t.mul);
            if (t.rx != 0.0f) out.rx.insert(t.heroId, t.rx);
        }
        const uint32_t m = qMin(view->itemCount, (uint32_t)GW_LIVE_ITEM_CAP);
        for (uint32_t i = 0; i < m; ++i) {
            ItemHit it;
            it.x = view->items[i].x;
            it.y = view->items[i].y;
            it.type = QString::fromLatin1(view->items[i].type);
            out.items.push_back(it);
        }
        const uint32_t r = qMin(view->rewardCount, (uint32_t)GW_LIVE_REWARD_CAP);
        for (uint32_t i = 0; i < r; ++i) out.rewards << QString::number(view->rewardIds[i]);
        out.bean = int(view->bean);
        out.alive = int(view->alive);
        out.born = int(view->born);
        out.walkStart = int(view->walk);

        const bool ok = (view->sequence == s1);   // 两次一致才算这一帧完整
        if (ok && !out.tg.isEmpty() && !sawLiveLog) {
            sawLiveLog = true;
            Logger::log(QString("百鬼夜行自动投豆: 已接管数据 targets=%1 items=%2 豆子=%3")
                .arg(out.tg.size()).arg(out.items.size()).arg(out.bean));
        }
        return ok;
    }

    // 式神 id → 名字（src/resource/shishen.json，278 条，进程内只读一次）
    static QHash<uint32_t, QString> heroNames()
    {
        // 统一由 ShishenTable 加载（兼容 shishenV36.json 与旧 shishen.json）
        return shishen::names();
    }

    // 式神 id → 稀有度（shishen.json 的 rarity 字段，数字越大越稀有）
    static QHash<uint32_t, int> heroRarities()
    {
        static const QHash<uint32_t, int> table = []() {
            QHash<uint32_t, int> m;
            QFile f(QCoreApplication::applicationDirPath()
                    + QStringLiteral("/src/resource/shishen.json"));
            if (!f.open(QIODevice::ReadOnly)) {
                return m;
            }
            const QJsonObject root = QJsonDocument::fromJson(f.readAll()).object();
            for (auto it = root.constBegin(); it != root.constEnd(); ++it) {
                m.insert(it.key().toUInt(),
                         it.value().toObject().value(QStringLiteral("rarity")).toInt());
            }
            return m;
        }();
        return table;
    }

    constexpr int kWaitRoundStartMs = 120000;  // 等待回合开始上限
    constexpr int kCollectRoundMs   = 8000;    // 收集阶段上限（名单一次即完整，短采后即汇总）
    constexpr int kEmptyEndStreak   = 2;       // 连续空帧判回合结束
}

// 旧版町中：点击【百鬼夜行】入口灯笼。
// 「百鬼夜行」在旧版町中是场景里的灯笼美术字（图片 NPC），不是 font/uifont 的
// UI 文本记录（实测内存扫描找不到对应文本节点），因此 OCR 识别失败时用实机
// 裁剪的灯笼模板定位并点击。
static bool clickGhostWalkEntryOldTingzhong(const QString& screenshotPath)
{
    const QString clicked = actions.opencvRecognizesAndClick(
        screenshotPath + QStringLiteral("old-town-baiguiyexing.png"),
        0.85, true, false, commonExclude);
    if (clicked.isEmpty()) {
        Logger::log(QStringLiteral("旧版町中：灯笼模板未识别到【百鬼夜行】"));
        return false;
    }
    Logger::log(QStringLiteral("旧版町中：已通过灯笼模板点击【百鬼夜行】"));
    return true;
}

// 新版町中：点击【百鬼夜行】入口挂旗。
// 新版町中入口是竖排「百鬼夜行」美术字挂旗（横幅），OCR 按横排整词识别必然
// 失败，且内存扫描（UTF-16/UTF-8/GBK 全量 + font/uifont 活体记录 + 资源名池）
// 确认两种町中的入口都不是文本节点、坐标埋在场景节点变换流里无法直接读取，
// 因此同样用实机裁剪模板定位。模板自匹配 1.000，次高峰仅 0.415，区分度充足。
static bool clickGhostWalkEntryNewTingzhong(const QString& screenshotPath)
{
    const QString clicked = actions.opencvRecognizesAndClick(
        screenshotPath + QStringLiteral("new-town-baiguiyexing.png"),
        0.80, true, false, commonExclude);
    if (clicked.isEmpty()) {
        Logger::log(QStringLiteral("新版町中：挂旗模板未识别到【百鬼夜行】"));
        return false;
    }
    Logger::log(QStringLiteral("新版町中：已通过挂旗模板点击【百鬼夜行】"));
    return true;
}

// OCR 失败后的町中入口兜底：先试旧版灯笼，再试新版挂旗
static void clickGhostWalkEntryFallback(const QString& screenshotPath)
{
    if (!clickGhostWalkEntryOldTingzhong(screenshotPath)) {
        clickGhostWalkEntryNewTingzhong(screenshotPath);
    }
}

// 系统方案-百鬼夜行扫描。
// 数据来源：注入 DLL (dx11_hook) 内的进程内差分扫描线程，实体表经
// OnmyojiDx11EntityShared_{pid} 共享内存直传，无截图识别环节。
// heroId 为 DLL 侧邻近归属参考值（0x100=256 等常量会污染），仅供观察。
bool executeGhostWalkScan()
{
    QString screenshotPath = AppPaths::instance().screenshotPath();
    auto& scanner = Dx11EntityScanner::instance();

    DWORD pid = GameWindow::instance().currentPid();
    if (pid == 0) pid = GameWindow::instance().boundPid();
    if (pid == 0) {
        Logger::log(QString("百鬼夜行扫描: 未定位到游戏进程"));
        return false;
    }
    if (!scanner.ensureOpen(pid)) {
        // DLL 未注入时实体映射不存在。下发一次日志路径即可让注入器把 DLL
        // 加载进游戏进程（纯注入，不产生任何截图），再重试映射。
        Logger::log(QString("百鬼夜行扫描: 未获取到实体数据 (PID=%1)，尝试注入 hook DLL").arg(pid));
        capture::setDllLogPath();
        if (!scanner.ensureOpen(pid)) {
            Logger::log(QString("百鬼夜行扫描: 注入后仍未获取到实体数据 (PID=%1)"
                " —— DLL 版本过旧（需含实体扫描子系统）或注入失败").arg(pid));
            return false;
        }
        Logger::log(QString("百鬼夜行扫描: hook DLL 已注入，开始等待扫描线程出帧"));
    }

    Logger::log(QString("开始任务：【百鬼夜行】"));
    // ---- 阶段 0: 点击进入----
    if (actions.opencvRecognizesAndClick(screenshotPath + "ghost-walk-enter-btn.png", 0.65, true, false, ClickExclude{0.2, 0.2, 0.2, 0.2}).isEmpty())
    {
        Logger::log(QString("点击【进入】失败"));
        return false;
    }

    waitRandomWithEventProcessing(2000, 500);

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

        // 脚本此时已拿到名单和豆子数，点下去就能正常接管投豆。
        Logger::log(QStringLiteral("百鬼夜行自动投豆: 押注已就绪。"));

        //进行鬼王选择：候选按界面从左到右对应 bossRoi[0..2]
        const QRectF bossRoi[3] = {
            {17.0, 56.5, 7.5, 16.5},
            {46.8, 54, 7.5, 16.5},
            {75.5, 56.5, 7.5, 16.5},
        };
        const auto bet = scanner.readCurrent();
        QVector<uint32_t> cand;   // 界面顺序（左 -> 右）
        for (int i = static_cast<int>(bet.options.size()) - 1;
             i >= 0 && cand.size() < 3; --i) {
            if (bet.options[i]) cand.push_back(bet.options[i]);
        }
        if (cand.isEmpty()) {
            Logger::log(QStringLiteral("百鬼夜行: 未读取到鬼王候选，保持默认选择"));
        } else {
            QString candLine;
            for (const uint32_t id : cand) {
                const QString n = heroNames().value(id);
                if (!candLine.isEmpty()) candLine += QStringLiteral(",");
                candLine += n.isEmpty() ? QString::number(id)
                                        : QStringLiteral("%1(%2)").arg(id).arg(n);
            }

            // 本局目标判定：优先列表式神命中本局名单或 3 选 1 候选都算有目标
            const GwCfg cfgPick = loadGwCfg();
            const GwTargetJudge targetJudge = judgeGwTargets(cfgPick, rosterOrder, cand);
            if (!cfgPick.ids.isEmpty()) {
                if (targetJudge.rosterHits.isEmpty()) {
                    Logger::log(QStringLiteral("百鬼夜行: 本局名单未命中优先列表式神"));
                } else {
                    const auto names = heroNames();
                    QStringList hitNames;
                    for (const uint32_t id : targetJudge.rosterHits) {
                        const QString n = names.value(id);
                        hitNames << (n.isEmpty() ? QString::number(id)
                                                 : QStringLiteral("%1(%2)").arg(id).arg(n));
                    }
                    Logger::log(QStringLiteral("百鬼夜行: 本局名单命中优先列表式神: %1")
                                    .arg(hitNames.join(QStringLiteral(","))));
                }
            }

            int pickIndex = targetJudge.candidateIndex;
            QString reason;
            // 1) 优先队列命中：按队列顺序取第一个出现在候选里的式神
            if (pickIndex >= 0) {
                reason = QStringLiteral("优先队列");
            } else if (cfgPick.exitWhenNoTargetBoss && !cfgPick.ids.isEmpty() && !targetJudge.hasTarget()) {
                // 无目标鬼王：开关开启、已配置优先式神，且本局名单与鬼王候选均未命中
                Logger::log(QStringLiteral("百鬼夜行: 本局无目标式神，按配置退出本局"));
                waitRandomWithEventProcessing(1200,200);
                // 点击返回
                if (actions.yoloRecognizesAndClick(0.60, true, "common-exit-yellow", commonExclude).isEmpty())
                {
                    Logger::log(QString("无法识别到【黄色返回】按钮"));
                    return false;
                }

                waitRandomWithEventProcessing(1200,200);

                if (actions.yoloRecognizesAndClick(0.65, true, "common-btn-yellow_confirm", commonExclude).isEmpty())
                {
                    Logger::log(QString("无法识别到【确定】按钮"));
                    return false;
                }

                waitRandomWithEventProcessing(3000,200);

                //需要再次点击百鬼夜行
                //旧版町中
                if (actions.ocrRecognizesAndClick("百鬼夜行", 0.65, true, QRectF(0.0, 0.0, 100.0, 100.0), ocr::Enhance::Upscale).isEmpty()) {
                    Logger::log(QString("无法识别点击【百鬼夜行】"));
                    //如果OCR识别失败 转为从UI中找到百鬼夜行并点击
                    //两种町中的入口都是美术字图片（旧版灯笼 / 新版竖排挂旗），
                    //按旧版 -> 新版顺序尝试模板匹配定位并点击
                    clickGhostWalkEntryFallback(screenshotPath);
                }
                waitWithEventProcessing(2000);
                return true;
            }
            // 2) 优先队列没有：选稀有度最高的，同稀有度取第一个（最左）
            //    shishen.json 数据不全，候选 id 查不到稀有度时直接默认第一个
            if (pickIndex < 0) {
                const auto rarity = heroRarities();
                bool dataMissing = false;
                for (const uint32_t id : cand) {
                    if (!rarity.contains(id)) {
                        dataMissing = true;
                        break;
                    }
                }
                if (dataMissing) {
                    pickIndex = 0;
                    reason = QStringLiteral("稀有度数据缺失，默认第一个");
                } else {
                    int best = -1;
                    for (int i = 0; i < cand.size(); ++i) {
                        const int r = rarity.value(cand[i]);
                        if (r > best) {
                            best = r;
                            pickIndex = i;
                        }
                    }
                    reason = QStringLiteral("稀有度%1最高").arg(best);
                }
            }

            const uint32_t pickId = cand[pickIndex];
            const QString pickName = heroNames().value(pickId, QString::number(pickId));
            Logger::log(QString("百鬼夜行: 鬼王选择 %1(第%2个) | 候选=%3 | 原因=%4")
                .arg(pickName).arg(pickIndex + 1).arg(candLine).arg(reason));

            if (actions.clickInRoi(bossRoi[pickIndex], true).isEmpty()) {
                Logger::log(QStringLiteral("百鬼夜行: 鬼王选择点击失败"));
                return false;
            }
        }

        waitRandomWithEventProcessing(1200, 500);

        if (actions.ocrRecognizesAndClick("开始", 0.7, true, QRectF(69.6, 68.7, 30.4, 31.3), ocr::Enhance::Upscale | ocr::Enhance::AutoInvert).isEmpty()) {
            Logger::log(QString("无法识别点击【开始】"));
            return false;
        }

        waitRandomWithEventProcessing(1700,200);

        //拖拽把5改成10：模板定位数字按钮，取中心点后向右拖动约整宽的 30%
        const auto numBtnMatches = actions.opencvFindAll(screenshotPath + "ghost-walk-num-btn.png", 0.55, true);
        qDebug() << QString("百鬼夜行: 数字按钮模板命中 %1 个").arg(numBtnMatches.size());
        if (numBtnMatches.empty())
        {
            Logger::log(QString("未找到数字按钮，跳过拖拽"));
        }
        else
        {
            const OpenCvMatch& btn = numBtnMatches.front();   // 结果按分数降序，取最优
            const cv::Size captureSize = GameWindow::instance().lastCaptureSize();
            qDebug() << QString("百鬼夜行: 数字按钮中心 (%1,%2) 分数 %3 截图 %4x%5")
                .arg(btn.center.x).arg(btn.center.y)
                .arg(btn.score, 0, 'f', 2)
                .arg(captureSize.width).arg(captureSize.height);

            if (captureSize.width <= 0 || captureSize.height <= 0)
            {
                Logger::log(QString("拖拽失败: 截图尺寸无效"));
                return false;
            }

            // 中心点像素 -> 百分比，向右拖约整宽的 30%，终点夹在画面内
            const double fromX = 100.0 * btn.center.x / captureSize.width;
            const double fromY = 100.0 * btn.center.y / captureSize.height;
            const double toX = qMin(fromX + 30.0, 99.0);
            // 按下点不变，松开点向上随机偏移最多 10%
            const double upOffset = QRandomGenerator::global()->bounded(10.0);
            const double toY = fromY - upOffset;
            qDebug() << QString("百鬼夜行: 拖拽 (%1,%2)% -> (%3,%4)% 向上偏移 %5%")
                .arg(fromX, 0, 'f', 2).arg(fromY, 0, 'f', 2)
                .arg(toX, 0, 'f', 2).arg(toY, 0, 'f', 2)
                .arg(upOffset, 0, 'f', 2);
            if (actions.swipeBetweenPoints(QPointF(fromX, fromY), QPointF(toX, toY),
                                           SETTING_CONFIG.getMouseControlMode(), 500).isEmpty())
            {
                Logger::log(QString("滑动失败"));
                return false;
            }
        }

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
            // 打印完整队列：道具和式神混在一起按顺序判断，只列 ids 会让人以为道具没生效
            QString s2;
            for (const PrioEntry& e : cfg.prio) {
                if (!s2.isEmpty()) s2 += QStringLiteral(" → ");
                s2 += e.isItem ? itemLabel(e.itemType)
                               : QString::number(e.id);
            }
            Logger::log(cfg.prio.isEmpty()
                ? QStringLiteral("百鬼夜行自动投豆: 未配置优先项，砸最左侧（最先离场）目标")
                : QString("百鬼夜行自动投豆: 优先顺序 %1").arg(s2));
        }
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
        // 目标表：id|进度|存活秒数|速度倍率（1=正常，<1 减速，0 冰冻）
        // 道具位置：DLL 扫出来的上半屏 Node，格式 x|y|名字（y 是 UI 坐标，原点左下）
        const QString itemPath = QCoreApplication::applicationDirPath()
            + QStringLiteral("/src/resource/hook/gw_itempos.txt");
        auto readItems = [&itemPath](QVector<ItemHit>& out) -> bool {
            out.clear();
            QFile f(itemPath);
            const QDateTime mt = QFileInfo(f).lastModified();
            if (!mt.isValid() || mt.secsTo(QDateTime::currentDateTime()) > 2)
                return false;
            if (!f.open(QIODevice::ReadOnly)) return false;
            const QStringList lines = QString::fromLatin1(f.readAll())
                                          .split(QLatin1Char('\n'), Qt::SkipEmptyParts);
            for (const QString& ln : lines) {
                const QStringList p = ln.trimmed().split(QLatin1Char('|'));
                if (p.size() < 2) continue;
                ItemHit it;
                it.x = p[0].toDouble();
                it.y = p[1].toDouble();
                if (p.size() >= 3) it.type = p[2].trimmed().toLower();
                out.push_back(it);
            }
            return !out.isEmpty();
        };

        auto readTargets = [&targetsPath](QHash<uint32_t, QPair<double, double>>& out,
                                          QHash<uint32_t, double>& mulOut) -> bool {
            out.clear();
            mulOut.clear();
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
                if (p.size() >= 4) mulOut.insert(id, p[3].toDouble());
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
        int sincePause = 0;
        int lastAlive = -1;
        uint32_t lastClickId = 0;

        // 拟人节拍：基础间隔随机抖动，每 15~25 次插入一次 300~800ms 的停顿。
        // 加速（吃到 jiasu）时整体压快，避免跟丢。
        auto nextClickDelay = [&sincePause](bool fast) -> int {
            auto* rng = QRandomGenerator::global();
            ++sincePause;
            if (sincePause >= 25 + int(rng->bounded(16))) {
                sincePause = 0;
                return 900 + int(rng->bounded(600));      // 犹豫一下
            }
            // 攻速上限：正常约 0.7s 一次，吃到加速约 0.4s。
            // 点得比这快不会生效（游戏吞掉），只会白耗豆子。
            return fast ? 400 + int(rng->bounded(60))     // 400~459ms
                        : 700 + int(rng->bounded(80));    // 700~779ms
        };
        bool stopRun = false;
        int throwCap = kAutoThrowMax;   // 有豆子数据后按豆子数放宽，30 次根本不够一局
        while (TaskRunner::instance().isRunning() && clicks < throwCap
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
                QHash<uint32_t, double> mulMap;              // id -> 速度倍率
                GwLiveSnap live;
                const bool liveOk = readGwLive(live);
                const bool hasReal = readRealPos(rp);
                // 表空也要放行：砸中最后一只时表会变空，命中判定必须能看到
                if (liveOk && !live.tg.isEmpty()) {
                    tg = live.tg;
                    mulMap = live.mul;
                    if (live.bean > 0) {
                        throwCap = qMax(kAutoThrowMax, live.bean / 2);
                    }
                    // 掉人头只能说明「场上少了一只」，分不清是不是锁定目标，
                    // 拿它做冷却会误伤真正想砸的那只，所以不再据此暂停。
                    lastAlive = live.alive;
                } else if (!readTargets(tg, mulMap) && !trackId) {
                    QThread::msleep(250);
                    continue;
                }

                // 必须是「见过非零豆子之后归零」才算真的用完：
                // 映射刚建、Python 还没写进去时 bean 也是 0，不能据此退出。
                {
                    static bool sawBean = false;
                    if (liveOk && live.bean > 0) sawBean = true;
                    if (liveOk && sawBean && live.bean <= 0) {
                        Logger::log(QStringLiteral("百鬼夜行自动投豆: 豆子已用完，停止点击等待结算"));
                        break;
                    }
                }
                QStringList rewardIds;
                if (liveOk) {
                    rewardIds = live.rewards;
                } else {
                    int rewardN = 0;
                    QString rewardCsv;
                    readReward(rewardN, rewardCsv);
                    rewardIds = rewardCsv.split(QLatin1Char(','), Qt::SkipEmptyParts);
                }

                // 已入账 = 已经砸掉并消失。目标表不一定同步（DLL 按 age 推算在场），
                // 所以这里主动停手，避免对着已经不存在的物体反复点击。
                if (trackId && rewardIds.contains(QString::number(trackId))) {
                    if (!hitDone.contains(trackId)) {
                        ++hitsOnPriority;
                        hitDone.insert(trackId);
                        Logger::log(QString("百鬼夜行自动投豆: 砸中 %1（已入账，进度%2）")
                            .arg(heroLabel(trackId)).arg(trackProg, 0, 'f', 2));
                    }
                    trackId = 0;
                    missStreak = 0;
                }
                if (stopRun) break;

                // ---- 命中判定 ----
                // 不能只看「目标从表里消失」：相邻式神砸中也会让人数-1，
                // 目标自己飞出场同样会消失。真正权威的是 rewardHeroList
                // （DLL 写在 gw_stats.txt 第 9 段）——只有砸中的式神才会入账。
                if (trackId) {
                    if (!tg.contains(trackId)) {
                        ++missStreak;
                        if (missStreak >= 2) {          // 连续两帧都不在 = 真的没了
                            const bool got = rewardIds.contains(QString::number(trackId));
                            if (got) {
                                ++hitsOnPriority;
                                hitDone.insert(trackId);   // 命中过的不再作为优先目标
                                Logger::log(QString("百鬼夜行自动投豆: 砸中 %1（已入账，进度%2）")
                                    .arg(heroLabel(trackId)).arg(trackProg, 0, 'f', 2));
                            } else {
                                // 没入账：要么砸到别的式神、要么它自己飞走了
                                Logger::log(QString("百鬼夜行自动投豆: %1 离场未入账（进度%2）")
                                    .arg(heroLabel(trackId)).arg(trackProg, 0, 'f', 2));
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

                // ---- 选目标：按优先列表逐项找第一个「当前可用」的 ----
                // 列表混排式神和道具类型，谁在前就先处理谁：
                //   道具条目 → 该类型有货就砸，没有就看下一项
                //   式神条目 → 在场且没砸过就砸
                uint32_t wantId = 0;
                ItemHit itemPick;
                bool hasItemPick = false;

                // 三种运行模式共用「道具优先」这一段：按 itemPrio 顺序找第一类有货的，
                // 每类里挑最靠左的（x 最小 = 最先飞出去，最值得砸）
                auto pickItem = [&]() -> bool {
                    if (cfg.itemPrio.isEmpty()) return false;
                    QVector<ItemHit> itemsNow;
                    if (liveOk && !live.items.isEmpty()) itemsNow = live.items;
                    else if (!readItems(itemsNow)) return false;
                    for (const QString& k : cfg.itemPrio) {
                        for (const ItemHit& it : itemsNow) {
                            if (it.type != k) continue;
                            if (!hasItemPick || it.x < itemPick.x) {
                                itemPick = it;
                                hasItemPick = true;
                            }
                        }
                        if (hasItemPick) return true;
                    }
                    return false;
                };

                // 最左侧（进度最大）的一只，队首/稀有度模式用
                auto leftmost = [&](bool rarityFilter) -> uint32_t {
                    uint32_t best = 0;
                    double bestProg = -1.0;
                    for (auto it = tg.constBegin(); it != tg.constEnd(); ++it) {
                        if (hitDone.contains(it.key())) continue;
                        if (rewardIds.contains(QString::number(it.key()))) continue;
                        if (rarityFilter && heroRarity(it.key()) < cfg.rarityMin) continue;
                        if (it.value().first > bestProg) {
                            bestProg = it.value().first;
                            best = it.key();
                        }
                    }
                    return best;
                };

                if (cfg.runMode == QStringLiteral("队首模式")) {
                    // 先道具，再一直砸最左那只
                    if (!pickItem()) wantId = leftmost(false);
                } else if (cfg.runMode == QStringLiteral("稀有度模式")) {
                    // 先道具，再砸达到稀有度要求里最左的一只
                    if (!pickItem()) wantId = leftmost(true);
                } else if (!cfg.prio.isEmpty()) {
                    QVector<ItemHit> itemsNow;
                    bool itemsOk = false;
                    if (liveOk && !live.items.isEmpty()) {
                        itemsNow = live.items;
                        itemsOk = true;
                    } else {
                        // 共享内存这一帧没道具（或没写入）时回退文件，
                        // 两条路任意一条有货就认，避免漏砸。
                        itemsOk = readItems(itemsNow);
                    }
                    for (const PrioEntry& e : cfg.prio) {
                        if (e.isItem) {
                            if (!itemsOk) continue;
                            for (const ItemHit& it : itemsNow) {
                                if (it.type != e.itemType) continue;
                                if (!hasItemPick || it.x > itemPick.x) {
                                    itemPick = it;
                                    hasItemPick = true;
                                }
                            }
                            if (hasItemPick) break;
                        } else if (tg.contains(e.id) && !hitDone.contains(e.id)
                                   && !rewardIds.contains(QString::number(e.id))) {
                            wantId = e.id;
                            break;
                        }
                    }
                }

                // 砸道具：落点在上半屏，和式神互不干扰，砸中即从表里消失
                if (hasItemPick && clicks < throwCap) {
                    const cv::Size captureSize = currentCaptureSize();
                    const double cwI = captureSize.width;
                    const double chI = captureSize.height;
                    if (cwI > 16.0 && chI > 16.0) {
                        // UI 坐标：原点左下、y 向上；设计分辨率 1280x720
                        const int sxI = qBound(2, int(itemPick.x / 1280.0 * cwI),
                                               int(cwI) - 3);
                        const int syI = qBound(2, int((720.0 - itemPick.y) / 720.0 * chI),
                                               int(chI) - 3);
                        // 同一位置连砸没有意义：道具在动，位置不变说明数据没更新
                        static int lastIX = -1, lastIY = -1, sameICnt = 0;
                        if (qAbs(sxI - lastIX) < 6 && qAbs(syI - lastIY) < 6) {
                            if (++sameICnt >= 3) {
                                sameICnt = 0;
                                QThread::msleep(300);
                                continue;
                            }
                        } else {
                            sameICnt = 0;
                        }
                        lastIX = sxI;
                        lastIY = syI;
                        QString detI;
                        if (clickCapturePoint(QPoint(sxI, syI), detI)) {
                            ++clicks;
                            Logger::log(QString("百鬼夜行自动投豆: 砸道具 %1 捕获(%2,%3) %4")
                                .arg(itemPick.type).arg(sxI).arg(syI).arg(detI));
                        }
                        QThread::msleep(150);
                    }
                    continue;
                }

                // 严格按队列：优先项都不在场就等，不做兜底（用户明确要求）
                if (!wantId && !hasItemPick && !cfg.prio.isEmpty()) {
                    static qint64 lastW = 0;
                    const qint64 nowMs2 = QDateTime::currentMSecsSinceEpoch();
                    if (nowMs2 - lastW > 5000) {
                        lastW = nowMs2;
                        QString ids;
                        for (auto it = tg.constBegin(); it != tg.constEnd(); ++it)
                            ids += QString::number(it.key()) + QLatin1Char(' ');
                        Logger::log(QString("百鬼夜行自动投豆: 等待优先目标（场上: %1）")
                            .arg(ids.trimmed()));
                    }
                    QThread::msleep(120);
                    continue;
                }
                if (!wantId) {
                    // 优先列表都不可用：砸进度最大的（最接近离场）
                    double bestProg = -1.0;
                    for (auto it = tg.constBegin(); it != tg.constEnd(); ++it) {
                        if (rewardIds.contains(QString::number(it.key()))) continue;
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
                // 冰冻时 prog 会冻住（有效时间停走），如果连续几次都砸同一个点还没入账，
                // 说明落点不对，继续砸只是白烧豆子 —— 跳过一次，下一轮再看。
                {
                    static uint32_t sameId = 0;
                    static double sameProg = -1.0;
                    static int sameCnt = 0;
                    if (wantId == sameId && qAbs(prog - sameProg) < 0.008) {
                        if (++sameCnt >= 3) {
                            sameCnt = 0;
                            Logger::log(QString("百鬼夜行自动投豆: %1 位置不动(进度%2)，跳过重试")
                                .arg(heroLabel(wantId)).arg(prog, 0, 'f', 2));
                            sameId = 0;
                            sameProg = -1.0;
                            QThread::msleep(200);
                            continue;
                        }
                    } else {
                        sameCnt = 0;
                    }
                    sameId = wantId;
                    sameProg = prog;
                }

                if (prog < 0.05) {
                    // 刚出生还在屏幕右侧外，这时候砸等于扔在空处：等它走进来
                    QThread::msleep(60);
                    continue;
                }

                const double realX = rp.value(wantId);
                const bool haveX = hasReal && rp.contains(wantId);
                // 速度倍率：1=正常，<1 被减速，0 被冰冻（此时不预判，直接点它停住的位置）
                const double mul = qBound(0.0, mulMap.value(wantId, 1.0), 3.0);
                // 速度不再依赖配置的「行走时长」：优先用真实坐标差分，
                // 没有真实坐标时用进度差分，两者都能反映减速道具的效果。
                double vWorld = 0.0;
                // 冰冻（mul<=0.01）时式神停在原地，提前量必须是 0，
                // 否则会预判到左侧空白处。
                double leadMs = (mul <= 0.01) ? 0.0 : cfg.leadMs;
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
                    if (mul > 0.01) {
                        leadMs = qMin(static_cast<double>(cfg.leadMs), 300.0);
                    }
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
                // 注意：不要拿 mul 再去缩放 vWorld。进度本身是用「有效时间」算的，
                // 减速时 prog 变化率已经跟着降下来了，vWorld 由 prog 差分得出，
                // 这里再乘一次就是双重减速，提前量会缩到几乎为零反而点左。

                // 不截图：直接用当前捕获画面（后备缓冲区）尺寸算落点。
                // 高 DPI 缩放下物理客户区可能是画面的整数倍，必须按画面坐标计算。
                const cv::Size captureSize = currentCaptureSize();
                const double W = captureSize.width;
                const double Hh = captureSize.height;
                if (W < 16.0 || Hh < 16.0) { QThread::msleep(200); continue; }

                // 提前量只用手动配置值。之前额外加了 220ms 的「出手延迟」，
                // 在式神 8 秒走完全屏（约 110px/s）时这就多推 24px，
                // 再加上 1.2% 画幅的左偏，落点会整体压到式神左侧点空。
                const double leadSec = leadMs / 1000.0;
                const double wxPred = wx + vWorld * leadSec;
                const double rx = live.rx.value(wantId, 0.0);
                int sx;
                if (kUseRxClick && rx != 0.0 && rx > -500.0 && rx < 500.0) {
                    // 真实坐标：位置本身已是最新，再叠提前量会点过头
                    sx = static_cast<int>(W * (rx - kRxLeft) / (kRxRight - kRxLeft));
                } else {
                    sx = static_cast<int>(W * (wxPred - kPathEndX)
                                              / (kPathStartX - kPathEndX));
                }
                sx = qBound(3, sx, static_cast<int>(W) - 4);
                const int yPct = cfg.clickYPercent + (QRandomGenerator::global()->bounded(7) - 3);
                const int sy = qBound(2, static_cast<int>(Hh * yPct / 100),
                                      static_cast<int>(Hh) - 3);

                {
                    static bool loggedY = false;
                    if (!loggedY) {
                        loggedY = true;
                        Logger::log(QString("百鬼夜行自动投豆: 客户区 %1x%2 高度%3%")
                            .arg(static_cast<int>(W)).arg(static_cast<int>(Hh)).arg(yPct));
                    }
                }

                // 手抖：落点随机偏 ±4px，仍在目标体积内，但不会每次都正中
                auto jitter = [](int v, int lo, int hi) {
                    const int d = int(QRandomGenerator::global()->bounded(9)) - 4;
                    return qBound(lo, v + d, hi);
                };
                const QPoint capturePt(jitter(sx, 2, int(W) - 3), jitter(sy, 2, int(Hh) - 3));

                QString detail;
                const bool ok2 = clickCapturePoint(capturePt, detail);
                ++clicks;
                lastClickId = wantId;
                Logger::log(QString("百鬼夜行自动投豆: 砸 %1 %2 进度%3 捕获(%4,%5) y=%6% %7%8")
                    .arg(heroLabel(wantId))
                    .arg(rx != 0.0 ? QString("rx=%1").arg(rx, 0, 'f', 1)
                                   : QString("存活%1s").arg(ageWanted, 0, 'f', 1))
                    .arg(prog, 0, 'f', 2)
                    .arg(capturePt.x()).arg(capturePt.y()).arg(yPct).arg(detail)
                    .arg(mul < 0.99
                         ? QString(" 减速x%1").arg(mul, 0, 'f', 2) : QString()));

                // 命中不在点击后立刻判定：rewardHeroList 入账后由循环顶部统一处理。
                // 间隔按速度倍率收放：吃到 jiasu（加速撒豆）时式神跑得更快，要连得更密。
                QThread::msleep(nextClickDelay(mul > 1.05));
                continue;
            }

        }

        // 结算：碎片要等回合真正结束才落账，而脚本退出时往往还在行走中。
        // 这里最多等 12 秒，轮询到有数据就停，避免"战果 0 个"的假象。
        {
            int rn = 0;
            QString rcsv;
            for (int wait = 0; wait < 30; ++wait) {
                if (readReward(rn, rcsv) && rn > 0) break;
                if (wait == 0) {
                    Logger::log(QStringLiteral("百鬼夜行自动投豆: 等待结算落账…"));
                }
                QThread::msleep(1000);
            }
            if (readReward(rn, rcsv)) {
                ++gwTotalRounds;
                QString pretty;
                QHash<uint32_t, int> count;
                // 格式是 heroId:count（DLL 从 RewardList 取），旧格式是纯 id
                for (const QString& one : rcsv.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
                    const QStringList kv = one.trimmed().split(QLatin1Char(':'));
                    const uint32_t id = kv[0].toUInt();
                    const int cnt = kv.size() > 1 ? qMax(1, kv[1].toInt()) : 1;
                    if (id) {
                        count[id] += cnt;
                        gwTotalFragments[id] += cnt;
                    }
                }
                int totalGot = 0;
                for (auto it = count.constBegin(); it != count.constEnd(); ++it) {
                    totalGot += it.value();
                }
                lastReward = totalGot;
                rn = totalGot;
                for (auto it = count.constBegin(); it != count.constEnd(); ++it) {
                    const QString n2 = heroNames().value(it.key());
                    pretty += QStringLiteral("%1(%2)x%3 ")
                                  .arg(it.key()).arg(n2).arg(it.value());
                }
                Logger::log(QString("百鬼夜行自动投豆: 本轮碎片 %1 个：%2")
                    .arg(rn).arg(pretty.isEmpty() ? QStringLiteral("（无）")
                                                  : pretty.trimmed()));
            }
        }
        Logger::log(QString("百鬼夜行自动投豆: 结束，共点击 %1 次，战果 %2 个，优先式神命中 %3 次")
            .arg(clicks).arg(lastReward).arg(hitsOnPriority));

        waitRandomWithEventProcessing(2000, 200);

        //点击退出
        QString savePathReceiveRewards;

        // 随机生成 0 或 1
        if (QRandomGenerator::global()->bounded(2) == 0)
        {
            savePathReceiveRewards = actions.clickInRoi(QRectF(93.7, 14.7, 4.9, 57), true);
        }else
        {
            savePathReceiveRewards = actions.clickInRoi(QRectF(7.5, 20.8, 4.5, 57), true);
        }

        if (!savePathReceiveRewards.isEmpty())
        {
            Logger::log(QString("点击【碎片奖励】成功"));
        }else
        {
            //这里不需要重试
            return false;
        }
    }

    //结束后 等待2秒
    waitRandomWithEventProcessing(2000, 200);

    return TaskRunner::instance().isRunning();
}

void resetGhostWalkScanStatus()
{
    int totalGot = 0;
    QVector<QPair<uint32_t, int>> items;
    for (auto it = gwTotalFragments.constBegin(); it != gwTotalFragments.constEnd(); ++it) {
        totalGot += it.value();
        items.push_back({ it.key(), it.value() });
    }
    std::sort(items.begin(), items.end(), [](const QPair<uint32_t, int>& a, const QPair<uint32_t, int>& b) {
        return a.second != b.second ? a.second > b.second : a.first < b.first;
    });

    QString pretty;
    const auto names = heroNames();
    for (const auto& item : items) {
        const QString n = names.value(item.first);
        pretty += QStringLiteral("%1(%2)x%3 ")
                      .arg(item.first)
                      .arg(n.isEmpty() ? QString::number(item.first) : n)
                      .arg(item.second);
    }
    Logger::log(QString("百鬼夜行碎片统计: 共完成 %1 轮，累计碎片 %2 个：%3")
        .arg(gwTotalRounds)
        .arg(totalGot)
        .arg(pretty.isEmpty() ? QStringLiteral("（无）") : pretty.trimmed()));

    gwTotalFragments.clear();
    gwTotalRounds = 0;
}

REGISTER_SCENARIO("SYSTEM_GHOSTWALK_SCAN", executeGhostWalkScan,
    resetGhostWalkScanStatus, false)

} // namespace scenarios
