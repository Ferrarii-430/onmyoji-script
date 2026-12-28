#include "src/engine/scenarios/Arena.h"
#include "src/engine/scenarios/ScenarioRegistry.h"

#include <limits>

#include <QJsonObject>
#include <QString>
#include <QStringList>

#include "src/core/AppPaths.h"
#include "src/core/EventLoopUtils.h"
#include "src/core/Logger.h"
#include "src/core/ProfileStore.h"
#include "src/engine/ScriptActions.h"
#include "src/engine/TaskRunner.h"
#include "src/game/GameWindow.h"
#include "src/game/UiTextReader.h"
#include "src/vision/Geometry.h"

using core::waitWithEventProcessing;
using core::waitRandomWithEventProcessing;

namespace scenarios
{
    namespace
    {
        // 斗技界面/流程相关文案与标签，集中在此便于按实际游戏调整。
        constexpr double kOcrScore = 0.6; // OCR 命中阈值
        constexpr double kYoloScore = 0.55; // YOLO 命中阈值

        // 荣誉值周上限：斗技面板上同时存在 a/2200(段位分)、a/1600、a/5000 等多个同类数值，
        // 用分母锁定荣誉值那一条（内存读取与 OCR 兜底共用）
        constexpr int kHonorMax = 4000;

        // 匹配对手最长等待：kMatchPollCount 次，每次 kMatchPollInterval 毫秒
        constexpr int kMatchPollInterval = 3000;
        constexpr int kMatchPollCount = 15;

        // 战斗结束最长等待：kBattlePollCount 次，每次 kBattlePollInterval 毫秒
        constexpr int kBattlePollInterval = 5000;
        constexpr int kBattlePollCount = 240;

        // 匹配成功后等待进入战斗的上限：kBattleEnterPollCount 次，每次 kBattlePollInterval 毫秒
        constexpr int kBattleEnterPollCount = 40;

        //是否随机点击
        constexpr bool randomClick = true;

        constexpr ClickExclude commonExclude{0.2, 0.2, 0.2, 0.2};

        // 跨轮次战斗统计：任务循环结束后由 resetArenaStatus 打印并清零
        thread_local int arenaWinCount = 0;
        thread_local int arenaLoseCount = 0;

        void recordArenaBattleResult(bool win)
        {
            if (win)
            {
                ++arenaWinCount;
            }
            else
            {
                ++arenaLoseCount;
            }
        }
    } // namespace

