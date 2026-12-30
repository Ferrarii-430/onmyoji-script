//
// Created by CZY on 2026/10/17.
//
#include "SixGates.h"

#include "ScenarioRegistry.h"

#include "src/utils/ScenarioHelpers.h"

#include <QJsonObject>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <QElapsedTimer>
#include <QHash>
#include <QThread>
#include <algorithm>

#include "src/core/AppPaths.h"
#include "src/core/EventLoopUtils.h"
#include "src/core/Logger.h"
#include "src/core/ProfileStore.h"
#include "src/core/SettingManager.h"
#include "src/engine/ScriptActions.h"
#include "src/engine/TaskRunner.h"
#include "src/game/GameWindow.h"
#include "src/game/UiTextReader.h"
#include "src/game/capture/CaptureService.h"
#include "src/game/capture/Dx11CaptureShared.h"

using core::waitWithEventProcessing;
using core::waitRandomWithEventProcessing;

namespace scenarios
{
    // 跨轮次状态示例：仅在单次任务运行的多次循环内保持的标记，
    // 需要更多跨轮次状态时在此追加，并同步在 resetSixGatesStatus 中重置
    thread_local bool sixGates_isRoundInitialized = false;
    thread_local int skillLevel = 0; //技能等级
    thread_local int roundNum = 0; //当前回合数
    thread_local int ROUND_TOTAL = 20; //总回合数
    static thread_local bool isLock = false; //是否锁定，仅本文件内使用
    constexpr ClickExclude commonExclude{0.2, 0.2, 0.2, 0.2};

    // 六道之门内部共享实例：本文件内所有处理方法统一复用
    static thread_local ScriptActions& actions = ScriptActions::instance();

    // 截图目录必须在 QCoreApplication 创建后再取：文件级静态初始化时 applicationDirPath()
    // 还是空串，拼出来的路径无效，OpenCV 会报「无法加载图片」，所以用函数在调用时取值
    static QString screenshotPath()
    {
        return AppPaths::instance().screenshotPath();
    }

    // 重置跨轮次状态：任务结束/停止后由 TaskRunner 调用，下次启动任务重新走初始化流程
    void resetSixGatesStatus()
    {
        sixGates_isRoundInitialized = false;
        skillLevel = 0;
        roundNum = 0;
        isLock = false;
    }

    namespace
    {
        // 六道之门地图场景
        enum class SixGatesScene
        {
            None,
            Mystery,
            Chaos,
            Fighting,
            Rest,
            HeartIsland
        };

        struct SceneTemplate
        {
            SixGatesScene scene;
            const char* fileName;
            const char* sceneName;
        };

        // 数组顺序即进入优先级：神秘 > 混沌 > 鏖战 > 宁息 > 心之岛
        constexpr SceneTemplate kSceneTemplates[] = {
            {SixGatesScene::Mystery, "six-gates-mystery.png", "神秘"},
            {SixGatesScene::Chaos, "six-gates-chaos.png", "混沌"},
            {SixGatesScene::Fighting, "six-gates-fighting.png", "鏖战"},
            {SixGatesScene::Rest, "six-gates-rest.png", "宁息"},
            {SixGatesScene::HeartIsland, "six-gates-heart-island.png", "心之岛"},
        };

        constexpr double kSceneMatchThreshold = 0.60;

        // 内存读取浮岛兜底（定义在 readFloatingIslands 之后，避免前置依赖）
        SixGatesScene detectSixGatesSceneByMemory();

        // 按优先级依次匹配场景模板，命中后点击匹配框中心（关闭随机点击），返回该场景
        SixGatesScene detectSixGatesScene()
        {
            //默认等3s
            waitWithEventProcessing(3000);
            for (const SceneTemplate& templ : kSceneTemplates)
            {
                const std::vector<OpenCvMatch> matches =
                    actions.opencvFindAll(screenshotPath() + templ.fileName, kSceneMatchThreshold, true);
                if (matches.empty())
                {
                    continue;
                }

                // opencvFindAll 按分数降序返回，取最优匹配；点击匹配框最下侧（y 取底边，x 在框内随机），
                // y 再向下偏移截图高度的 3%
                const OpenCvMatch& best = matches.front();
                const int clickX = best.rect.x
                    + QRandomGenerator::global()->bounded(std::max(1, best.rect.width));
                const int offsetY = GameWindow::instance().lastCaptureSize().height * 3 / 100;
                const int clickY = best.rect.y + best.rect.height - 1 + offsetY;
                GameWindow::instance().clickInWindow(cv::Point(clickX, clickY));
                // 等待场景加载完成后再返回，继续执行对应场景的处理步骤
                Logger::log(QString("识别到六道之门场景: %1，已点击匹配框最下侧 (%2,%3)")
                            .arg(templ.sceneName).arg(clickX).arg(clickY));
                waitRandomWithEventProcessing(2000, 200);
                return templ.scene;
            }

            // OpenCV 模板全部未命中：改用内存读取当前浮动岛（共享内存按需扫描），
            // 内存读取也失败则返回 None（调用方按 false 处理）
            Logger::log(QStringLiteral("OpenCV 未识别到六道之门场景，改为读取浮岛数据"));
            return detectSixGatesSceneByMemory();
        }

        // 各场景处理逻辑留空，待补充
        // 神秘场景处理（优先级 1，识别到 six-gates-mystery.png 时进入）
        bool handleMysteryScene()
        {
            waitWithEventProcessing(2500);
            //1.背包仿造
            if (actions.ocrContainsText("背包仿造", 0.60, QRectF(59.5, 0, 40.5, 100), ocr::Enhance::Upscale))
            {
                Logger::log(QString("进入【背包仿造】"));
                //直接退出
                if (skillLevel >= 5)
                {
                    Logger::log(QString("技能已满级，退出仿造"));
                    //点击返回
                    if (actions.yoloRecognizesAndClick(0.50, true, "common-exit-blue").isEmpty())
                    {
                        Logger::log(QString("点击【返回】失败"));
                        return false;
                    }

                    waitRandomWithEventProcessing(1200, 200);

                    //有确定就点一下，没有则不用管
                    if (!actions.yoloRecognizesAndClick(0.55, false, "common-btn-yellow_confirm").isEmpty())
                    {
                        Logger::log(QString("点击【确定】"));
                    }

                    waitRandomWithEventProcessing(1200, 200);
                    return true;
                }

                //点击柔风抱暖进行仿造
                if (actions.opencvRecognizesAndClick(screenshotPath() + "six-gates-fighting-skill.png", 0.55, true,
                                                     true, commonExclude).isEmpty())
                {
                    Logger::log(QString("点击【柔风抱暖】失败"));
                    return false;
                }

                waitRandomWithEventProcessing(1200, 200);

                //确定是否是柔风抱暖
                if (!actions.ocrContainsText("柔风抱暖", 0.60, QRectF(0, 0, 100, 100), ocr::Enhance::Upscale))
                {
                    //找不到则取消选择 直接退出
                    //点击返回
                    if (actions.yoloRecognizesAndClick(0.50, true, "common-exit-blue").isEmpty())
                    {
                        Logger::log(QString("点击【返回】失败"));
                        return false;
                    }

                    waitRandomWithEventProcessing(1200, 200);

                    //有确定就点一下，没有则不用管
                    if (actions.yoloRecognizesAndClick(0.50, true, "common-btn-yellow_confirm").isEmpty())
                    {
                        Logger::log(QString("点击【确定】"));
                    }

                    waitRandomWithEventProcessing(1200, 200);
                }

                //点击仿造
                if (actions.opencvRecognizesAndClick(screenshotPath() + "six-gates-imitation.png", 0.55, true, true, commonExclude).
                            isEmpty())
                {
                    Logger::log(QString("点击【仿造】失败"));
                    return false;
                }

                waitRandomWithEventProcessing(1200, 200);

                if (!actions.yoloRecognizesAndClick(0.50, true, "common-btn-yellow_confirm").isEmpty())
                {
                    Logger::log(QString("点击【确定】"));
                }

                waitRandomWithEventProcessing(2000, 200);

                if (!actions.ocrContainsText("仿造成功", 0.55, QRectF(0, 0, 100, 100), ocr::Enhance::Upscale))
                {
                    Logger::log(QString("识别【仿造成功】失败"));
                    return false;
                }

                waitRandomWithEventProcessing(1000, 200);

                if (actions.clickInRoi(QRectF(81.3, 22.1, 16.3, 58.8), false).isEmpty())
                {
                    Logger::log(QString("roi点击失败"));
                    return false;
                }

                waitWithEventProcessing(2000);
                skillLevel++;
                return true;
            }

            //2. 技能转换
            if (actions.ocrContainsSubText("技能转换", 0.55, QRectF(60.9, 0.0, 39.1, 23.2), ocr::Enhance::Upscale))
            {
                Logger::log(QString("进入【技能转换】"));
                //直接左上角退出
                // 点击返回
                if (actions.yoloRecognizesAndClick(0.60, false, "common-exit-blue").isEmpty())
                {
                    Logger::log(QString("无法识别到【返回】按钮"));
                    return false;
                }

                waitRandomWithEventProcessing(1200, 200);

                if (actions.yoloRecognizesAndClick(0.80, false, "common-btn-yellow_confirm").isEmpty())
                {
                    Logger::log(QString("点击【确定】失败"));
                    return false;
                }

                waitWithEventProcessing(2000);
                return true;
            }

            //TODO 其他


            Logger::log(QString("【神秘】场景处理处理异常"));
            return false;
        }

