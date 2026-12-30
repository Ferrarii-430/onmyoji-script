#include "src/engine/scenarios/NarrowDomain.h"
#include "src/engine/scenarios/ScenarioRegistry.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QString>
#include <QStringList>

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
#include "src/utils/SoulPresetSwitcher.h"
#include "src/vision/Geometry.h"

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
        thread_local ScriptActions& actions = ScriptActions::instance();

        // 截图模板目录：opencv 模板路径统一用 screenshotPath + "xxx.png" 拼接
        thread_local const QString screenshotPath = AppPaths::instance().screenshotPath();

        // 识别阈值：OCR 文字置信度 / YOLO 标签置信度，按实际游戏界面微调
        constexpr double kOcrScore = 0.6;
        constexpr double kYoloScore = 0.55;

        // 识别命中后是否在目标框内随机取点点击（false 则点击目标中心）
        constexpr bool kRandomClick = true;

        // 长流程轮询等待：每轮间隔（毫秒）与最多轮询次数
        constexpr int kPollInterval = 3000;
        constexpr int kPollCount = 20;

        // ------------------------------
        // 代码内置的狭间配置数据
        // 档位数值单位：万；档位数据基于难度【极】，其余等级难度请使用自定义自行配置。
        // 新增/调整档位或区域时只改这里，弹窗与运行逻辑都从这里取数。
        // ------------------------------
        const QStringList& allRegionsData()
        {
            static const QStringList regions = {
                QStringLiteral("神龙区域"),
                QStringLiteral("孔雀玉区域"),
                QStringLiteral("白藏主区域"),
                QStringLiteral("黑豹区域"),
            };
            return regions;
        }

        const QVector<NarrowDomainTierPreset>& leaderTierPresets()
        {
            static const QVector<NarrowDomainTierPreset> presets = {
                {1, 0},
                {2, 580},
                {3, 2922},
                {4, 8762},
                {5, 14602},
                {6, 35042},
            };
            return presets;
        }

        const QVector<NarrowDomainTierPreset>& viceLeaderTierPresets()
        {
            static const QVector<NarrowDomainTierPreset> presets = {
                {1, 0},
                {2, 338},
                {3, 1682},
                {4, 6722},
                {5, 10082},
                {6, 21842},
            };
            return presets;
        }

        const QVector<NarrowDomainTierPreset>& eliteTierPresets()
        {
            static const QVector<NarrowDomainTierPreset> presets = {
                {1, 0},
                {2, 874},
                {3, 3496},
                {4, 6116},
                {5, 12232},
            };
            return presets;
        }

        // 从内存读取当前成绩：界面上是一条「当前成绩」文案和数字（如 4267）。
        // 与结界突破门票/斗技荣誉值同一条读取链路，用 UiTextReader 扫描 UI 文本，
        // 走 ntdll 不经过 OCR。一次性读取：缓存命中毫秒级返回；
        // 没找到就强制重扫一次再找。失败返回 -1。
        int getCurrentScoreFromMemory()
        {
            UiTextReader& reader = UiTextReader::instance();
            if (!reader.bind(GameWindow::instance().currentPid()))
            {
                Logger::log(QStringLiteral("当前成绩读取失败：无法打开游戏进程"));
                return -1;
            }

            // 解析纯数字文本：允许千分位逗号与空格（如 "4267" / "4,267"），失败返回 -1
            auto parseNumber = [](const QString& raw) -> int
            {
                QString digits = raw;
                digits.remove(QLatin1Char(','));
                digits.remove(QChar(0xFF0C)); // 全角逗号「，」
                digits.remove(QLatin1Char(' '));
                digits.remove(QLatin1Char('\t'));
                if (digits.isEmpty()) return -1;
                for (const QChar ch : digits)
                {
                    if (!ch.isDigit()) return -1;
                }
                bool ok = false;
                const int value = digits.toInt(&ok);
                return ok ? value : -1;
            };

            auto findScore = [&reader, &parseNumber](int& out) -> bool
            {
                QVector<UiTextReader::Item> items;
                if (!reader.readAll(items)) return false;

                // 1. 定位「当前成绩」文案记录
                const UiTextReader::Item* label = nullptr;
                for (const UiTextReader::Item& item : items)
                {
                    if (item.text.contains(QStringLiteral("当前成绩")))
                    {
                        label = &item;
                        break;
                    }
                }
                if (!label) return false;

                // 2. 文案与数字在同一条记录里，如「当前成绩:4267」/「当前成绩 4,267」
                static const QRegularExpression inTextRe(
                    QStringLiteral("当前成绩\\s*[:：]?\\s*([0-9][0-9,，\\s]*)"));
                const QRegularExpressionMatch match = inTextRe.match(label->text);
                if (match.hasMatch())
                {
                    const int value = parseNumber(match.captured(1));
                    if (value >= 0)
                    {
                        Logger::log(QString("读取到当前成绩数据: %1（原始文本=[%2]）")
                                        .arg(value)
                                        .arg(label->text));
                        out = value;
                        return true;
                    }
                }

                // 3. 文案与数字是两条独立记录：在同一内存区域（同一 UI 面板）里
                //    找离文案最近的纯数字记录（与六道之门回合数定位方式一致）
                constexpr uint64_t kMaxGap = 0x8000;
                uint64_t bestDist = kMaxGap + 1;
                int bestValue = -1;
                for (const UiTextReader::Item& item : items)
                {
                    if (item.recordAddr == label->recordAddr) continue;
                    if (item.regionBase != label->regionBase) continue;

                    const int value = parseNumber(item.text);
                    if (value < 0) continue;

                    const uint64_t dist = item.recordAddr > label->recordAddr
                                              ? item.recordAddr - label->recordAddr
                                              : label->recordAddr - item.recordAddr;
                    if (dist < bestDist)
                    {
                        bestDist = dist;
                        bestValue = value;
                    }
                }
                if (bestValue < 0) return false;

                Logger::log(QString("读取到当前成绩数据: %1（标签=[%2]，相距=0x%3）")
                                .arg(bestValue)
                                .arg(label->text)
                                .arg(bestDist, 0, 16));
                out = bestValue;
                return true;
            };

            int score = -1;
            if (findScore(score)) return score;

            // 记录缓存可能还停留在上一个界面：强制重扫一次再找
            if (reader.refresh() && findScore(score)) return score;

            Logger::log(QStringLiteral("当前成绩读取失败：未找到「当前成绩」或其数字记录"));
            return -1;
        }

        // 解析 OCR 识别出的成绩文本：正常应为纯数字（如 "1908536"），
        // 出现字母（如 "ZOA"）、小数点（如 "11255.16"）等一律视为异常，返回 -1
        int parseScoreText(const QString& raw)
        {
            const QString text = raw.trimmed();
            if (text.isEmpty()) return -1;
            for (const QChar ch : text)
            {
                if (!ch.isDigit()) return -1;
            }
            bool ok = false;
            const int value = text.toInt(&ok);
            return ok ? value : -1;
        }

        // 获取当前成绩：优先 OCR 识别，识别为空或结果异常时回退内存读取。
        // 返回 -1 表示 OCR 与内存读取均失败。
        int getCurrentScore()
        {
            const QJsonArray scoreData = actions.ocrRecognizes(QRectF(0.0, 15.0, 30.4, 7.6),
                                                               ocr::Enhance::Upscale | ocr::Enhance::AutoInvert |
                                                               ocr::Enhance::Grayscale,
                                                               kOcrScore);
            if (scoreData.isEmpty())
            {
                Logger::log(QStringLiteral("当前成绩OCR未识别到数据，重新读取成绩数据"));
            } else
            {
                const QString text = scoreData[0].toObject()["text"].toString();
                const int score = parseScoreText(text);
                if (score >= 0)
                {
                    return score;
                }
                Logger::log(QString("当前成绩OCR识别异常: [%1]，重新读取成绩数据").arg(text));
            }

            return getCurrentScoreFromMemory();
        }
    } // namespace

    // ------------------------------
    // 狭间配置数据与读写
    // ------------------------------

    const QString& narrowDomainDifficultyTip()
    {
        static const QString tip = QStringLiteral("档位数据基于难度【极】，其余等级难度请使用自定义自行配置。");
        return tip;
    }

    const QStringList& narrowDomainAllRegions()
    {
        return allRegionsData();
    }

    const QVector<NarrowDomainTierPreset>& narrowDomainTierPresets(NarrowDomainRole role)
    {
        switch (role)
        {
        case NarrowDomainRole::Leader:
            return leaderTierPresets();
        case NarrowDomainRole::ViceLeader:
            return viceLeaderTierPresets();
        case NarrowDomainRole::Elite:
            return eliteTierPresets();
        }
        return leaderTierPresets();
    }

    QString narrowDomainRoleKey(NarrowDomainRole role)
    {
        switch (role)
        {
        case NarrowDomainRole::Leader:
            return QStringLiteral("leader");
        case NarrowDomainRole::ViceLeader:
            return QStringLiteral("viceLeader");
        case NarrowDomainRole::Elite:
            return QStringLiteral("elite");
        }
        return QStringLiteral("leader");
    }

    QString narrowDomainRoleLabel(NarrowDomainRole role)
    {
        switch (role)
        {
        case NarrowDomainRole::Leader:
            return QStringLiteral("首领");
        case NarrowDomainRole::ViceLeader:
            return QStringLiteral("副将");
        case NarrowDomainRole::Elite:
            return QStringLiteral("精英");
        }
        return QStringLiteral("首领");
    }

    NarrowDomainRoleConfig& narrowDomainRoleConfig(NarrowDomainConfig& config, NarrowDomainRole role)
    {
        switch (role)
        {
        case NarrowDomainRole::Leader:
            return config.leader;
        case NarrowDomainRole::ViceLeader:
            return config.viceLeader;
        case NarrowDomainRole::Elite:
            return config.elite;
        }
        return config.leader;
    }

    const NarrowDomainRoleConfig& narrowDomainRoleConfig(const NarrowDomainConfig& config,
                                                         NarrowDomainRole role)
    {
        switch (role)
        {
        case NarrowDomainRole::Leader:
            return config.leader;
        case NarrowDomainRole::ViceLeader:
            return config.viceLeader;
        case NarrowDomainRole::Elite:
            return config.elite;
        }
        return config.leader;
    }

    int narrowDomainResolvedWan(const NarrowDomainRoleConfig& roleConfig, NarrowDomainRole role)
    {
        if (roleConfig.tier == 0)
        {
            return qMax(0, roleConfig.customWan);
        }
        for (const NarrowDomainTierPreset& preset : narrowDomainTierPresets(role))
        {
            if (preset.tier == roleConfig.tier)
            {
                return preset.valueWan;
            }
        }
        return 0;
    }

    QString narrowDomainTierText(const NarrowDomainRoleConfig& roleConfig, NarrowDomainRole role)
    {
        const int valueWan = narrowDomainResolvedWan(roleConfig, role);
        if (roleConfig.tier == 0)
        {
            return QStringLiteral("自定义(%1万)").arg(valueWan);
        }
        return QStringLiteral("%1档(%2万)").arg(roleConfig.tier).arg(valueWan);
    }

    NarrowDomainConfig defaultNarrowDomainConfig()
    {
        NarrowDomainConfig config;
        const QStringList& regions = narrowDomainAllRegions();
        for (int i = 0; i < regions.size() && i < kNarrowDomainRegionPickCount; ++i)
        {
            config.regions.append(regions.at(i));
        }
        // 三个等级默认都选 1 档（数值 0）
        config.leader.tier = 1;
        config.viceLeader.tier = 1;
        config.elite.tier = 1;
        return config;
    }

    NarrowDomainConfig narrowDomainConfigFromJson(const QJsonObject& json)
    {
        NarrowDomainConfig config = defaultNarrowDomainConfig();
        if (json.isEmpty())
        {
            return config;
        }

        // 区域：只保留已知区域并去重；最多 2 个。缺字段时沿用默认值
        if (json.contains(QStringLiteral("regions")))
        {
            config.regions.clear();
            const QStringList& allRegions = narrowDomainAllRegions();
            for (const QJsonValue& value : json.value(QStringLiteral("regions")).toArray())
            {
                const QString name = value.toString().trimmed();
                if (!name.isEmpty() && allRegions.contains(name) && !config.regions.contains(name))
                {
                    config.regions.append(name);
                }
            }
            if (config.regions.size() > kNarrowDomainRegionPickCount)
            {
                config.regions = config.regions.mid(0, kNarrowDomainRegionPickCount);
            }
        }

        // 首领/副将/精英：阵容名称、档位序号、自定义数值
        constexpr NarrowDomainRole kRoles[] = {
            NarrowDomainRole::Leader,
            NarrowDomainRole::ViceLeader,
            NarrowDomainRole::Elite,
        };
        for (NarrowDomainRole role : kRoles)
        {
            const QJsonValue roleValue = json.value(narrowDomainRoleKey(role));
            if (!roleValue.isObject())
            {
                continue;
            }
            const QJsonObject roleObj = roleValue.toObject();
            NarrowDomainRoleConfig roleConfig;
            roleConfig.lineupName = roleObj.value(QStringLiteral("lineupName")).toString();
            const int tier = roleObj.value(QStringLiteral("tier")).toInt(1);
            if (tier == 0)
            {
                roleConfig.tier = 0;
                roleConfig.customWan = qMax(0, roleObj.value(QStringLiteral("customWan")).toInt(0));
            }
            else
            {
                // 预设档位必须存在于内置档位表中，否则回落到 1 档
                const QVector<NarrowDomainTierPreset>& presets = narrowDomainTierPresets(role);
                bool valid = false;
                for (const NarrowDomainTierPreset& preset : presets)
                {
                    if (preset.tier == tier)
                    {
                        valid = true;
                        break;
                    }
                }
                roleConfig.tier = valid ? tier : presets.first().tier;
                roleConfig.customWan = 0;
            }
            narrowDomainRoleConfig(config, role) = roleConfig;
        }
        return config;
    }

    QJsonObject narrowDomainConfigToJson(const NarrowDomainConfig& config)
    {
        QJsonObject json;
        json[QStringLiteral("regions")] = QJsonArray::fromStringList(config.regions);

        constexpr NarrowDomainRole kRoles[] = {
            NarrowDomainRole::Leader,
            NarrowDomainRole::ViceLeader,
            NarrowDomainRole::Elite,
        };
        for (NarrowDomainRole role : kRoles)
        {
            const NarrowDomainRoleConfig& roleConfig = narrowDomainRoleConfig(config, role);
            QJsonObject roleObj;
            roleObj[QStringLiteral("lineupName")] = roleConfig.lineupName;
            roleObj[QStringLiteral("tier")] = roleConfig.tier;
            roleObj[QStringLiteral("customWan")] = qMax(0, roleConfig.customWan);
            json[narrowDomainRoleKey(role)] = roleObj;
        }
        return json;
    }

    NarrowDomainConfig loadNarrowDomainConfig(const QString& configId)
    {
        const QString targetId = configId.isEmpty() ? currentItem.id : configId;
        return narrowDomainConfigFromJson(getNarrowDomainConfig(targetId));
    }

    const QVector<QRectF>& getAreaRectF()
    {
        static const QVector<QRectF> roiArray = {
            {9.8, 20.2, 5.2, 8.9}, //神龙
            {10.0, 38.3, 5.2, 8.9}, //孔雀
            {10.1, 57.9, 5.2, 8.9}, //白藏主
            {10.6, 75.7, 5.2, 8.9} //黑豹
        };
        return roiArray;
    }

    const QVector<QRectF>& getLeaderRectF()
    {
        static const QVector<QRectF> roiArray = {
            {53.5, 22.0, 5.2, 8.9}
        };
        return roiArray;
    }

    const QVector<QRectF>& getViceLeaderRectF()
    {
        static const QVector<QRectF> roiArray = {
            {42.1, 41.3, 5.2, 8.9},
            {66.5, 41.9, 5.2, 8.9}
        };
        return roiArray;
    }

    const QVector<QRectF>& getEliteRectF()
    {
        static const QVector<QRectF> roiArray = {
            {35.0, 58.5, 5.2, 8.9},
            {53.7, 58.2, 5.2, 8.9},
            {72.6, 58.2, 5.2, 8.9}
        };
        return roiArray;
    }

    bool executeNarrowDomain()
    {
        // Logger::log(QString("系统方案-狭间暗域：流程尚未实现（模板目录: %1）").arg(screenshotPath));

        // 运行配置按方案 id 读取，取不到时用默认值兜底；
        // 需要自定义参数时先在 config.json 该方案的 systemConfig 里加 key
        const QString configId = currentItem.id;
        const QString schemeName = getSystemConfigValue(configId, "schemeName", "").toString();
        // const QString lineupName = getSystemConfigValue(configId, "lineupName", "").toString();
        const bool autoSwitchLineup = getSystemConfigValue(configId, "autoSwitchLineup", false).toBool();
        Logger::log(QString("狭间暗域运行配置: 方案=%1")
            .arg(schemeName));

        // 狭间配置（区域 4 选 2 + 首领/副将/精英的阵容与档位）
        const NarrowDomainConfig narrowConfig = loadNarrowDomainConfig(configId);
        Logger::log(QStringLiteral("狭间暗域区域配置: %1")
            .arg(narrowConfig.regions.isEmpty()
                     ? QStringLiteral("(未配置)")
                     : narrowConfig.regions.join(QStringLiteral("、"))));
        Logger::log(QStringLiteral("狭间暗域档位提醒: %1").arg(narrowDomainDifficultyTip()));
        constexpr NarrowDomainRole kRoles[] = {
            NarrowDomainRole::Leader,
            NarrowDomainRole::ViceLeader,
            NarrowDomainRole::Elite,
        };
        for (NarrowDomainRole role : kRoles)
        {
            const NarrowDomainRoleConfig& roleConfig = narrowDomainRoleConfig(narrowConfig, role);
            Logger::log(QStringLiteral("狭间暗域%1配置: 阵容=%2 | 档位=%3")
                .arg(narrowDomainRoleLabel(role),
                     roleConfig.lineupName.isEmpty() ? QStringLiteral("(未填)") : roleConfig.lineupName,
                     narrowDomainTierText(roleConfig, role)));
        }

        Logger::log(QString("开始执行【狭间暗域】"));

        // 常用写法：
        // 模板图点击：actions.opencvRecognizesAndClick(screenshotPath + "narrow-domain-xxx.png", 0.65, true, false);
        // OCR 点击：  actions.ocrRecognizesAndClick("确定", kOcrScore, kRandomClick, QRectF(), ocr::Enhance::Upscale);
        // YOLO 判断：  actions.yoloContainsLabels(kYoloScore, {"common-exit-battle"}, false);
        // 可被停止打断的轮询等待：
        // for (int i = 0; i < kPollCount && TaskRunner::instance().isRunning(); ++i) {
        //     waitRandomWithEventProcessing(kPollInterval, 300);
        // }

        //先换阵容和御魂
        // if (autoSwitchLineup)
        // {
        //     if (actions.ocrRecognizesAndClick("式神录", 0.55, true, QRectF(86.0, 32.9, 14.0, 45.6), ocr::Enhance::Upscale).
        //                 isEmpty())
        //     {
        //         Logger::log(QString("点击【式神录】失败"));
        //         return false;
        //     }
        //
        //     waitRandomWithEventProcessing(2500, 200);
        //
        //     //切换御魂流程
        //     if (!utils::SoulPresetSwitcher::switchSoulPreset(schemeName, narrowConfig.leader.lineupName))
        //     {
        //         return false;
        //     }
        // }
        //
        // bool isAttack = false;
        // for (int i = 0; i < 99; ++i)
        // {
        //     waitWithEventProcessing(3000);
        //     QJsonArray isAttackData = actions.ocrRecognizes(QRectF(29.4, 0.0, 38.2, 14.1), ocr::Enhance::Upscale,
        //                                                     kOcrScore);
        //     for (int j = 0; j < isAttackData.size(); ++j)
        //     {
        //         QJsonObject item = isAttackData[i].toObject();
        //         QString text = item["text"].toString();
        //         if (text.contains("进攻中"))
        //         {
        //             isAttack = true;
        //             break;
        //         }
        //     }
        //
        //     if (isAttack)
        //     {
        //         break;
        //     }
        //     else
        //     {
        //         Logger::log(QString("狭间暗域【集结中】..."));
        //     }
        //
        //     if (i == 98)
        //     {
        //         Logger::log(QString("狭间暗域等待超时..."));
        //         return false;
        //     }
        // }
        // Logger::log(QString("狭间暗域【战斗开始】"));
        //
        // if (actions.ocrRecognizesAndClick("战报", 0.55, true, QRectF(86.0, 32.9, 14.0, 45.6), ocr::Enhance::Upscale).
        //             isEmpty())
        // {
        //     Logger::log(QString("点击【战报】失败"));
        //     return false;
        // }
        //
        // waitRandomWithEventProcessing(1500, 200);
        //
        // // 按配置选中的区域顺序（4 选 2）取对应 ROI 点击
        // const QStringList& allRegions = narrowDomainAllRegions();
        // const QVector<QRectF>& areaRects = getAreaRectF();
        // const int regionCount = qMin(narrowConfig.regions.size(), kNarrowDomainRegionPickCount);
        //
        // //TODO 注意此处无法判断区域是否已经被清除
        // //先打第一个区域的首领
        // const QString& regionName = narrowConfig.regions.at(0);
        // const int regionIndex = allRegions.indexOf(regionName);
        // if (regionIndex < 0 || regionIndex >= areaRects.size())
        // {
        //     Logger::log(QStringLiteral("狭间暗域区域:【%1】未找到对应ROI").arg(regionName));
        //     return false;
        // }
        // Logger::log(QStringLiteral("狭间暗域点击区域:【%1】").arg(regionName));
        // if (actions.clickInRoi(areaRects.at(regionIndex), kRandomClick).isEmpty())
        // {
        //     Logger::log(QStringLiteral("点击区域:【%1】失败").arg(regionName));
        //     return false;
        // }
        //
        // waitRandomWithEventProcessing(1500, 200);
        //
        // //TODO 注意此处无法判断目标是否已经被击败
        // const QRectF leaderRectF = getLeaderRectF().at(0);
        // if (actions.clickInRoi(leaderRectF, kRandomClick).isEmpty())
        // {
        //     Logger::log(QStringLiteral("点击%1【首领】失败").arg(regionName));
        //     return false;
        // }
        // waitRandomWithEventProcessing(1500, 200);
        //
        // //点击前往
        // if (actions.opencvRecognizesAndClick(screenshotPath + "narrow-domain-goto.png", 0.65, true, true).isEmpty())
        // {
        //     Logger::log(QString("无法识别到【前往】按钮"));
        //     return false;
        // }
        //
        // waitRandomWithEventProcessing(1500, 200);
        //
        // if (actions.yoloRecognizesAndClick(0.60, false, "common-btn-yellow_confirm").isEmpty())
        // {
        //     Logger::log(QString("无法识别到【确定】按钮"));
        //     // return false;
        // }
        //
        // bool hasItArrived = false;
        // for (int i = 1; i <= 20 && TaskRunner::instance().isRunning(); ++i)
        // {
        //     Logger::log(QString("正在移动到首领位置...(%1/20)").arg(i));
        //     waitWithEventProcessing(2000);
        //     if (!actions.opencvRecognizesAndClick(screenshotPath + "narrow-domain-challenge.png", 0.65, true, true).
        //                  isEmpty())
        //     {
        //         Logger::log(QString("点击【挑战】按钮"));
        //         hasItArrived = true;
        //         break;
        //     }
        // }
        // if (!hasItArrived)
        // {
        //     Logger::log(QString("超时未抵达到首领位置，狭间暗域任务结束"));
        // }
        //
        // //判断是否进入战斗
        // bool isEngageInBattle = false;
        // for (int i = 0; i < 8 && TaskRunner::instance().isRunning(); ++i)
        // {
        //     //先等1秒
        //     waitWithEventProcessing(1000);
        //     if (actions.yoloContainsLabels(0.45, {"common-exit-battle"}, false))
        //     {
        //         Logger::log(QString("已进入战斗场景"));
        //         isEngageInBattle = true;
        //         break;
        //     }
        // }
        // if (!isEngageInBattle)
        // {
        //     Logger::log(QString("等待进入战斗场景超时"));
        //     return false;
        // }

        //等待分数达到阈值主动退出，超时3分钟也执行退出
        // 档位数据单位万；tier 为 0 时取自定义数值，再除以战斗次数 2 与识别到的分数对比
        const int leaderThreshold = narrowDomainResolvedWan(narrowConfig.leader, NarrowDomainRole::Leader) / 2;
        bool isQualified = false;
        for (int i = 0; i < 100 && TaskRunner::instance().isRunning(); ++i)
        {
            waitWithEventProcessing(2000);
            const int currentScore = getCurrentScore();
            Logger::log(QString("当前分数：%1").arg(currentScore));
            if (currentScore >= 0 && currentScore > leaderThreshold * 1000 / 2)
            {
                Logger::log(QString("准备退出战斗"));
                waitRandomWithEventProcessing(1500, 200);

                GameWindow::instance().postKey(VK_ESCAPE);
                waitRandomWithEventProcessing(500, 100);
                GameWindow::instance().postKey(VK_RETURN);
                break;
            }
            Logger::log(QString("战斗中...(%1/100)").arg(i));
            if (i == 99)
            {
                isQualified = true;
            }
        }
        if (!isQualified)
        {
            Logger::log(QString("战斗超时，且分数未达标"));
        }

        //TODO 退出战斗...
        //正常都是战斗胜利，不会出现失败
        for (int i = 0; i < 5; ++i)
        {
            // if (actions.opencvContains())
            // {
            //
            // }
        }

        return true;
    }

    // 注册为系统方案：TaskRunner 按注册表调度（注册方式见 ScenarioRegistry.h）
    REGISTER_SCENARIO("SYSTEM_NARROW_DOMAIN", executeNarrowDomain, nullptr, false)
} // namespace scenarios