    bool executeArena()
    {
        const QString screenshotPath = AppPaths::instance().screenshotPath();
        ScriptActions& actions = ScriptActions::instance();
        Logger::log(QString("开始执行自动挂机斗技"));

        // 示例代码：读取当前运行方案(currentItem.id 为正在运行的方案 id)的自定义配置，
        // 取不到时用常量兜底。后续增删配置项时按同样方式取值即可。
        // const QString configId = currentItem.id;
        // const double ocrScore     = getSystemConfigValue(configId, "ocrScore", kOcrScore).toDouble(kOcrScore);
        // const int matchPollCount  = getSystemConfigValue(configId, "matchPollCount", kMatchPollCount).toInt(kMatchPollCount);
        // const bool randomClick    = getSystemConfigValue(configId, "randomClick", true).toBool(true);
        // const QString arenaType   = getSystemConfigValue(configId, "arenaType", QStringLiteral("个人斗技")).toString();
        // Logger::log(QString("斗技运行配置: ocrScore=%1, matchPollCount=%2, randomClick=%3, 类型=%4").arg(ocrScore).arg(matchPollCount).arg(randomClick).arg(arenaType));

        const QString configId = currentItem.id;
        const bool automaticStop = getSystemConfigValue(configId, "automaticStop", true).toBool(true);
        Logger::log(QString("自动斗技运行配置: 刷满信誉值自动停止=%1").arg(automaticStop));

        //开始前的检测
        //有两种情况 升段 和 领取每周奖励
        if (!actions.opencvRecognizesAndClick(screenshotPath + "battle_end.png", 0.65, true, true).isEmpty())
        {
            Logger::log(QString("结算周胜场奖励"));
        }

        waitRandomWithEventProcessing(1500, 200);

        if (actions.ocrContainsText("点击空白处跳过", kOcrScore, QRectF(19.4, 67.6, 60.4, 32.4), ocr::Enhance::Upscale))
        {
            waitWithEventProcessing(3000);
            if (actions.yoloRecognizesAndClick(0.55, false, "common-btn-red_x_solid").isEmpty())
            {
                if (actions.yoloRecognizesAndClick(0.55, false, "common-btn-red_x_transparent").isEmpty())
                {
                    Logger::log(QString("点击【点击空白处跳过】失败"));
                    return false;
                }
            }
        }

        waitRandomWithEventProcessing(1500, 200);

        // 0. 判断斗技荣誉值是否已刷满（仅开启「刷满信誉值自动停止」时才读取荣誉值）
        // actions.ocrRecognizes(QRectF(80, 0, 100, 10));
        if (automaticStop)
        {
            const bool fraction = getNumberOfFraction();
            if (fraction)
            {
                Logger::log(QString("已刷满荣誉值，退出自动斗技任务"));
                return false;
            }
        }

        // 1. 点击「开始匹配」（部分界面按钮文案仅为「匹配」，两者都尝试）
        if (!actions.ocrContainsText("斗技", 0.5, QRectF(0.0, 0.0, 18.7, 11.5),
                                     ocr::Enhance::Upscale | ocr::Enhance::AutoInvert | ocr::Enhance::Grayscale))
        {
            Logger::log(QString("未找到匹配按钮，可能不在斗技界面，结束本次执行"));
            return false;
        }
        waitRandomWithEventProcessing(600, 300);
        if (actions.clickInRoi(QRectF(90.6, 79.3, 5.9, 11.5), true).isEmpty())
        {
            Logger::log(QString("点击【战】失败"));
            return false;
        }

        waitWithEventProcessing(1000);

        //有确定就点一下
        if (!actions.yoloRecognizesAndClick(0.65, true, "common-btn-yellow_confirm", commonExclude).isEmpty())
        {
            Logger::log(QString("点击【确定】按钮"));
        }

        waitWithEventProcessing(4000); // 等待进入战斗

        // 2. 等待匹配到对手后出现[准备]或者[自动]按钮并点击
        // 循环条件检查任务状态：点「停止」后立即中断等待，而非傻等满全部轮询
        bool readied = false;
        for (int i = 0; i < kMatchPollCount && TaskRunner::instance().isRunning(); ++i)
        {
            waitWithEventProcessing(kMatchPollInterval);

            if (!actions.opencvRecognizesAndClick(screenshotPath + "battle-ready.png", 0.65, true, true).isEmpty())
            {
                Logger::log(QString("点击【准备】"));
                readied = true;
                break;
            }

            waitWithEventProcessing(300);

            if (!actions.opencvRecognizesAndClick(screenshotPath + "arena-auto-battle.png", 0.65, true, true).isEmpty())
            {
                Logger::log(QString("点击【自动上阵】"));
                readied = true;
                break;
            }

            //可能在这个阶段对手会直接投降
            waitWithEventProcessing(300);

            if (!actions.opencvRecognizesAndClick(screenshotPath + "battle-victory.png", 0.65, true, true).isEmpty())
            {
                recordArenaBattleResult(true);
                Logger::log(QString("对手投降，直接结算【胜利】"));
                return true;
            }

            Logger::log(QString("等待进入战斗...(%1/%2)").arg(i).arg(kMatchPollCount));
        }
        if (!readied)
        {
            Logger::log(QString(TaskRunner::instance().isRunning()
                                    ? "等待匹配/准备超时，结束本次执行"
                                    : "任务已停止，中止斗技流程"));
            return false;
        }

        // 3. 进入战斗后确保开启「自动」,如果对面是手动上场，那就不管了，挂满30s会开自动的
        bool actionPosition = false;
        for (int i = 1; i <= kBattleEnterPollCount && TaskRunner::instance().isRunning(); ++i)
        {
            Logger::log(QString("等待进入斗技战斗...(%1/%2)").arg(i).arg(kBattleEnterPollCount));
            waitWithEventProcessing(kBattlePollInterval);
            if (actions.yoloContainsLabels(0.5, {"common-exit-battle"}, false))
            {
                Logger::log(QString("已进入斗技战斗"));
                actionPosition = true;
                break;
            }

            if (!actions.opencvRecognizesAndClick(screenshotPath + "battle-victory.png", 0.65, true, true).isEmpty())
            {
                recordArenaBattleResult(true);
                Logger::log(QString("直接结算【胜利】"));
                return true;
            }
        }
        if (!actionPosition)
        {
            Logger::log(QString("超时未进入战斗状态，默认已进入战斗"));
        }

        // 4. 轮询等待战斗结束（胜利/失败结算界面），出现后点击结算继续
        bool isEnd = false;
        bool isWin = false;
        bool isAuto = false;
        for (int i = 0; i < kBattlePollCount && TaskRunner::instance().isRunning(); ++i)
        {
            Logger::log(QString("等待战斗结束...(%1/%2)").arg(i + 1).arg(kBattlePollCount));
            waitWithEventProcessing(kBattlePollInterval);

            if (ScriptActions::instance().opencvContains(screenshotPath + "battle-victory.png", 0.65, true))
            {
                isEnd = true;
                isWin = true;
                break;
            }

            waitWithEventProcessing(1000);

            if (ScriptActions::instance().opencvContains(screenshotPath + "battle-failure.png", 0.65, true))
            {
                isEnd = true;
                isWin = false;
                break;
            }

            waitWithEventProcessing(100);

            if (!isAuto && !actions.ocrRecognizesAndClick("手动", 0.55, randomClick, QRectF(0.0, 76.4, 18.7, 23.6),
                                                          ocr::Enhance::Upscale | ocr::Enhance::AutoInvert).isEmpty())
            {
                Logger::log(QString("开启自动战斗"));
                isAuto = true;
            }
        }
        if (!isEnd)
        {
            Logger::log(QString(TaskRunner::instance().isRunning()
                                    ? "等待战斗结束超时，结束任务"
                                    : "任务已停止，中止斗技流程"));
            return false;
        }

        waitRandomWithEventProcessing(1200, 200);

        // 记录本场战斗胜负（结算点击失败也保留已判定的战绩）
        recordArenaBattleResult(isWin);

        QString path = screenshotPath + (isWin ? "battle-victory.png" : "battle-failure.png");
        if (ScriptActions::instance().opencvRecognizesAndClick(path, 0.65, true, true).isEmpty())
        {
            Logger::log(QString("斗技结算失败!"));
            return false;
        }

        Logger::log(QString("斗技本轮完成（结算：%1）").arg(isWin ? "胜利" : "失败"));

        //为了下一轮正常 等待一会
        waitWithEventProcessing(2000);

        return true;
    }

