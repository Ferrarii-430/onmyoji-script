#include "src/utils/SoulPresetSwitcher.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QRectF>
#include <QString>

#include <climits>
#include <cstdlib>

#include "src/core/AppPaths.h"
#include "src/core/EventLoopUtils.h"
#include "src/core/Logger.h"
#include "src/core/SettingManager.h"
#include "src/engine/ScriptActions.h"
#include "src/game/GameWindow.h"
#include "src/utils/ScenarioHelpers.h"

using core::waitWithEventProcessing;
using core::waitRandomWithEventProcessing;

namespace utils {

bool SoulPresetSwitcher::switchSoulPreset(const QString& schemeName, const QString& lineupName)
{
    ScriptActions& actions = ScriptActions::instance();

    //点击预设
    if (actions.ocrRecognizesAndClick("预设", 0.55, true, QRectF(25.3, 8.0, 8.9, 10.4), ocr::Enhance::Upscale).
                isEmpty())
    {
        Logger::log(QString("点击【预设】失败"));
        return false;
    }

    waitRandomWithEventProcessing(2000, 200);

    //滑动到分组列表顶部
    OcrTextTracker groupTopTracker;
    for (int i = 0; i < 10; ++i)
    {
        QJsonArray groupData = actions.ocrRecognizes(QRectF(84.7, 13.7, 12.5, 72.5), ocr::Enhance::Upscale);

        //文本内容与上次一致（忽略 box/score 波动），说明滑动未改变列表内容，已到顶部，结束循环
        if (groupTopTracker.unchangedSinceLast(groupData))
        {
            Logger::log(QString("分组列表别结果与上次一致，已滑动到顶部"));
            break;
        }

        //向上滑动
        if (actions.swipeBetweenPoints(QPointF(91.5, 27.5), QPointF(91.1, 67.8),
                                       SETTING_CONFIG.getMouseControlMode(), 500).isEmpty())
        {
            Logger::log(QString("滑动失败"));
            return false;
        }
        //等列表滚动动画结束再识别，否则可能读到滑动前的旧画面
        waitRandomWithEventProcessing(2000, 200);
    }

    //寻找目标分组列表
    bool foundGrouping = false;
    OcrTextTracker groupingTracker;
    for (int i = 0; i < 10; ++i)
    {
        QJsonArray groupingData = actions.ocrRecognizes(QRectF(84.7, 13.7, 12.5, 72.5), ocr::Enhance::Upscale);

        //文本内容与上次一致（忽略 box/score 波动），说明滑动未改变列表内容，已到底部，结束循环
        if (groupingTracker.unchangedSinceLast(groupingData))
        {
            Logger::log(QString("分组列表识别结果与上次一致，已滑动到底部"));
            break;
        }

        for (const QJsonValue& val : groupingData)
        {
            const QJsonObject item = val.toObject();
            if (item["text"].toString() == schemeName)
            {
                const cv::Rect rect = boxToRect(item["box"].toArray());
                if (rect.width > 0 && rect.height > 0)
                {
                    GameWindow::instance().clickInWindow(makeClickPoint(rect, true));
                    foundGrouping = true;
                    Logger::log(QString("已点击分组: %1").arg(schemeName));
                }
                break;
            }
        }

        //向下滑动
        if (actions.swipeBetweenPoints(QPointF(91.1, 67.8), QPointF(91.5, 27.5),
                                       SETTING_CONFIG.getMouseControlMode(), 500).isEmpty())
        {
            Logger::log(QString("滑动失败"));
            return false;
        }
        waitRandomWithEventProcessing(2000, 200);

        if (foundGrouping)
        {
            //找到数据结束循环
            break;
        }
    }
    if (!foundGrouping)
    {
        Logger::log(QString("未找到分组: %1").arg(schemeName));
        return false;
    }

    waitWithEventProcessing(1500);

    //先回到列表顶部，避免目标预设在上方时漏检
    OcrTextTracker presetTopTracker;
    for (int i = 0; i < 10; ++i)
    {
        QJsonArray presetData = actions.ocrRecognizes(QRectF(40, 20.3, 28.4, 59.7), ocr::Enhance::Upscale);

        //文本内容与上次一致（忽略 box/score 波动），说明滑动未改变列表内容，已到顶部，结束循环
        if (presetTopTracker.unchangedSinceLast(presetData))
        {
            Logger::log(QString("预设列表识别结果与上次一致，已滑动到顶部"));
            break;
        }

        //向上滑动
        if (actions.swipeBetweenPoints(QPointF(58, 21), QPointF(58, 63),SETTING_CONFIG.getMouseControlMode(),
                                       500).isEmpty())
        {
            Logger::log(QString("滑动失败"));
            return false;
        }
        //等列表滚动动画结束再识别，否则可能读到滑动前的旧画面
        waitRandomWithEventProcessing(2000, 200);
    }

    //识别队伍预设名称，记录目标预设的 box
    bool foundPresets = false;
    QJsonArray targetPresetBox; // {"box":[[47,120],[77,120],[77,136],[47,136]]}
    OcrTextTracker presetSearchTracker;
    for (int i = 0; i < 10; ++i)
    {
        QJsonArray presetData = actions.ocrRecognizes(QRectF(40, 20.3, 28.4, 59.7), ocr::Enhance::Upscale);
        qDebug() << "presetData:" << presetData;

        //文本内容与上次一致（忽略 box/score 波动），说明滑动未改变列表内容，已到底部，结束循环
        if (presetSearchTracker.unchangedSinceLast(presetData))
        {
            Logger::log(QString("预设列表识别结果与上次一致，已滑动到底部"));
            break;
        }

        for (const QJsonValue& val : presetData)
        {
            const QJsonObject item = val.toObject();
            if (item["text"].toString() == lineupName)
            {
                targetPresetBox = item["box"].toArray();
                break;
            }
        }

        if (targetPresetBox.size() > 1)
        {
            Logger::log(QString("找到预设阵容: %1").arg(lineupName));
            foundPresets = true;
            break;
        }

        //向下滑动
        if (actions.swipeBetweenPoints(QPointF(58, 63), QPointF(58, 21),SETTING_CONFIG.getMouseControlMode(),
                                       500).isEmpty())
        {
            Logger::log(QString("滑动失败"));
            return false;
        }
        waitRandomWithEventProcessing(2000, 200);
    }
    if (!foundPresets)
    {
        Logger::log(QString("未找到预设: %1").arg(lineupName));
        return false;
    }

    const cv::Rect presetRect = boxToRect(targetPresetBox);
    if (presetRect.width <= 0 || presetRect.height <= 0)
    {
        Logger::log(QString("预设阵容 box 解析失败: %1").arg(lineupName));
        return false;
    }

    // 识别所有预设队伍切换按钮
    const QString screenshotPath = AppPaths::instance().screenshotPath();
    auto detections = actions.opencvFindAll(screenshotPath + "switch-soul.png", 0.6, false);
    if (detections.empty())
    {
        Logger::log(QString("未找到预设队伍切换按钮"));
        return false;
    }

    // 在 detections 中找出 Y 轴最接近预设 box 中心的项并点击
    const int targetY = presetRect.y + presetRect.height / 2;
    const OpenCvMatch* best = nullptr;
    int minDY = INT_MAX;
    for (const auto& det : detections)
    {
        const int dy = std::abs(det.center.y - targetY);
        if (dy < minDY)
        {
            minDY = dy;
            best = &det;
        }
    }
    if (best)
    {
        GameWindow::instance().clickInWindow(makeClickPoint(best->rect, false));
        Logger::log(QString("点击预设队伍切换: score=%1 位置(%2,%3) 目标Y=%4 偏差=%5")
                    .arg(best->score, 0, 'f', 2).arg(best->center.x).arg(best->center.y)
                    .arg(targetY).arg(minDY));
    }

    waitRandomWithEventProcessing(2000, 200);

    //点击确认切换御魂
    if (actions.yoloContainsLabels(0.60, {"common-popup-confirm"}, false))
    {
        if (actions.yoloRecognizesAndClick(0.80, false, "common-btn-yellow_confirm").isEmpty())
        {
            Logger::log(QString("无法识别到【确定】按钮"));
            return false;
        }
    }

    waitRandomWithEventProcessing(2000, 200);

    // 点击返回
    if (actions.yoloRecognizesAndClick(0.60, false, "common-exit-yellow").isEmpty())
    {
        Logger::log(QString("无法识别到【黄色返回】按钮"));
        return false;
    }

    waitRandomWithEventProcessing(2000, 200);

    return true;
}

} // namespace utils
