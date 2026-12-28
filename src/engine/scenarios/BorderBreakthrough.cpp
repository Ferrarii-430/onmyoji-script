#include "src/engine/scenarios/BorderBreakthrough.h"
#include "src/engine/scenarios/ScenarioRegistry.h"

#include <windows.h>
#include <QDebug>
#include <QJsonObject>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSet>
#include <QString>
#include <vector>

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
        // 结界正常为 3x3 共 9 个框
        constexpr int kRealmBoxCount = 9;
        // 结界突破门票上限（界面顶部显示的「29/30」里的 30）
        constexpr int kTicketMax = 30;
        // 投4策略固定对下标 1/3/5/7 的结界投降以保留当前等级
        constexpr int kSurrenderIndices[] = {1, 3, 5, 7};

        // 随机点击结界框内的可点区域（避开左侧守备阵容区域与四周边框）
        void clickRealmBox(const Detection& det)
        {
            const cv::Rect& matchRect = det.bbox;
            const std::vector<cv::Rect> excludes = {
                vision::widthExcludeRect(matchRect, 0.0, 0.4), // 左侧 40%
                vision::heightExcludeRect(matchRect, 0.0, 0.1), // 上边框 10%
                vision::heightExcludeRect(matchRect, 0.9, 1.0), // 下边框 10%
                vision::widthExcludeRect(matchRect, 0.9, 1.0), // 右侧 10%
            };
            GameWindow::instance().clickInWindow(
                vision::randomPointInRectExcludeAreas(matchRect, excludes, 5));
        }

        // 点击结界框并点击“进攻”，返回 false 表示未找到可按下的进攻按钮
        bool openRealmAndAttack(const Detection& det)
        {
            //判断是否可以点击结界框
            bool hasRealmRaid = false;
            for (int i = 0; i < 8; ++i)
            {
                waitWithEventProcessing(1000);
                Logger::log(QString("等待点击结界框...(%1/8)").arg(i + 1));
                if (ScriptActions::instance().yoloContainsLabels(0.5, {"realm_raid-realm-normal", "realm_raid-realm-penetrated"}, false))
                {
                    waitWithEventProcessing(500);
                    hasRealmRaid = true;
                    break;
                }
            }
            if (!hasRealmRaid)
            {
                Logger::log(QString("无法识别到【结界框】，任务停止"));
                return false;
            }
            clickRealmBox(det);
            waitWithEventProcessing(2000);

            Logger::log(QString("开始点击进攻"));
            if (ScriptActions::instance()
                .ocrRecognizesAndClick("进攻", 0.55, true, QRectF(10.0, 17.2, 81.0, 82.8), ocr::Enhance::Upscale)
                .isEmpty())
            {
                Logger::log(QString("找不到可按下的攻击按钮"));
                return false;
            }
            return true;
        }

        // 投4用：等待进入战斗后 ESC+回车 立即投降，并点击“失败”结算
        // 循环条件检查任务状态：点「停止」后立即中断等待，而非傻等满全部轮询
        bool surrenderBattle()
        {
            const QString screenshotPath = AppPaths::instance().screenshotPath();
            constexpr int kEnterBattleAttempts = 18; // 18次 * 1秒 = 18秒
            for (int attempts = 0; attempts < kEnterBattleAttempts && TaskRunner::instance().isRunning(); ++attempts)
            {
                waitWithEventProcessing(1000);

                if (ScriptActions::instance().yoloContainsLabels(0.5, {"common-exit-battle", "common-chat", "battle-auto"}, false))
                {
                    Logger::log(QString("准备退出战斗"));
                    waitWithEventProcessing(1000);

                    GameWindow::instance().postKey(VK_ESCAPE);
                    waitRandomWithEventProcessing(300, 100);
                    GameWindow::instance().postKey(VK_RETURN);

                    Logger::log(QString("识别失败并点击"));
                    bool isEnd = false;
                    for (int i = 0; i < 4; ++i)
                    {
                        waitWithEventProcessing(2000);
                        if (ScriptActions::instance().opencvContains(screenshotPath + "battle-failure.png", 0.65, true))
                        {
                            isEnd = true;
                            break;
                        }
                    }
                    if (!isEnd)
                    {
                        Logger::log(QString("未识别到【失败】，结束任务"));
                        return false;
                    }
                    waitWithEventProcessing(2000);

                    if (ScriptActions::instance().opencvRecognizesAndClick(
                        screenshotPath + "battle-failure.png", 0.65, true, true).isEmpty())
                    {
                        Logger::log(QString("无法点击【失败】"));
                        return false;
                    }

                    waitRandomWithEventProcessing(2500, 200);

                    return true;
                }
            }
            Logger::log(QString(TaskRunner::instance().isRunning()
                                    ? "等待进入战斗超时，结束任务"
                                    : "任务已停止，中止结界突破流程"));
            return false;
        }

        // 清票用：等待战斗结束并点击结算框（含 3/6/9 次连胜的额外奖励确认）
        // 循环条件检查任务状态：点「停止」后立即中断等待，而非傻等满全部轮询
        bool waitForBattleEnd()
        {
            constexpr int kBattleEndAttempts = 90; // 90次 * 2秒 = 3分钟
            const QString screenshotPath = AppPaths::instance().screenshotPath();
            bool rewardClaimed = false;
            for (int attempts = 0; attempts < kBattleEndAttempts && TaskRunner::instance().isRunning(); ++attempts)
            {
                waitWithEventProcessing(2000);

                if (ScriptActions::instance().ocrContainsText("点击屏幕继续", 0.70, QRectF(36.3, 89.0, 27.5, 11.0),
                                                              ocr::Enhance::Upscale))
                {
                    Logger::log(QString("突破战斗结算：胜利"));
                    waitRandomWithEventProcessing(3000, 200);

                    bool hasBattleEnd = false;
                    for (int i = 0; i < 5; ++i)
                    {
                        if (!ScriptActions::instance()
                             .opencvRecognizesAndClick(screenshotPath + "battle_end.png", 0.65, true, true)
                             .isEmpty())
                        {
                            rewardClaimed = true;
                            hasBattleEnd = true;
                            break;
                        }
                        waitWithEventProcessing(1000);
                    }

                    if (!hasBattleEnd)
                    {
                        //随机点击退出页面
                        QString savePathReceiveRewards;

                        // 随机生成 0 或 1
                        if (QRandomGenerator::global()->bounded(2) == 0)
                        {
                            savePathReceiveRewards = ScriptActions::instance().clickInRoi(
                                QRectF(5.9, 19.0, 11.1, 62.3), true);
                        }
                        else
                        {
                            savePathReceiveRewards = ScriptActions::instance().clickInRoi(
                                QRectF(86.3, 19.6, 11.1, 62.3), true);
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
                    else
                    {
                        break;
                    }
                }

                waitWithEventProcessing(3000);

                if (attempts % 2 == 0 && ScriptActions::instance().opencvContains(
                    screenshotPath + "battle-failure.png", 0.65, true))
                {
                    Logger::log(QString("突破战斗失败，任务结束"));
                    return false;
                }

                Logger::log(QString("等待战斗结束...(%1/%2)").arg(attempts + 1).arg(90));
            }

            waitWithEventProcessing(6000);
            // 3/6/9 次连胜可能出现额外奖励，需要再次确认结算
            if (!ScriptActions::instance()
                 .opencvRecognizesAndClick(screenshotPath + "battle_end.png", 0.65, true, true)
                 .isEmpty())
            {
                Logger::log(QString("领取突破3/6/9次奖励"));
                waitWithEventProcessing(3000);
            }

            if (!rewardClaimed)
            {
                Logger::log(QString(TaskRunner::instance().isRunning()
                                        ? "等待战斗结算超时，结束任务"
                                        : "任务已停止，中止结界突破流程"));
                return false;
            }
            return true;
        }

        // 从内存读取当前门票数量：界面顶部的 UI 文本形如「29/30」，分母 30 为门票上限。
        // 用 UiTextReader 扫描界面文本（与斗技荣誉值同一条读取链路，走 ntdll 不经过 OCR）。
        // 一次性读取：缓存命中毫秒级返回；没找到就强制重扫一次再找。失败返回 -1。
        int getNumberOfTicketsFromMemory()
        {
            UiTextReader& reader = UiTextReader::instance();
            if (!reader.bind(GameWindow::instance().currentPid()))
            {
                Logger::log(QStringLiteral("门票读取失败：无法打开游戏进程"));
                return -1;
            }

            // 文本里提取「分子/分母」，分母等于门票上限 30 的即为候选（排除更长数字串的误匹配）。
            // 注意界面上可能有别的「x/30」（实测皮肤图鉴也显示 29/30，位于另一个 UI 面板的内存区域），
            // 因此优先取与「突破进度/突破记录/防守记录/攻破记录」同一内存区域（同一面板）的那条。
            static const QRegularExpression ticketRe(
                QStringLiteral("(?:^|[^0-9])([0-9]{1,3})\\s*/\\s*([0-9]{1,3})(?![0-9])"));
            auto findTickets = [&reader](int& out) -> bool
            {
                QVector<UiTextReader::Item> items;
                if (!reader.readAll(items)) return false;

                QSet<uint64_t> panelRegions;
                for (const UiTextReader::Item& item : items)
                {
                    if (item.text.contains(QStringLiteral("突破进度"))
                        || item.text.contains(QStringLiteral("突破记录"))
                        || item.text.contains(QStringLiteral("防守记录"))
                        || item.text.contains(QStringLiteral("攻破记录")))
                    {
                        panelRegions.insert(item.regionBase);
                    }
                }

                int fallback = -1;
                QString fallbackRaw;
                for (const UiTextReader::Item& item : items)
                {
                    const QRegularExpressionMatch match = ticketRe.match(item.text);
                    if (!match.hasMatch()) continue;

                    const int current = match.captured(1).toInt();
                    const int maxValue = match.captured(2).toInt();
                    if (maxValue != kTicketMax) continue;
                    if (current < 0 || current > maxValue) continue;

                    if (panelRegions.contains(item.regionBase))
                    {
                        Logger::log(QString("读取到门票数据: %1").arg(item.text));
                        out = current;
                        return true;
                    }
                    if (fallback < 0)
                    {
                        fallback = current;
                        fallbackRaw = item.text;
                    }
                }

                if (fallback >= 0)
                {
                    // 没找到面板标记文本时退回第一个分母为 30 的分数
                    Logger::log(QString("读取到门票数据(未匹配面板标记，取首个): %1").arg(fallbackRaw));
                    out = fallback;
                    return true;
                }
                return false;
            };

            int tickets = -1;
            if (findTickets(tickets)) return tickets;

            // 记录缓存可能还停留在上一个界面：强制重扫一次再找
            if (reader.refresh() && findTickets(tickets)) return tickets;

            Logger::log(QStringLiteral("门票读取失败：未找到 x/%1 文本").arg(kTicketMax));
            return -1;
        }
    } // namespace

    int getNumberOfTickets()
    {
        ScriptActions& actions = ScriptActions::instance();
        QJsonArray ticketsData = actions.ocrRecognizes(QRectF(88.8, 0.0, 11.2, 8.9), ocr::Enhance::Upscale);

        // OCR 解析：空结果 / 数字解析失败都记为 -1
        int ocrTickets = -1;
        if (ticketsData.isEmpty())
        {
            qWarning() << "门票检测异常：" << ticketsData;
            Logger::log(QString("门票检测异常"));
        }
        else
        {
            //正常来说只会有一个文字。at() 是 const 版本，越界返回 Undefined 而非触发
            // Q_ASSERT_X 直接 abort（已通过上面的 isEmpty() 校验，这里双重保险）
            const QJsonObject item = ticketsData.at(0).toObject();
            const QString text = item["text"].toString();
            const QString tickets = text.split("/").value(0);
            bool ok = false;
            const int parsed = tickets.toInt(&ok);
            if (ok)
            {
                ocrTickets = parsed;
            }
            else
            {
                Logger::log(QString("门票OCR解析失败，原始文本=[%1]").arg(text));
            }
        }

        // OCR 读到正数直接返回；OCR 失败或读到 0 时，用内存里的「x/30」文本再验证一遍
        if (ocrTickets > 0)
        {
            return ocrTickets;
        }

        const int memoryTickets = getNumberOfTicketsFromMemory();
        if (memoryTickets >= 0)
        {
            Logger::log(QString("读取到门票数量数据: %1（OCR=%2）")
                        .arg(memoryTickets)
                        .arg(ocrTickets < 0 ? QStringLiteral("失败") : QString::number(ocrTickets)));
            return memoryTickets;
        }

        Logger::log(QStringLiteral("门票读取失败，按 OCR 结果处理"));
        return ocrTickets < 0 ? 0 : ocrTickets;
    }

    bool executeBorderBreakthrough()
    {
        ScriptActions& actions = ScriptActions::instance();
        Logger::log(QString("开始执行结界突破"));

        const QString configId = currentItem.id;
        const bool retentionLevel = getSystemConfigValue(configId, "retentionLevel", true).toBool(true);
        Logger::log(QString("结界突破运行配置: 保留当前等级=%1").arg(retentionLevel));

        // 识别当前界面状态
        std::vector<Detection> detections = actions.yoloRecognizes(0.5);

        if (detections.empty())
        {
            Logger::log(QString("识别失败，无法继续执行"));
            return false;
        }

        const bool hasPenetrated = ScriptActions::hasDetectionWithLabel(detections, "realm_raid-realm-penetrated");
        const bool hasNormal = ScriptActions::hasDetectionWithLabel(detections, "realm_raid-realm-normal");
        if (!hasPenetrated && !hasNormal)
        {
            Logger::log(QString("当前不在结界突破场景，无法继续执行"));
            return false;
        }

        // 存在已挑战结界时执行一次刷新，刷新后重新识别界面（游戏机制决定刷新只需一次）
        if (hasPenetrated)
        {
            Logger::log(QString("检测到已挑战结界，执行刷新"));
            if (actions.clickDetectionByLabel("common-btn-yellow_confirm", 0.5, false))
            {
                waitWithEventProcessing(2000); // 等待刷新确认界面出现

                if (!actions.clickDetectionByLabel("common-btn-yellow_confirm", 0.5, false))
                {
                    Logger::log(QString("未找到确认刷新按钮"));
                    return false;
                }
                Logger::log(QString("刷新成功"));
                waitWithEventProcessing(2000); // 等待刷新完成

                // 刷新后重新识别，此时会进入投4逻辑
                detections = actions.yoloRecognizes(0.5);
                if (detections.empty())
                {
                    Logger::log(QString("刷新后识别失败，无法继续执行"));
                    return false;
                }
            }
            else
            {
                Logger::log(QString("未找到刷新按钮，跳过刷新直接挑战"));
                // return false;
            }
        }

        // 查看门票数量
        int tickets = getNumberOfTickets();
        Logger::log("门票剩余:" + std::to_string(tickets));
        if (tickets == 0)
        {
            // 门票耗尽属正常结束，继续循环等待门票恢复
            return true;
        }

        // 收集可挑战的结界框
        std::vector<Detection> vec;
        for (const auto& det : detections)
        {
            if (comparesEqual(det.className, "realm_raid-realm-normal"))
            {
                vec.push_back(det);
            }
        }

        // 投4：保留等级，对固定下标的结界投降
        if (retentionLevel)
        {
            Logger::log(QString("结界突破-等级保留-开始进行投4"));
            if (static_cast<int>(vec.size()) < kRealmBoxCount)
            {
                Logger::log(QString("可挑战结界数量异常: %1，结束任务").arg(vec.size()));
                return false;
            }
            for (int index : kSurrenderIndices)
            {
                if (!openRealmAndAttack(vec[index]) || !surrenderBattle())
                {
                    return false;
                }
            }
        }

        waitWithEventProcessing(5000);

        Logger::log(QString("结界突破-开始进行清票操作"));
        for (const auto& index : vec)
        {
            // 查看门票数量
            tickets = getNumberOfTickets();
            Logger::log("门票剩余:" + std::to_string(tickets));
            if (tickets == 0)
            {
                // 门票耗尽属正常结束，继续循环等待门票恢复
                return true;
            }

            waitWithEventProcessing(500);
            if (!openRealmAndAttack(index))
            {
                // 可能是上一次战斗的奖励画面未关闭导致找不到进攻按钮，先领取遗留奖励再重试
                Logger::log(QString("进攻失败，尝试领取遗留奖励后重试"));
                if (!waitForBattleEnd())
                {
                    return false;
                }
                // 领完遗留奖励后重新打当前框，避免丢失这一次战斗次数
                if (!openRealmAndAttack(index) || !waitForBattleEnd())
                {
                    return false;
                }
            }
            else if (!waitForBattleEnd())
            {
                return false;
            }
        }

        Logger::log(QString("结界突破执行完成"));
        return true;
    }

    // 注册为系统方案：TaskRunner 按注册表调度（注册方式见 ScenarioRegistry.h）
    REGISTER_SCENARIO("SYSTEM_BORDER_BREAKTHROUGH", executeBorderBreakthrough, nullptr, false)
} // namespace scenarios