    bool getNumberOfFraction()
    {
        // 一次性读取，不轮询、不监听：走到这里取到值就返回。
        // 优先 OCR 读取；OCR 失败或识别结果异常（为空、格式不对、数值非法、分母不是荣誉周上限）
        // 时回退内存读取兜底。分母是荣誉周上限，用它锁定荣誉值那一条。
        ScriptActions& actions = ScriptActions::instance();
        // 荣誉值区域极小（约窗口高度 3%）且为暗底亮字，开启放大增强提高识别率
        QJsonArray fractionData = actions.ocrRecognizes(QRectF(13.0, 87.8, 10.0, 3.2), ocr::Enhance::Upscale);
        QString ocrError;
        if (fractionData.empty())
        {
            ocrError = QStringLiteral("OCR 未识别到荣誉值");
        }
        else
        {
            // 正常来说只会有一个文字
            const QString text = fractionData[0].toObject()["text"].toString().trimmed();
            const QStringList parts = text.split("/");
            bool curOk = false;
            bool capOk = false;
            const int cur = parts.size() >= 2 ? parts[0].trimmed().toInt(&curOk) : 0;
            const int cap = parts.size() >= 2 ? parts[1].trimmed().toInt(&capOk) : 0;
            if (curOk && capOk && cap == kHonorMax)
            {
                Logger::log(QString("当前斗技荣誉值：%1").arg(text));
                return cur >= cap;
            }
            ocrError = QString("OCR 识别荣誉值异常：%1").arg(text);
        }
        Logger::log(ocrError + QStringLiteral("，尝试读取荣誉值数据"));

        if (UiTextReader::instance().bind(GameWindow::instance().currentPid()))
        {
            int cur = 0;
            int cap = 0;
            QString raw;
            if (UiTextReader::instance().readFractionOnce(kHonorMax, &cur, &cap, &raw))
            {
                Logger::log(QString("当前斗技荣誉值：%1").arg(raw));
                return cur >= cap;
            }
            Logger::log(QString("未读取到荣誉值数据"));
        }
        else
        {
            Logger::log(QString("读取荣誉值数据失败：无法绑定游戏进程"));
        }
        return false;
    }

    void resetArenaStatus()
    {
        Logger::log(QString("斗技战斗统计: 胜利 %1 次，失败 %2 次")
                        .arg(arenaWinCount)
                        .arg(arenaLoseCount));
        arenaWinCount = 0;
        arenaLoseCount = 0;
        Logger::log(QString("斗技方案状态已重置"));
    }

    // 注册为系统方案：TaskRunner 按注册表调度（注册方式见 ScenarioRegistry.h）
    REGISTER_SCENARIO("SYSTEM_ARENA", executeArena, resetArenaStatus, false)
} // namespace scenarios