        // 混沌场景处理（优先级 2，识别到 six-gates-chaos.png 时进入）
        bool handleChaosScene()
        {
            waitWithEventProcessing(2500);
            QJsonArray ocrData = actions.ocrRecognizes(QRectF(46.7, 33.7, 5.9, 43.0),
                                                       ocr::Enhance::Upscale | ocr::Enhance::Grayscale);
            for (const QJsonValue& val : ocrData)
            {
                const QJsonObject item = val.toObject();
                //1.幸运宝匣
                if (item["text"].toString() == "幸运宝匣")
                {
                    Logger::log(QString("进入【幸运宝匣】"));
                    const cv::Rect rect = utils::boxToRect(item["box"].toArray());
                    if (rect.width > 0 && rect.height > 0)
                    {
                        GameWindow::instance().clickInWindow(utils::makeClickPoint(rect, false));
                        Logger::log(QString("已点击【幸运宝匣】"));
                    }

                    waitRandomWithEventProcessing(3000, 200);

                    //点击开启
                    if (actions.opencvRecognizesAndClick(screenshotPath() + "six-gates-turn-on-v1.png", 0.60, true, true, commonExclude).isEmpty())
                    {
                        Logger::log(QString("点击【开启】失败"));
                        return false;
                    }

                    waitRandomWithEventProcessing(3000, 200);

                    //判断是否获取到柔风抱暖 加上对应技能等级
                    if (actions.opencvContains(screenshotPath() + "six-gates-fighting-skill.png", 0.55, true))
                    {
                        skillLevel++;
                        Logger::log(QString("获得柔风抱暖，当前技能等级：%1").arg(skillLevel));
                        waitWithEventProcessing(500);
                    }

                    //识别是否有“获得奖励”
                    if (actions.ocrRecognizesAndClick("获得奖励", 0.55, true, QRectF(15.6, 10.4, 67.2, 72.4),
                                                      ocr::Enhance::Upscale).isEmpty())
                    {
                        Logger::log(QString("点击【获得奖励】失败"));
                        return false;
                    }

                    waitWithEventProcessing(2000);
                    return true;
                }
            }

            //2.精英怪
            if (actions.opencvContains(screenshotPath() + "six-gates-elite.png", 0.60, false))
            {
                Logger::log(QString("进入【精英战斗】"));
                //点击精英
                if (actions.opencvRecognizesAndClick(screenshotPath() + "six-gates-elite.png", 0.60, false, false).
                            isEmpty())
                {
                    Logger::log(QString("点击【精英】失败"));
                    return false;
                }

                waitRandomWithEventProcessing(2000, 200);

                //点击挑战
                if (actions.opencvRecognizesAndClick(screenshotPath() + "six-gates-challenge.png", 0.60, true, false, commonExclude).
                            isEmpty())
                {
                    Logger::log(QString("点击【挑战】失败"));
                    return false;
                }

                waitRandomWithEventProcessing(2000, 200);

                //有准备就点一下，没有则不用管
                if (!actions.yoloRecognizesAndClick(0.50, true, "battle-ready").isEmpty())
                {
                    Logger::log(QString("点击【准备】"));
                }

                //等待战斗结束 总共30秒
                bool isEndOfBattle = false;
                for (int i = 0; i < 15 && TaskRunner::instance().isRunning(); ++i)
                {
                    //识别是否有“备战”
                    if (actions.opencvContains(screenshotPath() + "six-gates-prepare-war.png", 0.60, true))
                    {
                        waitWithEventProcessing(1000);
                        isEndOfBattle = true;
                        break;
                    }

                    waitWithEventProcessing(2000);
                    Logger::log(QString("等待战斗结束...(%1/15)").arg(i + 1));
                    if (isEndOfBattle)
                    {
                        break;
                    }
                }
                if (!isEndOfBattle)
                {
                    Logger::log(QString("等待战斗结束超时"));
                }

                //开始选择技能
                if (!selectSixGatesSkill("柔风抱暖"))
                {
                    Logger::log(QString("技能选择异常"));
                    return false;
                }

                // waitRandomWithEventProcessing(1200, 200);

                //识别是否有“获得奖励”
                // if (actions.ocrRecognizesAndClick("获得奖励", 0.55, false, QRectF(15.6, 10.4, 67.2, 72.4),
                //                                   ocr::Enhance::Upscale).isEmpty())
                // {
                //     Logger::log(QString("点击【获得奖励】失败"));
                //     return false;
                // }

                waitRandomWithEventProcessing(2500, 200);

                //精英会选择2次技能
                //开始选择技能
                if (!selectSixGatesSkill("柔风抱暖"))
                {
                    Logger::log(QString("技能选择异常"));
                    return false;
                }

                waitRandomWithEventProcessing(2000, 200);

                //识别是否有“获得奖励”
                if (actions.ocrRecognizesAndClick("获得奖励", 0.55, true, QRectF(15.6, 10.4, 67.2, 72.4),
                                                  ocr::Enhance::Upscale).isEmpty())
                {
                    Logger::log(QString("点击【获得奖励】失败"));
                    return false;
                }

                waitWithEventProcessing(2000);
                return true;
            }

            //TODO 其他

            waitRandomWithEventProcessing(3000, 200);
            Logger::log(QString("【混沌】场景处理处理异常"));
            return false;
        }

