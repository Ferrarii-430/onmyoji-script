//
// Created by CZY on 2026/12/24.
//

#include "Kun28.h"

#include <QRandomGenerator>

#include "ScenarioRegistry.h"

#include <QRegularExpression>
#include <QSet>
#include <QString>

#include "BorderBreakthrough.h"
#include "src/core/AppPaths.h"
#include "src/core/EventLoopUtils.h"
#include "src/core/Logger.h"
#include "src/core/ProfileStore.h"
#include "src/core/SettingManager.h"
#include "src/engine/ScriptActions.h"
#include "src/engine/TaskRunner.h"
#include "src/game/GameWindow.h"
#include "src/game/UiTextReader.h"
#include "src/utils/ScenarioHelpers.h"

using core::waitWithEventProcessing;
using core::waitRandomWithEventProcessing;

namespace scenarios
{
    namespace
    {
        // ------------------------------
        // 常用全局参数（文件内各函数直接使用，无需逐层传参）
        // 按线程隔离：每个会话的任务在自己的 worker 线程执行，多标签页并发时互不影响
        // ------------------------------

        // 脚本动作入口：识别、点击、OCR/YOLO 等能力统一从这里调用
        [[maybe_unused]] thread_local ScriptActions& actions = ScriptActions::instance();

        // 截图模板目录：opencv 模板路径统一用 screenshotPath + "xxx.png" 拼接
        [[maybe_unused]] thread_local const QString screenshotPath = AppPaths::instance().screenshotPath();

        constexpr ClickExclude commonExclude{0.2, 0.2, 0.2, 0.2};

        thread_local int currentBreakthroughTicket = -1;

        // 跨轮次状态：仅在单次任务运行的多次循环内保持，需要时在此追加，
        // 并同步在 resetKun28Status 中重置
    }

    // 重置跨轮次状态：任务结束/停止后由 TaskRunner 调用，下次启动任务重新走初始化流程
    void resetKun28Status()
    {
        currentBreakthroughTicket = -1;
    }

    // 获取当前「结界挑战券」拥有数量：优先 OCR 识别界面文本「已拥有: x」，
    // OCR 读取失败时切换 UiTextReader 内存读取，两者都失败返回 -1。
    int getBreakthroughTicket()
    {
        // 1) OCR 识别：兼容中英文冒号、冒号缺失及空格
        static const QRegularExpression ownedRe(QStringLiteral("已拥有\\s*[:：]?\\s*(\\d+)"));
        const QJsonArray ocrRecognizesData = actions.ocrRecognizes(
            QRectF(0, 0, 100, 100), ocr::Enhance::Upscale | ocr::Enhance::AutoInvert, 0.6);
        for (const QJsonValue& value : ocrRecognizesData)
        {
            const QString text = value.toObject()["text"].toString();
            const QRegularExpressionMatch match = ownedRe.match(text);
            if (!match.hasMatch())
            {
                continue;
            }
            const int tickets = match.captured(1).toInt();
            Logger::log(QString("OCR识别突破挑战券：%1（原始文本=[%2]）")
                        .arg(tickets).arg(text));
            return tickets;
        }

        Logger::log(QStringLiteral("OCR未识别到突破挑战券数量，切换内存读取"));

        // 2) 内存读取回退：界面文本形如「已拥有: 30」，优先取与「结界挑战券 /
        //    结界突破挑战券」同一内存区域（同一 UI 面板）的那条。
        UiTextReader& reader = UiTextReader::instance();
        if (!reader.bind(GameWindow::instance().currentPid()))
        {
            Logger::log(QStringLiteral("突破挑战券内存读取失败：无法打开游戏进程"));
            return -1;
        }

        auto findTicket = [&reader](int& out) -> bool
        {
            QVector<UiTextReader::Item> items;
            if (!reader.readAll(items)) return false;

            QSet<uint64_t> panelRegions;
            for (const UiTextReader::Item& item : items)
            {
                if (item.text.contains(QStringLiteral("结界挑战券"))
                    || item.text.contains(QStringLiteral("结界突破挑战券")))
                {
                    panelRegions.insert(item.regionBase);
                }
            }

            int fallback = -1;
            QString fallbackRaw;
            for (const UiTextReader::Item& item : items)
            {
                const QRegularExpressionMatch match = ownedRe.match(item.text);
                if (!match.hasMatch()) continue;

                const int value = match.captured(1).toInt();
                if (panelRegions.contains(item.regionBase))
                {
                    Logger::log(QString("内存读取突破挑战券：%1（原始文本=[%2]）")
                                .arg(value).arg(item.text));
                    out = value;
                    return true;
                }
                if (fallback < 0)
                {
                    fallback = value;
                    fallbackRaw = item.text;
                }
            }

            if (fallback >= 0)
            {
                // 没找到面板标记文本时退回第一条匹配「已拥有: x」的文本
                Logger::log(QString("内存读取突破挑战券(未匹配面板标记，取首个)：%1（原始文本=[%2]）")
                            .arg(fallback).arg(fallbackRaw));
                out = fallback;
                return true;
            }
            return false;
        };

        int tickets = -1;
        if (findTicket(tickets)) return tickets;

        // 记录缓存可能还停留在上一个界面：强制重扫一次再找
        if (reader.refresh() && findTicket(tickets)) return tickets;

        Logger::log(QStringLiteral("突破挑战券获取失败：OCR与内存均未识别到「已拥有: x」"));
        return -1;
    }