        // 鏖战场景处理（优先级 3，识别到 six-gates-fighting.png 时进入）
        bool handleFightingScene()
        {
            Logger::log(QString("进入【鏖战】"));
            waitWithEventProcessing(2500);
            //只打技能怪物
            bool hasSkill = false;
            for (int i = 0; i < 8; ++i)
            {
                //点击技能
                if (!actions.opencvRecognizesAndClick(screenshotPath() + "six-gates-skill2.png", 0.6, false, true).
                             isEmpty())
                {
                    Logger::log(QString("点击【技能】"));
                    hasSkill = true;
                    break;
                }
                waitWithEventProcessing(500);
            }
            if (!hasSkill)
            {
                Logger::log(QString("无法识别到【技能】"));

                //备选方案, 直接固定roi点击

                return false;
            }

            waitRandomWithEventProcessing(2000, 200);

            //点击挑战
            if (actions.opencvRecognizesAndClick(screenshotPath() + "six-gates-challenge.png", 0.65, true, true, commonExclude).
                        isEmpty())
            {
                Logger::log(QString("点击【挑战】失败"));
                return false;
            }

            waitRandomWithEventProcessing(2000, 200);

            //有准备就点一下，没有则不用管
            if (!actions.yoloRecognizesAndClick(0.50, true, "battle-ready").isEmpty())
            {
                Logger::log(QString("点击【准备】"));
            }

            //等待战斗结束 总共30秒
            bool isEndOfBattle = false;
            for (int i = 0; i < 15 && TaskRunner::instance().isRunning(); ++i)
            {
                if (actions.opencvContains(screenshotPath() + "six-gates-prepare-war.png", 0.60, true))
                {
                    waitWithEventProcessing(1000);
                    isEndOfBattle = true;
                    break;
                }
                waitWithEventProcessing(2000);
                Logger::log(QString("等待战斗结束...(%1/15)").arg(i + 1));
            }
            if (!isEndOfBattle)
            {
                Logger::log(QString("等待战斗结束超时"));
            }

            //开始选择技能
            if (!selectSixGatesSkill("柔风抱暖"))
            {
                Logger::log(QString("技能选择异常"));
                return false;
            }

            waitRandomWithEventProcessing(2000, 200);

            //识别是否有“获得奖励”
            if (actions.ocrRecognizesAndClick("获得奖励", 0.55, true, QRectF(15.6, 10.4, 67.2, 72.4),
                                              ocr::Enhance::Upscale).isEmpty())
            {
                Logger::log(QString("点击【获得奖励】失败"));
                return false;
            }

            waitRandomWithEventProcessing(1200, 200);

            return true;
        }

        // 宁息场景处理（优先级 4，识别到 six-gates-rest.png 时进入）
        bool handleRestScene()
        {
            waitWithEventProcessing(2500);
            if (skillLevel >= 5)
            {
                //直接退出
                Logger::log(QString("技能已满级，退出宁息"));
                //点击离开
                if (actions.opencvRecognizesAndClick(screenshotPath() + "six-gates-leave.png", 0.65, true, false, commonExclude).
                            isEmpty())
                {
                    Logger::log(QString("点击【离开】失败"));
                    return false;
                }

                waitRandomWithEventProcessing(1500, 200);

                //有就点确认 没有不用管
                if (!actions.yoloRecognizesAndClick(0.75, false, "common-btn-yellow_confirm").isEmpty())
                {
                    Logger::log(QString("点击【确定】按钮"));
                }

                waitWithEventProcessing(2000);
                return true;
            }

            int goldNum = getCurrentGoldCoin();
            if (goldNum == -1)
            {
                return false;
            }
            //有钱再进去买
            if (goldNum >= 400)
            {
                //寻找柔风抱暖
                if (!actions.ocrRecognizesAndClick("柔风抱暖", 0.55, false, QRectF(49.8, 9.2, 50.2, 90.8),
                                                   ocr::Enhance::Upscale).isEmpty())
                {
                    waitRandomWithEventProcessing(1500, 200);

                    if (actions.yoloRecognizesAndClick(0.75, false, "common-btn-yellow_confirm").isEmpty())
                    {
                        Logger::log(QString("无法识别到【确定】按钮"));
                        return false;
                    }

                    skillLevel++;
                }

                //向下滑动
                if (actions.swipeBetweenPoints(QPointF(72.9, 73.2), QPointF(75.5, 25.5),
                                               SETTING_CONFIG.getMouseControlMode(), 500).isEmpty())
                {
                    Logger::log(QString("滑动失败"));
                    return false;
                }

                waitRandomWithEventProcessing(1500, 200);

                //寻找柔风抱暖
                if (!actions.ocrRecognizesAndClick("柔风抱暖", 0.55, false, QRectF(49.8, 9.2, 50.2, 90.8),
                                                   ocr::Enhance::Upscale).isEmpty())
                {
                    waitRandomWithEventProcessing(1500, 200);

                    if (actions.yoloRecognizesAndClick(0.75, false, "common-btn-yellow_confirm").isEmpty())
                    {
                        Logger::log(QString("无法识别到【确定】按钮"));
                        return false;
                    }

                    skillLevel++;
                }
            }

            waitRandomWithEventProcessing(1500, 200);

            //点击离开
            if (actions.opencvRecognizesAndClick(screenshotPath() + "six-gates-leave.png", 0.65, true, false, commonExclude).
                        isEmpty())
            {
                Logger::log(QString("点击【离开】失败"));
                return false;
            }

            waitRandomWithEventProcessing(1500, 200);

            //有就点确认 没有不用管
            if (!actions.yoloRecognizesAndClick(0.75, false, "common-btn-yellow_confirm").isEmpty())
            {
                Logger::log(QString("点击【确定】按钮"));
            }

            waitWithEventProcessing(2000);
            return true;
        }

        // 心之岛场景处理（优先级 5，识别到 six-gates-heart-island.png 时进入）
        bool handleHeartIslandScene()
        {
            waitWithEventProcessing(2500);
            //点击左侧招福达摩，不打星之子
            if (actions.ocrRecognizesAndClick("招福达摩", 0.55, false, QRectF(27.0, 34.3, 46.9, 39.3),
                                              ocr::Enhance::Upscale).isEmpty())
            {
                Logger::log(QString("点击【招福达摩】失败"));
                return false;
            }

            waitRandomWithEventProcessing(2000, 200);

            //点击挑战
            if (actions.opencvRecognizesAndClick(screenshotPath() + "six-gates-challenge.png", 0.65, true, true, commonExclude).
                        isEmpty())
            {
                Logger::log(QString("点击【挑战】失败"));
                return false;
            }

            waitRandomWithEventProcessing(2000, 200);

            //有准备就点一下，没有则不用管
            if (actions.yoloRecognizesAndClick(0.50, true, "battle-ready").isEmpty())
            {
                Logger::log(QString("点击【准备】"));
            }

            //等待战斗结束 总共30秒
            bool isEndOfBattle = false;
            for (int i = 0; i < 15 && TaskRunner::instance().isRunning(); ++i)
            {
                //识别是否有“获得奖励”
                QJsonArray ocrData = actions.ocrRecognizes(QRectF(15.6, 10.4, 67.2, 72.4), ocr::Enhance::Upscale);
                for (const QJsonValue& val : ocrData)
                {
                    const QJsonObject item = val.toObject();
                    if (item["text"].toString() == "获得奖励")
                    {
                        const cv::Rect rect = utils::boxToRect(item["box"].toArray());
                        if (rect.width > 0 && rect.height > 0)
                        {
                            waitWithEventProcessing(2000);
                            GameWindow::instance().clickInWindow(utils::makeClickPoint(rect, true));
                            isEndOfBattle = true;
                            Logger::log(QString("点击【获得奖励】"));
                        }
                        break;
                    }
                }

                waitWithEventProcessing(2000);
                Logger::log(QString("等待战斗结束...(%1/15)").arg(i + 1));
                if (isEndOfBattle)
                {
                    break;
                }
            }
            if (!isEndOfBattle)
            {
                Logger::log(QString("等待战斗结束超时"));
            }

            waitRandomWithEventProcessing(3000, 200);
            return true;
        }
    } // namespace

    bool selectSixGatesSkill(const QString& skillName)
    {
        // 三张技能卡的「选择」按钮中，点击与技能标题水平位置最近的一项；
        // 随机点击并排除按钮边框（0.1/0.1/0.1/0.1），避免点到描边等无效区域
        constexpr ClickExclude chooseExclude{0.1, 0.1, 0.1, 0.1};
        if (skillLevel >= 5)
        {
            if (actions.ocrRecognizesAndClickNearestX("选择", "万相之赐", 0.55, true,
                                                      QRectF(0, 0, 100, 100), ocr::Enhance::Upscale,
                                                      chooseExclude).isEmpty())
            {
                Logger::log(QString("无法识别到【万相之赐】按钮"));
                return false;
            }
            Logger::log(QString("选择【万相之赐】"));
            waitWithEventProcessing(2000);
            return true;
        }
        // 是否成功选择到目标技能（柔风抱暖）；仅目标技能选中才累加技能等级
        bool selectedTargetSkill = !actions.ocrRecognizesAndClickNearestX("选择", skillName, 0.55, true,
                                                                          QRectF(0, 0, 100, 100),
                                                                          ocr::Enhance::Upscale,
                                                                          chooseExclude).isEmpty();
        if (!selectedTargetSkill)
        {
            Logger::log(QString("未找到并点击技能【%1】的【选择】").arg(skillName));
            //检测金币是否足够
            int goldNum = getCurrentGoldCoin();

            if (goldNum < 0)
            {
                return false;
            }

            if (goldNum > 50)
            {
                //寻找刷新按钮
                if (actions.opencvRecognizesAndClick(screenshotPath() + "six-gates-refresh.png", 0.65, true, true, commonExclude).
                            isEmpty())
                {
                    Logger::log(QString("点击【刷新】失败"));
                    return false;
                }

                waitRandomWithEventProcessing(1500, 200);

                //有就点一下确定 没有不用管
                if (!actions.yoloRecognizesAndClick(0.80, false, "common-btn-yellow_confirm").isEmpty())
                {
                    Logger::log(QString("点击【确定】"));
                    // return false;
                }

                waitRandomWithEventProcessing(1500, 200);

                //再次查看 柔风抱暖
                selectedTargetSkill = !actions.ocrRecognizesAndClickNearestX("选择", skillName, 0.55, true,
                                                                              QRectF(0, 0, 100, 100),
                                                                              ocr::Enhance::Upscale,
                                                                              chooseExclude).isEmpty();
                if (!selectedTargetSkill)
                {
                    Logger::log(QString("未找到并点击技能【%1】的【选择】").arg(skillName));
                    if (actions.ocrRecognizesAndClickNearestX("选择", "万相之赐", 0.55, true,
                                                              QRectF(0, 0, 100, 100), ocr::Enhance::Upscale,
                                                              chooseExclude).isEmpty())
                    {
                        Logger::log(QString("无法识别到【万相之赐】按钮"));
                        return false;
                    }
                    Logger::log(QString("选择【万相之赐】"));
                }
            }
            else
            {
                //钱不够直接选万相之赐
                if (actions.ocrRecognizesAndClickNearestX("选择", "万相之赐", 0.55, true,
                                                          QRectF(0, 0, 100, 100), ocr::Enhance::Upscale,
                                                          chooseExclude).isEmpty())
                {
                    Logger::log(QString("无法识别到【万相之赐】按钮"));
                    return false;
                }
                Logger::log(QString("选择【万相之赐】"));
            }
        }

        if (selectedTargetSkill)
        {
            skillLevel++;
            Logger::log(QString("已选择技能【%1】，当前技能等级: %2").arg(skillName).arg(skillLevel));
        }
        waitRandomWithEventProcessing(2000, 200);
        return true;
    }

    // 从内存读取剩余回合数（右上角「X回合后迎战月读」）。
    //
    // 该提示是两条独立文本记录：
    //   1) 白色文案「回合后迎战月读」
    //   2) 金色数字「X」——与文案在同一块 UI 文本池里紧邻
    // 实测（2026-12-17）：数字记录距文案记录 0x1E30（4 回合时 0x2840），
    // 池内其它单数字标签距离都在 0x200000 以上，取最近的一条即可定位。
    // 回合数变化时数字记录原地改文本（4 → 3 已验证）。
    //
    // 一次性读取，不轮询；成功返回剩余回合数（1..ROUND_TOTAL），失败返回 -1。
    // 只读内存，不走 OCR。切换场景后记录地址会变，找不到时会强制重扫一次再试。
    int getRemainingRoundsFromMemory()
    {
        UiTextReader& reader = UiTextReader::instance();
        if (!reader.bind(GameWindow::instance().currentPid()))
        {
            Logger::log(QStringLiteral("读取剩余回合数失败：无法打开游戏进程"));
            return -1;
        }

        auto locate = [&reader](int& outRounds) -> bool
        {
            QVector<UiTextReader::Item> items;
            if (!reader.readAll(items)) return false;

            // 1. 定位提示文案记录
            const UiTextReader::Item* hint = nullptr;
            for (const auto& item : items)
            {
                if (item.text.contains(QStringLiteral("回合后迎战")))
                {
                    hint = &item;
                    break;
                }
            }
            if (!hint) return false;

            // 2. 在同一文本池里找离它最近的单数字记录
            constexpr uint64_t kMaxGap = 0x8000; // 实测 0x1E30 / 0x2840；其它数字都在 0x200000 以外
            uint64_t bestDist = kMaxGap + 1;
            int bestRounds = -1;
            for (const auto& item : items)
            {
                if (item.text.size() != 1 || !item.text.at(0).isDigit()) continue;
                const uint64_t dist = item.recordAddr > hint->recordAddr
                                          ? item.recordAddr - hint->recordAddr
                                          : hint->recordAddr - item.recordAddr;
                if (dist < bestDist)
                {
                    bestDist = dist;
                    bestRounds = item.text.toInt();
                }
            }
            if (bestRounds < 0 || bestRounds > ROUND_TOTAL) return false;
            outRounds = bestRounds;
            return true;
        };

        int rounds = -1;
        if (!locate(rounds))
        {
            // 记录缓存可能还停留在上一个界面：强制重扫一次再定位
            if (reader.refresh()) locate(rounds);
        }
        if (rounds < 0)
        {
            Logger::log(QStringLiteral("读取剩余回合数失败：未找到「回合后迎战」标签或数字记录"));
            return -1;
        }

        Logger::log(QStringLiteral("读取到剩余回合数数据: %1").arg(rounds));
        return rounds;
    }

    int getCurrentRounds(bool isNext)
    {
        if (!isNext)
        {
            Logger::log(QString("非继续挑战模式：跳过回合数识别，当前回合按 0 开始"));
            return 0;
        }

        // 先 OCR：最多识别 3 次，每次间隔 500ms；
        // 3 次都拿不到再改用内存读取（右上角「X回合后迎战月读」的文本记录），
        // 内存读取也失败才返回 -1。
        constexpr int kOcrAttempts = 3;
        constexpr int kOcrIntervalMs = 500;

        // OCR 文本形如「14回合后迎战月读」，取「回」前的数字即剩余回合数；
        // 用「回」而不是「回合」，OCR 漏认「合」时也能匹配
        static const QRegularExpression roundsRe(QStringLiteral("(\\d{1,2})\\s*回"));

        for (int attempt = 1; attempt <= kOcrAttempts; ++attempt)
        {
            const QJsonArray roundsData = actions.ocrRecognizes(QRectF(74.7, 30.1, 25.3, 7.9),
                                                                ocr::Enhance::Upscale | ocr::Enhance::AutoInvert);
            qDebug() << "roundsData:" << roundsData;

            QStringList rawTexts;
            int remainingRounds = -1;
            for (const QJsonValue& val : roundsData)
            {
                const QString text = val.toObject().value(QStringLiteral("text")).toString();
                rawTexts.append(text);

                const QRegularExpressionMatch match = roundsRe.match(text);
                if (!match.hasMatch())
                {
                    continue;
                }

                bool ok = false;
                const int value = match.captured(1).toInt(&ok);
                if (ok)
                {
                    remainingRounds = value;
                    break;
                }
            }

            const QString rawJoined = rawTexts.join(QStringLiteral(" | "));
            if (remainingRounds >= 0 && remainingRounds <= ROUND_TOTAL)
            {
                const int currentRounds = ROUND_TOTAL - remainingRounds;
                Logger::log(QString("识别剩余回合数: %1，当前回合: %2/%3（OCR文本: %4）")
                            .arg(remainingRounds).arg(currentRounds).arg(ROUND_TOTAL).arg(rawJoined));
                return currentRounds;
            }

            if (remainingRounds < 0)
            {
                Logger::log(QString("获取当前回合数失败：未匹配到回合数（第 %1/%2 次），OCR原始文本=[%3]")
                            .arg(attempt).arg(kOcrAttempts).arg(rawJoined));
            }
            else
            {
                Logger::log(QString("回合数解析异常：%1（第 %2/%3 次，OCR原始文本=[%4]）")
                            .arg(remainingRounds).arg(attempt).arg(kOcrAttempts).arg(rawJoined));
            }

            if (attempt < kOcrAttempts)
            {
                waitWithEventProcessing(kOcrIntervalMs);
            }
        }

        // OCR 3 次都没拿到，改用内存读取
        Logger::log(QStringLiteral("OCR 连续 3 次未识别到回合数，改为读取剩余回合数数据"));
        const int remainingRounds = getRemainingRoundsFromMemory();
        if (remainingRounds < 0)
        {
            Logger::log(QStringLiteral("读取回合数也失败，返回 -1"));
            return -1;
        }

        const int currentRounds = ROUND_TOTAL - remainingRounds;
        Logger::log(QString("读取到剩余回合数: %1，当前回合: %2/%3")
                    .arg(remainingRounds).arg(currentRounds).arg(ROUND_TOTAL));
        return currentRounds;
    }