    // 等待战斗胜利、结算并领取探索奖励。
    // 开启满门票自动突破时，会在奖励页顺带读取突破挑战券数量。
    // 返回 false 表示等待超时或关键步骤失败，任务应终止。
    bool waitBattleResultAndClaimReward(const bool autoBreakthroughOnFullTickets)
    {
        //等待战斗结束
        if (!utils::retryUntilSuccess(15, 1000, [&]
        {
            return actions.opencvContains(screenshotPath + "battle-victory.png", 0.65, true);
        }))
        {
            Logger::log(QString("等待战斗结束超时 或 战斗失败"));
            return false;
        }
        Logger::log(QString("探索战斗胜利"));
        waitWithEventProcessing(700);
        if (actions.opencvRecognizesAndClick(screenshotPath + "battle-victory.png", 0.65, true, true).isEmpty())
        {
            Logger::log(QString("探索结算失败!"));
        }

        bool rewardClaimed = false;
        // 循环条件检查任务状态：点「停止」后立即中断等待
        for (int j = 0; j < 15 && TaskRunner::instance().isRunning(); ++j)
        {
            Logger::log(QString("等待领取探索奖励...(%1/%2)").arg(j + 1).arg(15));

            if (actions.ocrContainsText("点击屏幕继续", 0.70, QRectF(36.3, 89.0, 27.5, 11.0), ocr::Enhance::Upscale))
            {
                waitRandomWithEventProcessing(1500, 200);

                //更新突破门票数量
                if (autoBreakthroughOnFullTickets && actions.opencvContains(
                    screenshotPath + "breakthrough-ticket.png", 0.65, false))
                {
                    waitWithEventProcessing(500);
                    if (actions.opencvRecognizesAndClick(screenshotPath + "breakthrough-ticket.png", 0.65, true,
                                                         true).isEmpty())
                    {
                        Logger::log(QString("突破门票获取失败!"));
                        return false;
                    }
                    waitRandomWithEventProcessing(1000, 200);

                    // 获取突破挑战券数量：OCR 优先，失败时回退内存读取，均失败为 -1
                    currentBreakthroughTicket = getBreakthroughTicket();

                    waitRandomWithEventProcessing(1000, 200);

                    //取消点击
                    if (actions.clickInRoi(QRectF(37.0, 86.7, 61.3, 13.3), true).isEmpty())
                    {
                        Logger::log(QString("取消点击【结界挑战券】失败"));
                        return false;
                    }
                }

                waitRandomWithEventProcessing(2500, 200);

                //随机点击退出页面
                QString savePathReceiveRewards;

                // 随机生成 0 或 1
                if (QRandomGenerator::global()->bounded(2) == 0)
                {
                    savePathReceiveRewards = actions.clickInRoi(QRectF(5.9, 19.0, 11.1, 62.3), true);
                }
                else
                {
                    savePathReceiveRewards = actions.clickInRoi(QRectF(86.3, 19.6, 11.1, 62.3), true);
                }

                //点击奖励页面
                if (!savePathReceiveRewards.isEmpty())
                {
                    Logger::log(QString("退出【奖励页面】成功"));
                    rewardClaimed = true;
                    break;
                }
                else
                {
                    //这里不需要重试
                    Logger::log(QString("退出【奖励页面】失败"));
                }
            }
            waitWithEventProcessing(1000);
        }
        if (!rewardClaimed)
        {
            Logger::log(QString("等待探索完成超时"));
            return false;
        }
        return true;
    }