    // ============================================================================
    // 六道之门浮岛（共享内存，按需读取，非实时）
    // ============================================================================
    struct FloatingIsland
    {
        float x = 0; // 游戏坐标（设计坐标，y 向上）
        float y = 0;
        uint32_t gid = 0; // 节点 gid（调试用）
        QString type; // 图片名，如 pic_liudao_yuedu_zhandou.png
        QString kind; // 从图片名解析的类型短名，如 zhandou / yingdi
    };

    // 读取当前浮动岛（界面上可点击的内容：鏖战/宁息/神秘/混沌/心之岛）。
    // 数据来源：注入 DLL (dx11_hook) 的 Python 扫描——gc.get_objects() 找 ImageView，
    // 取 nodeLevel==6 且可见的节点坐标与纹理名（与百鬼夜行读道具位置同一路子）。
    // 按需：qtTest 写 requestId 请求一次扫描，DLL 轮询线程看到后扫一次写回。
    // 共享内存不存在时先触发注入 DLL 再重试。失败返回空列表。
    QVector<FloatingIsland> readFloatingIslands(int timeoutMs = 3000)
    {
        const DWORD pid = GameWindow::instance().currentPid();
        if (pid == 0) return {};

        struct Entry
        {
            HANDLE h = nullptr;
            LiudaoShared* v = nullptr;
            uint32_t req = 0;
        };
        static QHash<DWORD, Entry> cache;
        Entry& e = cache[pid];

        auto tryOpen = [&e, pid]() -> bool
        {
            if (e.v) return true;
            const QString name = QStringLiteral("OnmyojiLiudaoShared_%1").arg(pid);
            e.h = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE,
                                   reinterpret_cast<LPCWSTR>(name.utf16()));
            if (!e.h) return false;
            e.v = static_cast<LiudaoShared*>(
                MapViewOfFile(e.h, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(LiudaoShared)));
            if (!e.v)
            {
                CloseHandle(e.h);
                e.h = nullptr;
                return false;
            }
            return true;
        };

        if (!tryOpen())
        {
            Logger::log(QStringLiteral("六道浮岛: 未获取到数据 (PID=%1)，尝试注入 hook DLL").arg(pid));
            capture::setDllLogPath();
            for (int i = 0; i < 50 && !tryOpen(); ++i)
            {
                QThread::msleep(100);
            }
            if (!tryOpen())
            {
                Logger::log(QStringLiteral("六道浮岛: 注入后仍无法获取数据"));
                return {};
            }
        }

        LiudaoShared* view = e.v;
        if (view->magic != LD_SHARED_MAGIC || view->version != LD_SHARED_VERSION)
        {
            Logger::log(QStringLiteral("六道浮岛: 数据校验失败"));
            return {};
        }

        // 请求一次扫描（DLL 的轮询线程每秒检查一次 requestId）
        const uint32_t req = ++e.req;
        view->requestId = req;

        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < timeoutMs)
        {
            if (view->servedId == req) break;
            QThread::msleep(50);
        }
        if (view->servedId != req)
        {
            Logger::log(QStringLiteral("六道浮岛: 等待扫描超时 (%1 ms)").arg(timeoutMs));
            return {};
        }

        // seqlock：前后各读一次 sequence，不一致说明写入中被覆盖
        const uint32_t s1 = view->sequence;
        const uint32_t n = qMin(view->count, static_cast<uint32_t>(LD_MAX_ISLANDS));
        QVector<FloatingIsland> out;
        for (uint32_t i = 0; i < n; ++i)
        {
            const LiudaoIsland& is = view->islands[i];
            FloatingIsland fi;
            fi.x = is.x;
            fi.y = is.y;
            fi.gid = is.gid;
            int len = 0;
            while (len < static_cast<int>(sizeof(is.type)) && is.type[len] != '\0') ++len;
            fi.type = QString::fromUtf8(is.type, len);
            // 图片名形如 .../pic_liudao_yuedu_<类型>.png → 取类型短名
            QString base = fi.type;
            const int slash = base.lastIndexOf(QLatin1Char('/'));
            if (slash >= 0) base = base.mid(slash + 1);
            if (base.endsWith(QStringLiteral(".png"))) base.chop(4);
            const QString prefix = QStringLiteral("pic_liudao_yuedu_");
            fi.kind = base.startsWith(prefix) ? base.mid(prefix.size()) : base;
            out.push_back(fi);
        }
        if (view->sequence != s1)
        {
            Logger::log(QStringLiteral("六道浮岛: 读取时数据被改写，丢弃"));
            return {};
        }
        return out;
    }

    // ============================================================================
    // 六道之门技能等级（共享内存，按需读取，非实时）
    // ============================================================================
    struct SkillLevel
    {
        uint32_t skillId = 0; // 技能 id（icon/skill/<id>.png）
        int level = 0; // 当前等级
    };

    // 读取当前技能面板上的技能等级。
    // 数据来源：注入 DLL (dx11_hook) 的 Python 扫描——当前可见技能面板的
    // ImageView img_icon（纹理 icon/skill/<id>.png），同一 pnl_item 下
    // img_level 的子 Text 文本即等级。按需：qtTest 写 requestId 请求一次扫描，
    // DLL 轮询线程看到后扫一次写回。失败返回空列表。
    QVector<SkillLevel> readSkillLevelsFromMemory(int timeoutMs = 3000)
    {
        const DWORD pid = GameWindow::instance().currentPid();
        if (pid == 0) return {};

        struct Entry
        {
            HANDLE h = nullptr;
            LiudaoSkillShared* v = nullptr;
            uint32_t req = 0;
        };
        static QHash<DWORD, Entry> cache;
        Entry& e = cache[pid];

        auto tryOpen = [&e, pid]() -> bool
        {
            if (e.v) return true;
            const QString name = QStringLiteral("OnmyojiLiudaoSkillShared_%1").arg(pid);
            e.h = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE,
                                   reinterpret_cast<LPCWSTR>(name.utf16()));
            if (!e.h) return false;
            e.v = static_cast<LiudaoSkillShared*>(
                MapViewOfFile(e.h, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(LiudaoSkillShared)));
            if (!e.v)
            {
                CloseHandle(e.h);
                e.h = nullptr;
                return false;
            }
            return true;
        };

        if (!tryOpen())
        {
            Logger::log(QStringLiteral("六道技能: 未获取到数据 (PID=%1)，尝试注入 hook DLL").arg(pid));
            capture::setDllLogPath();
            for (int i = 0; i < 50 && !tryOpen(); ++i)
            {
                QThread::msleep(100);
            }
            if (!tryOpen())
            {
                Logger::log(QStringLiteral("六道技能: 注入后仍无法获取数据"));
                return {};
            }
        }

        LiudaoSkillShared* view = e.v;
        if (view->magic != LS_SHARED_MAGIC || view->version != LS_SHARED_VERSION)
        {
            Logger::log(QStringLiteral("六道技能: 数据校验失败"));
            return {};
        }

        const uint32_t req = ++e.req;
        view->requestId = req;

        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < timeoutMs)
        {
            if (view->servedId == req) break;
            QThread::msleep(50);
        }
        if (view->servedId != req)
        {
            Logger::log(QStringLiteral("六道技能: 等待扫描超时 (%1 ms)").arg(timeoutMs));
            return {};
        }

        // seqlock：前后各读一次 sequence，不一致说明写入中被覆盖
        const uint32_t s1 = view->sequence;
        const uint32_t n = qMin(view->count, static_cast<uint32_t>(LS_MAX_SKILLS));
        QVector<SkillLevel> out;
        for (uint32_t i = 0; i < n; ++i)
        {
            const LiudaoSkillEntry& sk = view->skills[i];
            SkillLevel item;
            item.skillId = sk.skillId;
            item.level = static_cast<int>(sk.level);
            out.push_back(item);
        }
        if (view->sequence != s1)
        {
            Logger::log(QStringLiteral("六道技能: 读取时数据被改写，丢弃"));
            return {};
        }
        return out;
    }

    // 技能中文名 → 图标 id（icon/skill/<id>.png）
    uint32_t skillIdByName(const QString& skillName)
    {
        static const QHash<QString, uint32_t> table = {
            {QStringLiteral("柔风抱暖"), 2342u},
            {QStringLiteral("柔风保暖"), 2342u}, // 常见笔误
            {QStringLiteral("背水一战"), 21501u},
        };
        return table.value(skillName, 0);
    }

    // 读取指定技能的当前等级（来自技能面板），失败返回 -1
    int getSkillLevelFromMemory(const QString& skillName, int timeoutMs = 3000)
    {
        const uint32_t id = skillIdByName(skillName);
        if (id == 0)
        {
            Logger::log(QStringLiteral("读取技能等级失败：未登记技能【%1】的图标 id").arg(skillName));
            return -1;
        }
        const QVector<SkillLevel> levels = readSkillLevelsFromMemory(timeoutMs);
        if (levels.isEmpty())
        {
            Logger::log(QStringLiteral("读取技能等级失败：未读到技能面板数据"));
            return -1;
        }
        for (const SkillLevel& item : levels)
        {
            if (item.skillId == id)
            {
                Logger::log(QStringLiteral("技能【%1】(id=%2) 当前等级: %3")
                            .arg(skillName).arg(id).arg(item.level));
                return item.level;
            }
        }
        Logger::log(QStringLiteral("读取技能等级失败：技能面板上没有【%1】(id=%2)").arg(skillName).arg(id));
        return -1;
    }

    // 读取当前技能面板上「柔风抱暖」的等级（来自共享内存），失败返回 -1
    int getSkillLevelFromMemory(int timeoutMs = 3000)
    {
        return getSkillLevelFromMemory(QStringLiteral("柔风抱暖"), timeoutMs);
    }

    // 浮岛纹理名（pic_liudao_yuedu_<kind>.png）→ 场景枚举。
    // 与 liudao_map1 图标名对应：zhandou=鏖战、yingdi=宁息、hundun=混沌、
    // suiji=神秘（随机事件）、xingzhijing=心之岛；同时兼容 prefab 名（fighting/random/shenqi/rest/heart）
    namespace
    {
        SixGatesScene sceneFromIslandKind(const QString& kind)
        {
            const QString k = kind.trimmed().toLower();
            if (k.isEmpty()) return SixGatesScene::None;

            if (k.contains(QStringLiteral("zhandou")) || k.contains(QStringLiteral("fighting")))
                return SixGatesScene::Fighting;
            if (k.contains(QStringLiteral("yingdi")) || k.contains(QStringLiteral("rest")) ||
                k.contains(QStringLiteral("ningxi")))
                return SixGatesScene::Rest;
            if (k.contains(QStringLiteral("hundun")) || k.contains(QStringLiteral("chaos")))
                return SixGatesScene::Chaos;
            if (k.contains(QStringLiteral("suiji")) || k.contains(QStringLiteral("shenqi")) ||
                k.contains(QStringLiteral("shenmi")) || k.contains(QStringLiteral("random")) ||
                k.contains(QStringLiteral("mystery")))
                return SixGatesScene::Mystery;
            if (k.contains(QStringLiteral("xingzhijing")) || k.contains(QStringLiteral("xinzhidao")) ||
                k.contains(QStringLiteral("xinzhi")) || k.contains(QStringLiteral("heart")))
                return SixGatesScene::HeartIsland;
            return SixGatesScene::None;
        }

        // OpenCV 模板全部未命中时的兜底：从共享内存读当前浮动岛（鏖战/宁息/神秘/混沌/心之岛），
        // 按与模板相同的优先级挑一个，换算成截图坐标点击并返回对应场景；读取/匹配失败返回 None。
        SixGatesScene detectSixGatesSceneByMemory()
        {
            const QVector<FloatingIsland> islands = readFloatingIslands(3000);
            if (islands.isEmpty())
            {
                Logger::log(QStringLiteral("读取浮岛数据失败，未识别到六道之门场景"));
                return SixGatesScene::None;
            }

            const FloatingIsland* chosen = nullptr;
            const SceneTemplate* chosenTempl = nullptr;
            for (const SceneTemplate& templ : kSceneTemplates)
            {
                for (const FloatingIsland& island : islands)
                {
                    if (sceneFromIslandKind(island.kind) == templ.scene)
                    {
                        chosen = &island;
                        chosenTempl = &templ;
                        break;
                    }
                }
                if (chosen) break;
            }
            if (!chosen)
            {
                QStringList kinds;
                for (const FloatingIsland& island : islands) kinds.append(island.kind);
                Logger::log(QStringLiteral("读取到 %1 个浮岛数据，但类型无法对应场景: %2")
                            .arg(islands.size()).arg(kinds.join(QStringLiteral(","))));
                return SixGatesScene::None;
            }

            const cv::Size captureSize = GameWindow::instance().lastCaptureSize();
            if (captureSize.width <= 0 || captureSize.height <= 0)
            {
                Logger::log(QStringLiteral("识别到浮岛数据(%1)，但截图尺寸无效，无法点击").arg(chosen->kind));
                return SixGatesScene::None;
            }

            // 节点坐标是 1136x640 设计坐标（y 向上），换算成截图坐标（y 向下）：
            //   x = x / 1136 * 宽；y = (1 - y / 640) * 高
            // 点击位置与 OpenCV 分支保持一致：标题框下沿再往下 3% 屏高处（浮岛本体）
            constexpr double kDesignWidth = 1136.0;
            constexpr double kDesignHeight = 640.0;
            constexpr double kLabelHeight = 117.0; // 浮岛标题节点高度（设计坐标）
            const int offsetY = captureSize.height * 3 / 100;
            const int clickX = qBound(0, qRound(chosen->x / kDesignWidth * captureSize.width),
                                      captureSize.width - 1);
            const double bottomY = chosen->y - kLabelHeight / 2.0;
            const int clickY = qBound(0, qRound((1.0 - bottomY / kDesignHeight) * captureSize.height) + offsetY,
                                      captureSize.height - 1);
            GameWindow::instance().clickInWindow(cv::Point(clickX, clickY));

            Logger::log(QString("识别到六道之门场景: %1（%2，游戏坐标(%3,%4)），已点击 (%5,%6)")
                        .arg(QString::fromUtf8(chosenTempl->sceneName))
                        .arg(chosen->kind)
                        .arg(chosen->x, 0, 'f', 1)
                        .arg(chosen->y, 0, 'f', 1)
                        .arg(clickX)
                        .arg(clickY));
            waitRandomWithEventProcessing(2000, 200);
            return chosenTempl->scene;
        }
    } // namespace

    int getCurrentGoldCoin()
    {
        const QJsonArray goldCoinData = actions.ocrRecognizes(QRectF(90.5, 0.0, 9.5, 10.4),
                                                              ocr::Enhance::Upscale | ocr::Enhance::Grayscale, 0.6);

        // OCR 文本形如「800」，提取其中的数字作为当前货币数量
        static const QRegularExpression digitsRe(QStringLiteral("(\\d+)"));

        QStringList rawTexts;
        for (const QJsonValue& val : goldCoinData)
        {
            const QString text = val.toObject().value(QStringLiteral("text")).toString();
            rawTexts.append(text);

            const QRegularExpressionMatch match = digitsRe.match(text);
            if (!match.hasMatch())
            {
                continue;
            }

            bool ok = false;
            const int coins = match.captured(1).toInt(&ok);
            if (ok)
            {
                Logger::log(QString("当前货币数量: %1").arg(coins));
                return coins;
            }
        }

        // 货币为 0 时界面上的「0」经常 OCR 不出来（或结果为空），
        // 识别失败统一按 0 处理，避免上层把失败当成异常中断
        Logger::log(QString("获取当前货币数量失败：未识别到有效数字，按 0 处理，OCR原始文本=[%1]")
            .arg(rawTexts.join(QStringLiteral(" | "))));
        return 0;
    }

    bool executeSixGates()
    {
        const QString configId = currentItem.id;
        const QString schemeName = getSystemConfigValue(configId, "schemeName", "").toString();
        const QString lineupName = getSystemConfigValue(configId, "lineupName", "").toString();
        const bool autoSwitchLineup = getSystemConfigValue(configId, "autoSwitchLineup", false).toBool();
        Logger::log(QString("六道之门运行配置: 方案=%1 | 阵容=%2")
            .arg(schemeName, lineupName));

        Logger::log(QString("开始执行六道之门"));

        //检测是否在月之海
        if (!actions.ocrContainsText("月之海", 0.5, QRectF(6.2, 0, 11.8, 11.6), ocr::Enhance::Upscale))
        {
            Logger::log(QString("不在月之海界面"));
            return false;
        }

        //判断是否选中椒图
        auto detections = actions.opencvFindAll(screenshotPath() + "jiaotu.png", 0.8, false);
        if (detections.empty())
        {
            Logger::log(QString("需要切换至椒图"));
            waitRandomWithEventProcessing(1200, 200);
            if (actions.clickInRoi(QRectF(3.1, 84.9, 5.9, 9.8), false).isEmpty())
            {
                Logger::log(QString("roi点击失败"));
                return false;
            }
            waitRandomWithEventProcessing(2000, 200);
            if (!actions.ocrContainsText("椒图", 0.55, QRectF(41.9, 25.9, 16.6, 44),
                                         ocr::Enhance::Upscale | ocr::Enhance::AutoInvert))
            {
                Logger::log(QString("未识别到[椒图]"));
                return false;
            }
            if (actions.clickInRoi(QRectF(43.3, 54.7, 14.2, 20.7), true).isEmpty())
            {
                Logger::log(QString("选中椒图失败"));
                return false;
            }
        }
        Logger::log(QString("已选中椒图"));
        waitRandomWithEventProcessing(1200, 200);

        //点击开启
        bool isNext = false;
        if (actions.opencvRecognizesAndClick(screenshotPath() + "six-gates-turn-on-v1.png", 0.60, true, false, commonExclude).
                    isEmpty())
        {
            Logger::log(QString("点击【开启v1】失败"));
            //此时可能是继续
            if (actions.opencvRecognizesAndClick(screenshotPath() + "six-gates-next.png", 0.60, true, false, commonExclude).isEmpty())
            {
                Logger::log(QString("点击【继续】失败"));
                return false;
            }
            else
            {
                isNext = true;
                Logger::log(QString("当前为：【继续挑战】模式"));

                waitRandomWithEventProcessing(4000, 200);
                //继续模式需要多点击一次备战
                if (actions.opencvRecognizesAndClick(screenshotPath() + "six-gates-prepare-war.png", 0.60, true, false, commonExclude)
                           .isEmpty())
                {
                    Logger::log(QString("点击【备战】失败"));
                    return false;
                }

                //读取技能等级
                skillLevel = getSkillLevelFromMemory();
            }
        }

        if (autoSwitchLineup)
        {
            waitWithEventProcessing(5000);

            //点击式神录切换御魂
            const QRectF ocrRectF = isNext ? QRectF(58.0, 74.4, 37.8, 20.3) : QRectF(74.7, 55.3, 24.6, 19.7);
            if (!utils::retryUntilSuccess(5, 1000, [&]
            {
                return actions.ocrRecognizesAndClick("式神录", 0.55, false, ocrRectF,
                                                     ocr::Enhance::Upscale | ocr::Enhance::AutoInvert);
            }))
            {
                Logger::log(QString("点击【式神录】失败"));
                return false;
            }


            waitRandomWithEventProcessing(2000, 200);
            if (isNext)
            {
                waitWithEventProcessing(4000);
            }

            //切换御魂流程
            //点击预设
            if (actions.ocrRecognizesAndClick("预设", 0.55, true, QRectF(25.3, 8.0, 8.9, 10.4), ocr::Enhance::Upscale).
                        isEmpty())
            {
                Logger::log(QString("点击【预设】失败"));
                return false;
            }

            waitRandomWithEventProcessing(2000, 200);

            //滑动到分组列表顶部
            utils::OcrTextTracker groupTopTracker;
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
            utils::OcrTextTracker groupingTracker;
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
                        const cv::Rect rect = utils::boxToRect(item["box"].toArray());
                        if (rect.width > 0 && rect.height > 0)
                        {
                            GameWindow::instance().clickInWindow(utils::makeClickPoint(rect, true));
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
            utils::OcrTextTracker presetTopTracker;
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
            utils::OcrTextTracker presetSearchTracker;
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

            const cv::Rect presetRect = utils::boxToRect(targetPresetBox);
            if (presetRect.width <= 0 || presetRect.height <= 0)
            {
                Logger::log(QString("预设阵容 box 解析失败: %1").arg(lineupName));
                return false;
            }

            // 识别所有预设队伍切换按钮
            detections = actions.opencvFindAll(screenshotPath() + "switch-soul.png", 0.6, false);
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
                GameWindow::instance().clickInWindow(utils::makeClickPoint(best->rect, false));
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
        }

        waitRandomWithEventProcessing(3000, 200);

        if (isNext)
        {
            // 点击返回
            if (actions.yoloRecognizesAndClick(0.60, false, "common-exit-blue").isEmpty())
            {
                Logger::log(QString("无法识别到【蓝色返回】按钮"));
                return false;
            }
        }
        else
        {
            //默认模式
            //点击确认
            waitRandomWithEventProcessing(2000, 200);

            if (actions.opencvRecognizesAndClick(screenshotPath() + "six-gates-confirm.png", 0.60, true, true, commonExclude).
                        isEmpty())
            {
                Logger::log(QString("点击【确认】失败"));
                return false;
            }

            waitRandomWithEventProcessing(2000, 200);

            //点击开启
            Logger::log(QString("点击【开启v2】"));
            if (actions.opencvRecognizesAndClick(screenshotPath() + "six-gates-turn-on-v2.png", 0.60, true, true, commonExclude).
                        isEmpty())
            {
                Logger::log(QString("点击【开启v2】失败"));
                return false;
            }

            waitRandomWithEventProcessing(2000, 200);

            //点击确认开启副本
            if (actions.yoloContainsLabels(0.60, {"common-popup-confirm"}, false))
            {
                waitRandomWithEventProcessing(1000, 200);
                if (actions.yoloRecognizesAndClick(0.80, false, "common-btn-yellow_confirm").isEmpty())
                {
                    Logger::log(QString("无法识别到【确定】按钮"));
                    return false;
                }
            }

            waitRandomWithEventProcessing(2000, 200);

            //点击跳过
            if (!actions.ocrRecognizesAndClick("跳过", 0.55, true, QRectF(25.5, 11.4, 7.7, 8.8), ocr::Enhance::Upscale).
                         isEmpty())
            {
                Logger::log(QString("点击【跳过】"));

                waitRandomWithEventProcessing(2000, 200);

                //点击确认跳过
                if (actions.yoloContainsLabels(0.60, {"common-popup-confirm"}, false))
                {
                    if (actions.yoloRecognizesAndClick(0.80, false, "common-btn-yellow_confirm").isEmpty())
                    {
                        Logger::log(QString("无法识别到【确定】按钮"));
                        return false;
                    }
                }
            }
            else
            {
                Logger::log(QString("无需【跳过】"));
            }

            waitRandomWithEventProcessing(3000, 200);

            //选择技能：柔风抱暖
            if (!selectSixGatesSkill("柔风抱暖"))
            {
                Logger::log(QString("技能选择异常"));
                return false;
            }
        }

        waitRandomWithEventProcessing(3500, 200);

        //开始识别场景
        const int startRound = getCurrentRounds(isNext);
        if (startRound < 0)
        {
            Logger::log(QString("获取当前回合数异常，退出任务"));
            return false;
        }
        roundNum = startRound;
        for (int i = startRound; i < ROUND_TOTAL; ++i)
        {
            if (roundNum == 19 && skillLevel < 4)
            {
                //进入boss战前如果技能等级不够 则开启唤息
                if (actions.ocrRecognizesAndClick("唤息", 0.55, false, QRectF(67.1, 77.9, 32.9, 22.1),
                                                  ocr::Enhance::Upscale | ocr::Enhance::AutoInvert).isEmpty())
                {
                    Logger::log(QString("OCR无法识别到【唤息】按钮"));

                    //点击唤息
                    if (actions.opencvRecognizesAndClick(screenshotPath() + "six-gates-yingdi.png", 0.60, false, true).
                                isEmpty())
                    {
                        Logger::log(QString("OpenCV点击【唤息】失败"));
                        return false;
                    }
                }

                waitRandomWithEventProcessing(1200, 200);

                if (actions.yoloRecognizesAndClick(0.80, false, "common-btn-yellow_confirm").isEmpty())
                {
                    Logger::log(QString("无法识别到【确定】按钮"));
                    return false;
                }

                waitRandomWithEventProcessing(1200, 200);
            }
            // 同一画面可能同时出现多种场景，按优先级进入第一个命中的场景；
            // 心之岛只会单独出现，仍放在最低优先级兜底
            bool handled = false;
            // 优先级顺序：1.神秘 → 2.混沌 → 3.鏖战 → 4.宁息 → 5.心之岛
            switch (detectSixGatesScene())
            {
            case SixGatesScene::Mystery:
                handled = handleMysteryScene();
                break;
            case SixGatesScene::Chaos:
                handled = handleChaosScene();
                break;
            case SixGatesScene::Fighting:
                handled = handleFightingScene();
                break;
            case SixGatesScene::Rest:
                handled = handleRestScene();
                break;
            case SixGatesScene::HeartIsland:
                handled = handleHeartIslandScene();
                break;
            case SixGatesScene::None:
            default:
                Logger::log(QString("未识别到六道之门场景"));
                return false;
            }
            if (!handled)
            {
                return false;
            }
            roundNum++;
            Logger::log(QString("当前回合数 (%1/%2)").arg(i + 1).arg(ROUND_TOTAL));
        }

        //进入boss战
        Logger::log(QString("当前技能等级: %1, 准备进入boss战").arg(skillLevel));
        if (skillLevel < 4)
        {
            Logger::log(QString("注意！当前技能等级过低"));
        }
        waitRandomWithEventProcessing(3000, 500);

        //点击挑战
        if (actions.opencvRecognizesAndClick(screenshotPath() + "six-gates-challenge.png", 0.60, true, true, commonExclude).isEmpty())
        {
            Logger::log(QString("点击【挑战】失败"));
            return false;
        }

        waitWithEventProcessing(3000);

        //有跳过则点一下，没有则不用管
        if (!actions.ocrRecognizesAndClickContains("跳过", 0.55, false, QRectF(80.0, 0.0, 20.0, 13.3), ocr::Enhance::All).
                     isEmpty())
        {
            Logger::log(QString("点击【跳过】"));
        }

        waitWithEventProcessing(3000);

        //有准备就点一下，没有则不用管
        if (!actions.yoloRecognizesAndClick(0.50, true, "battle-ready").isEmpty())
        {
            Logger::log(QString("点击【准备】"));
        }

        //等待战斗结束 总共180秒
        bool isEndOfBattle = false;
        for (int i = 0; i < 60 && TaskRunner::instance().isRunning(); ++i)
        {
            Logger::log(QString("等待战斗结束 (%1/60)").arg(i + 1));
            waitWithEventProcessing(5000);

            if (actions.ocrContainsText("使用", 0.70, QRectF(29.4, 27.3, 41.7, 43.8), ocr::Enhance::Upscale))
            {
                waitRandomWithEventProcessing(1500, 200);

                if (actions.yoloRecognizesAndClick(0.6, false, "common-btn-yellow_confirm").isEmpty())
                {
                    Logger::log(QString("无法识别到【确定】按钮"));
                    return false;
                }

                isEndOfBattle = true;
                Logger::log(QString("战斗结束，领取奖励"));

                waitRandomWithEventProcessing(1500, 200);

                //跳过获得奖励
                QString savePathReceiveRewards;

                // 随机生成 0 或 1
                if (QRandomGenerator::global()->bounded(2) == 0)
                {
                    savePathReceiveRewards = actions.clickInRoi(QRectF(81, 15, 18, 70), true);
                }
                else
                {
                    savePathReceiveRewards = actions.clickInRoi(QRectF(7, 10, 16, 79), true);
                }

                if (!savePathReceiveRewards.isEmpty())
                {
                    Logger::log(QString("点击【获得奖励】成功"));
                    break;
                }
                else
                {
                    //这里不需要重试
                    return false;
                }
            }

            if (actions.ocrContainsText("重新挑战", 0.55, QRectF(22.1, 16.6, 60.6, 66.2), ocr::Enhance::Upscale))
            {
                Logger::log(QString("战斗失败，退出任务!"));
                return false;
            }

            //识别是否有“获得奖励”
            if (!actions.ocrRecognizesAndClick("获得奖励", 0.55, true, QRectF(15.6, 10.4, 67.2, 72.4),
                                               ocr::Enhance::Upscale).isEmpty())
            {
                Logger::log(QString("点击【获得奖励】"));
                break;
            }
        }
        if (!isEndOfBattle)
        {
            Logger::log(QString("等待战斗结束超时"));
        }

        waitRandomWithEventProcessing(2000, 200);

        //有跳过则点一下，没有则不用管
        if (actions.ocrContainsSubText("点击空白处退出", 0.55, QRectF(80.0, 0.0, 20.0, 13.3), ocr::Enhance::Upscale))
        {
            Logger::log(QString("未识别到【点击空白处退出】"));
            return false;
        }

        waitRandomWithEventProcessing(1200, 200);

        if (actions.clickInRoi(QRectF(33.5, 25.8, 34.3, 65.6), true).isEmpty())
        {
            Logger::log(QString("退出结算页面失败"));
            return false;
        }

        waitWithEventProcessing(3000);

        Logger::log(QString("六道之门方案已完成"));
        return true;
    }

    // 注册为系统方案：TaskRunner 按注册表调度（注册方式见 ScenarioRegistry.h）。
    // 当前 config.json 未包含该方案，处于休眠状态；恢复使用只需把方案条目加回 config.json。
    REGISTER_SCENARIO("SYSTEM_SIX_GATES", executeSixGates, resetSixGatesStatus, false)
} // namespace scenarios