    enum class ChapterClickResult
    {
        Clicked,
        NotFound,
        SwipeFailed,
    };

    // 在探索章节列表中查找并点击目标章节，未找到时向下滑动列表继续查找。
    ChapterClickResult clickChapterInList(const QString& chapter)
    {
        for (int l = 0; l < 10; ++l)
        {
            if (!actions.ocrRecognizesAndClick(chapter, 0.55, true, QRectF(79.6, 21.5, 20.4, 58.9),
                                               ocr::Enhance::Upscale).isEmpty())
            {
                waitWithEventProcessing(3000);
                return ChapterClickResult::Clicked;
            }
            //向下滑动
            if (actions.swipeBetweenPoints(QPointF(91.0, 67.1), QPointF(93.2, 10.1),
                                           SETTING_CONFIG.getMouseControlMode(), 500).isEmpty())
            {
                Logger::log(QString("滑动失败"));
                return ChapterClickResult::SwipeFailed;
            }
            waitRandomWithEventProcessing(2500, 200);
        }
        Logger::log(QString("点击【%1】失败").arg(chapter));
        return ChapterClickResult::NotFound;
    }

    bool executeKun28()
    {
        Logger::log(QStringLiteral("开始执行困28"));

        // 每轮重新读取：任务运行期间在界面上改配置，下一轮即生效
        const QString configId = currentItem.id;
        const bool autoBreakthroughOnFullTickets =
            getSystemConfigValue(configId, "autoBreakthroughOnFullTickets", true).toBool(true);
        QString chapter = getSystemConfigValue(configId, "chapter", QStringLiteral("第二十八章")).toString().trimmed();
        if (chapter.isEmpty())
        {
            chapter = QStringLiteral("第二十八章");
        }
        Logger::log(QStringLiteral("自动探索运行配置: 章节=%1 满门票自动突破=%2")
                        .arg(chapter)
                        .arg(autoBreakthroughOnFullTickets));

        waitRandomWithEventProcessing(1000, 200);

        if (actions.ocrContainsText("主线", 0.55, QRectF(36.3, 89.0, 27.5, 11.0), ocr::Enhance::Upscale))
        {
            if (clickChapterInList(chapter) == ChapterClickResult::SwipeFailed)
            {
                return false;
            }
            waitRandomWithEventProcessing(3000, 300);
        }

        //点击探索
        if (!actions.opencvRecognizesAndClick(screenshotPath + "explore.png", 0.65, true, false, commonExclude).
                     isEmpty())
        {
            Logger::log(QString("点击【探索】"));
            waitRandomWithEventProcessing(3000, 300);
        }

        // 判断是否是锁定状态， 如果是则改为未锁定，没有则默认视为已锁定
        if (!actions.opencvRecognizesAndClick(screenshotPath + "super-lock.png", 0.65, false, false).isEmpty())
        {
            Logger::log(QString("阵容已锁定"));
        }

        waitRandomWithEventProcessing(1500, 200);

        int recognitionFailuresNum = 0;
        for (int i = 0; i < 30; ++i)
        {
            if (currentBreakthroughTicket >= 27 && autoBreakthroughOnFullTickets)
            {
                //直接退出进行突破清票
                if (actions.yoloRecognizesAndClick(0.60, true, "common-exit-yellow").isEmpty())
                {
                    Logger::log(QString("点击【返回】失败"));
                    return false;
                }
                waitRandomWithEventProcessing(1500, 200);
                if (actions.yoloRecognizesAndClick(0.60, true, "common-btn-yellow_confirm", commonExclude).isEmpty())
                {
                    Logger::log(QString("点击【确认】失败"));
                    return false;
                }
                //再次返回
                waitRandomWithEventProcessing(1500, 200);
                if (actions.yoloRecognizesAndClick(0.60, true, "common-exit-yellow").isEmpty())
                {
                    Logger::log(QString("点击【返回】失败"));
                    return false;
                }
                waitRandomWithEventProcessing(1500, 200);
                //点击结界突破
                if (actions.ocrRecognizesAndClick("结界突破", 0.55, true, QRectF(0.0, 0, 100, 100), ocr::Enhance::Upscale).
                            isEmpty())
                {
                    Logger::log(QString("点击【结界突破】失败"));
                    return false;
                }
                waitRandomWithEventProcessing(2000, 200);
                //执行结界突破
                for (int k = 0; k < 3; ++k)
                {
                    if (!executeBorderBreakthrough())
                    {
                        //正常来说不会因为没门票失败，肯定是其他原因
                        Logger::log(QString("困28方案中 执行【结界突破清票】失败"));
                        return false;
                    }
                    waitWithEventProcessing(1000);
                }

                //完成清票后 返回困28
                //直接按esc退出
                GameWindow::instance().postKey(VK_ESCAPE);
                waitRandomWithEventProcessing(1500, 200);

                //点击主线
                if (actions.ocrRecognizesAndClick("主线", 0.55, true, QRectF(79.6, 21.5, 20.4, 58.9),
                                                  ocr::Enhance::Upscale).isEmpty())
                {
                    Logger::log(QString("点击【主线】失败"));
                    return false;
                }

                waitRandomWithEventProcessing(1500, 200);

                if (clickChapterInList(chapter) == ChapterClickResult::SwipeFailed)
                {
                    return false;
                }

                waitRandomWithEventProcessing(1000, 200);

                //点击困难
                if (actions.ocrRecognizesAndClick("困难", 0.55, true, QRectF(4.8, 20.3, 26.3, 36.7),
                                                  ocr::Enhance::Upscale).isEmpty())
                {
                    Logger::log(QString("点击【困难】失败"));
                    return false;
                }

                waitRandomWithEventProcessing(1500, 200);

                //点击探索
                if (actions.opencvRecognizesAndClick(screenshotPath + "explore.png", 0.65, false, false, commonExclude).
                            isEmpty())
                {
                    Logger::log(QString("点击【探索】失败"));
                    return false;
                }

                waitRandomWithEventProcessing(1500, 200);

                //此处已经进入探索界面，重置战斗的i循环，门票归零
                i = 0;
                recognitionFailuresNum = 0;
                continue;
            }

            //进入战斗
            if (!actions.opencvRecognizesAndClick(screenshotPath + "explore-battle.png", 0.65, true, false,
                                                  commonExclude).isEmpty())
            {
                //普通战斗
                if (!waitBattleResultAndClaimReward(autoBreakthroughOnFullTickets))
                {
                    return false;
                }
                recognitionFailuresNum = 0;
            }
            else if (!actions.opencvRecognizesAndClick(screenshotPath + "explore-battle-boss.png", 0.65, true, false,
                                                       commonExclude).isEmpty())
            {
                Logger::log(QString("进入BOSS战斗"));
                //boss战斗
                if (!waitBattleResultAndClaimReward(autoBreakthroughOnFullTickets))
                {
                    return false;
                }
                waitWithEventProcessing(1000);
                //直接break退出战斗循环
                break;
            }
            else
            {
                recognitionFailuresNum++;
                //找不到则向右滑动
                if (actions.swipeBetweenPoints(
                        QRectF(78.9, 27.6, 10.0, 16.0),   // 起点 ROI：x/y/宽/高（百分比）
                        QRectF(25.9, 37.6, 10.0, 16.0),   // 终点 ROI：x/y/宽/高（百分比）
                        SETTING_CONFIG.getMouseControlMode(), 500).isEmpty())
                {
                    Logger::log(QString("滑动失败"));
                    return false;
                }
            }
            if (recognitionFailuresNum > 2)
            {
                Logger::log(QString("超出【探索战斗UI】识别失败阈值，困28方案已完成"));
                return true;
            }
            waitRandomWithEventProcessing(1500, 200);
        }

        waitRandomWithEventProcessing(2000, 200);

        Logger::log(QString("领取探索宝箱"));

        //boss战斗结束后可能会有宝箱，需要都点1次
        auto detections = actions.opencvFindAll(screenshotPath + "explore-treasure-chest.png", 0.65, true);
        for (const auto& det : detections)
        {
            GameWindow::instance().clickInWindow(det.center);
            waitRandomWithEventProcessing(1500, 200);
            //识别是否有“获得奖励”，有就点没有不用管
            if (!actions.ocrRecognizesAndClick("获得奖励", 0.55, true, QRectF(15.6, 10.4, 67.2, 72.4),
                                               ocr::Enhance::Upscale).isEmpty())
            {
                Logger::log(QString("点击【获得奖励】"));
                waitRandomWithEventProcessing(1500, 200);
            }
        }

        waitWithEventProcessing(5000);

        Logger::log(QStringLiteral("自动探索方案已完成"));
        return true;
    }

    // 注册为系统方案：TaskRunner 按注册表调度（注册方式见 ScenarioRegistry.h）
    REGISTER_SCENARIO("SYSTEM_KUN_28", executeKun28, resetKun28Status, false)
} // namespace scenarios
