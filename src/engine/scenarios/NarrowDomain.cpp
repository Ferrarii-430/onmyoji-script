#include "src/engine/scenarios/NarrowDomain.h"
#include "src/engine/scenarios/ScenarioRegistry.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QString>
#include <QStringList>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

#include <opencv2/imgproc.hpp>

#include "NarrowDomainScoreTemplates.h"
#include "src/core/AppPaths.h"
#include "src/core/EventLoopUtils.h"
#include "src/core/Logger.h"
#include "src/core/ProfileStore.h"
#include "src/core/SettingManager.h"
#include "src/engine/ScriptActions.h"
#include "src/engine/TaskRunner.h"
#include "src/game/GameWindow.h"
#include "src/game/capture/CaptureService.h"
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

        // 读取当前成绩：
        // 「当前成绩」下面的数字是金色美术字（combat/num0.png ~ combat/num9.png，
        // 与怪物血条等级数字同一套图集），不是 UiTextReader 能扫到的 TTF 文本节点，
        // 因此不能按「找离文案最近的纯数字文本记录」去读。
        // 这里直接从游戏截图里分割出每个金色数字，归一化后与 0~9 模板比对，
        // 再按 x 坐标从左到右拼接成完整分数。失败返回 -1。
        struct RecognizedDigit
        {
            int x = 0; // 组件中心 x（ROI 内坐标）
            int y = 0; // 组件中心 y（ROI 内坐标）
            int height = 0; // 组件高度
            int digit = -1;
            int diff = 0;
        };

        int getCurrentScoreFromScreen()
        {
            const cv::Mat frame = capture::captureGameWindow();
            if (frame.empty() || frame.cols < 320 || frame.rows < 200)
            {
                Logger::log(QStringLiteral("当前成绩识别失败：无法获取游戏画面"));
                return -1;
            }

            // 成绩数字固定在左上角「当前成绩」文案下方，只扫描这一带即可；
            // 放宽到 0.11~0.28 行高可兼容不同窗口高度/标题栏裁剪差异。
            const int rx0 = std::clamp(static_cast<int>(frame.cols * 0.01), 0, frame.cols);
            const int rx1 = std::clamp(static_cast<int>(frame.cols * 0.38), 0, frame.cols);
            const int ry0 = std::clamp(static_cast<int>(frame.rows * 0.11), 0, frame.rows);
            const int ry1 = std::clamp(static_cast<int>(frame.rows * 0.28), 0, frame.rows);
            const int roiW = rx1 - rx0;
            const int roiH = ry1 - ry0;
            if (roiW < 40 || roiH < 20) return -1;

            // 金色数字：高 R、中高 G、低 B，且 R/B 差值明显。
            // 背景/绿色/蓝色技能特效都不满足，普通 UI 白字（R≈G≈B）也不满足。
            cv::Mat roiMask(roiH, roiW, CV_8UC1, cv::Scalar(0));
            for (int y = 0; y < roiH; ++y)
            {
                const cv::Vec3b* row = frame.ptr<cv::Vec3b>(ry0 + y);
                uchar* maskRow = roiMask.ptr<uchar>(y);
                for (int x = 0; x < roiW; ++x)
                {
                    const cv::Vec3b& px = row[rx0 + x];
                    const int B = px[0];
                    const int G = px[1];
                    const int R = px[2];
                    if (R > 170 && G > 120 && R - B > 60 && G - B > 20)
                    {
                        maskRow[x] = 255;
                    }
                }
            }

            cv::Mat labels;
            cv::Mat stats;
            cv::Mat centroids;
            const int labelCount = cv::connectedComponentsWithStats(roiMask, labels, stats,
                                                                    centroids, 8, CV_32S);
            if (labelCount <= 1)
            {
                Logger::log(QStringLiteral("当前成绩识别失败：未找到金色数字"));
                return -1;
            }

            // 连通域尺寸过滤：成绩数字在当前分辨率下高度约为画面高度的 4.5%~5.5%，
            // 宽约 1.2%~2.4%；「当前成绩」文案的字高只有约 2.5%，会被这里过滤掉。
            const int minH = std::max(12, static_cast<int>(frame.rows * 0.032));
            const int maxH = std::max(minH + 4, static_cast<int>(frame.rows * 0.085));
            const int minW = std::max(6, static_cast<int>(frame.cols * 0.008));
            const int maxW = std::max(minW + 4, static_cast<int>(frame.cols * 0.036));

            constexpr int kTw = narrow_domain_score_templates::kTemplateWidth;
            constexpr int kTh = narrow_domain_score_templates::kTemplateHeight;
            constexpr int kMaxMatchDiff = 95; // 同类跨截图差异约 0~45，不同数字最小约 132

            std::vector<RecognizedDigit> digits;
            for (int i = 1; i < labelCount; ++i)
            {
                const int w = stats.at<int>(i, cv::CC_STAT_WIDTH);
                const int h = stats.at<int>(i, cv::CC_STAT_HEIGHT);
                const int area = stats.at<int>(i, cv::CC_STAT_AREA);
                if (w < minW || w > maxW || h < minH || h > maxH || area < 40) continue;
                if (h < w * 1.05) continue; // 数字都是竖长形；过滤横向装饰条
                const int x = stats.at<int>(i, cv::CC_STAT_LEFT);
                const int y = stats.at<int>(i, cv::CC_STAT_TOP);

                // 取出当前连通域的 0/255 剪裁图
                cv::Mat crop(h, w, CV_8UC1, cv::Scalar(0));
                for (int yy = 0; yy < h; ++yy)
                {
                    const int* labelRow = labels.ptr<int>(y + yy);
                    uchar* dst = crop.ptr<uchar>(yy);
                    for (int xx = 0; xx < w; ++xx)
                    {
                        if (labelRow[x + xx] == i) dst[xx] = 255;
                    }
                }

                // 等比缩放后居中贴到 20x28 画布，二值化到 0/255
                const double scale = std::min(static_cast<double>(kTw) / w,
                                              static_cast<double>(kTh) / h);
                const int nw = std::max(1, static_cast<int>(std::lround(w * scale)));
                const int nh = std::max(1, static_cast<int>(std::lround(h * scale)));
                cv::Mat resized;
                cv::resize(crop, resized, cv::Size(nw, nh), 0, 0, cv::INTER_LINEAR);

                std::array<uint8_t, kTw * kTh> glyph{};
                const int ox = (kTw - nw) / 2;
                const int oy = (kTh - nh) / 2;
                for (int yy = 0; yy < nh; ++yy)
                {
                    const uchar* src = resized.ptr<uchar>(yy);
                    for (int xx = 0; xx < nw; ++xx)
                    {
                        if (src[xx] >= 128)
                        {
                            glyph[(oy + yy) * kTw + (ox + xx)] = 255;
                        }
                    }
                }

                int bestDigit = -1;
                int bestDiff = std::numeric_limits<int>::max();
                for (const auto& tmpl : narrow_domain_score_templates::kDigitTemplates)
                {
                    int diff = 0;
                    for (int p = 0; p < kTw * kTh; ++p)
                    {
                        if ((glyph[p] != 0) != (tmpl.bits[p] != 0)) ++diff;
                    }
                    if (diff < bestDiff)
                    {
                        bestDiff = diff;
                        bestDigit = tmpl.digit - '0';
                    }
                }
                if (bestDigit < 0 || bestDiff > kMaxMatchDiff) continue;

                RecognizedDigit item;
                item.x = std::clamp(x + w / 2, 0, roiW - 1);
                item.y = std::clamp(y + h / 2, 0, roiH - 1);
                item.height = h;
                item.digit = bestDigit;
                item.diff = bestDiff;
                digits.push_back(item);
            }

            if (digits.empty())
            {
                Logger::log(QStringLiteral("当前成绩识别失败：未匹配到数字模板"));
                return -1;
            }

            // 同一行的数字才属于同一个分数：按 x 排序后按 y 中心/间距聚成若干组，
            // 取数字个数最多的一组（并列取最左的一组，成绩在左上角）。
            std::sort(digits.begin(), digits.end(),
                      [](const RecognizedDigit& a, const RecognizedDigit& b) { return a.x < b.x; });

            std::vector<RecognizedDigit> bestCluster;
            std::vector<RecognizedDigit> current;
            for (const RecognizedDigit& d : digits)
            {
                bool sameRow = current.empty();
                if (!sameRow)
                {
                    const int dy = std::abs(d.y - current.back().y);
                    const int refH = std::max(d.height, current.back().height);
                    const int dx = d.x - current.back().x;
                    sameRow = (dy <= refH * 0.6) && (dx <= refH * 2.2);
                }
                if (!sameRow)
                {
                    if (bestCluster.empty() || current.size() > bestCluster.size())
                    {
                        bestCluster = current;
                    }
                    current.clear();
                }
                current.push_back(d);
            }
            if (bestCluster.empty() || current.size() > bestCluster.size())
            {
                bestCluster = current;
            }
            if (bestCluster.empty()) return -1;

            int value = 0;
            QString text;
            for (const RecognizedDigit& d : bestCluster)
            {
                if (value > (std::numeric_limits<int>::max() - d.digit) / 10) return -1;
                value = value * 10 + d.digit;
                text.append(QChar('0' + d.digit));
            }

            Logger::log(QString("当前成绩识别: %1（模板匹配 [%2]，%3 位）")
                        .arg(value)
                        .arg(text)
                        .arg(bestCluster.size()));
            return value;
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

        // 获取当前成绩：优先用画面模板识别金色美术字数字（稳定、不依赖 OCR），
        // 模板识别失败时再回退 OCR。返回 -1 表示均失败。
        int getCurrentScore()
        {
            const int screenScore = getCurrentScoreFromScreen();
            if (screenScore >= 0) return screenScore;

            Logger::log(QStringLiteral("当前成绩模板识别失败，回退 OCR"));
            const QJsonArray scoreData = actions.ocrRecognizes(QRectF(0.0, 15.0, 30.4, 7.6),
                                                               ocr::Enhance::Upscale | ocr::Enhance::AutoInvert |
                                                               ocr::Enhance::Grayscale,
                                                               kOcrScore);
            if (scoreData.isEmpty())
            {
                Logger::log(QStringLiteral("当前成绩OCR未识别到数据"));
                return -1;
            }

            const QString text = scoreData[0].toObject()["text"].toString();
            const int score = parseScoreText(text);
            if (score >= 0) return score;

            Logger::log(QString("当前成绩OCR识别异常: [%1]").arg(text));
            return -1;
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

    namespace
    {
        const QVector<QRectF>& targetRectsForRole(NarrowDomainRole role)
        {
            switch (role)
            {
            case NarrowDomainRole::Leader:
                return getLeaderRectF();
            case NarrowDomainRole::ViceLeader:
                return getViceLeaderRectF();
            case NarrowDomainRole::Elite:
                return getEliteRectF();
            }
            return getLeaderRectF();
        }

        // 点击【式神录】并切换到指定御魂/队伍预设；失败返回 false（已记录日志）
        bool switchLineupSoulPreset(const QString& schemeName, const QString& lineupName)
        {
            if (actions.ocrRecognizesAndClick("式神录", 0.55, true, QRectF(86.0, 32.9, 14.0, 45.6),
                                              ocr::Enhance::Upscale).isEmpty())
            {
                Logger::log(QString("点击【式神录】失败"));
                return false;
            }

            waitRandomWithEventProcessing(2500, 200);

            // 切换御魂/队伍预设流程
            return utils::SoulPresetSwitcher::switchSoulPreset(schemeName, lineupName);
        }
    }

    bool challengeNarrowDomainTarget(int regionIndex, NarrowDomainRole role, int targetIndex, int battleCount)
    {
        const QStringList& allRegions = narrowDomainAllRegions();
        const QVector<QRectF>& areaRects = getAreaRectF();
        if (regionIndex < 0 || regionIndex >= areaRects.size())
        {
            Logger::log(QStringLiteral("狭间暗域区域索引:【%1】无效").arg(regionIndex));
            return false;
        }

        const QString roleLabel = narrowDomainRoleLabel(role);
        if (battleCount <= 0)
        {
            Logger::log(QStringLiteral("狭间暗域%1战斗次数:【%2】无效").arg(roleLabel).arg(battleCount));
            return false;
        }

        const QVector<QRectF>& targetRects = targetRectsForRole(role);
        if (targetIndex < 0 || targetIndex >= targetRects.size())
        {
            Logger::log(QStringLiteral("狭间暗域%1索引:【%2】无效").arg(roleLabel).arg(targetIndex));
            return false;
        }

        const QString& regionName = allRegions.at(regionIndex);
        const QRectF targetRectF = targetRects.at(targetIndex);

        if (actions.ocrRecognizesAndClick("战报", 0.55, true, QRectF(86.0, 32.9, 14.0, 45.6), ocr::Enhance::Upscale).
                    isEmpty())
        {
            Logger::log(QString("点击【战报】失败"));
            return false;
        }

        waitRandomWithEventProcessing(1500, 200);

        //TODO 注意此处无法判断区域是否已经被清除
        Logger::log(QStringLiteral("狭间暗域点击区域:【%1】").arg(regionName));
        if (actions.clickInRoi(areaRects.at(regionIndex), kRandomClick).isEmpty())
        {
            Logger::log(QStringLiteral("点击区域:【%1】失败").arg(regionName));
            return false;
        }

        waitRandomWithEventProcessing(1500, 200);

        //TODO 注意此处无法判断目标是否已经被击败，但是后续流程跟不上会直接停止任务
        if (actions.clickInRoi(targetRectF, kRandomClick).isEmpty())
        {
            Logger::log(QStringLiteral("点击%1【%2】失败").arg(regionName, roleLabel));
            return false;
        }
        waitWithEventProcessing(500);
        //目标已被击破
        if (actions.ocrContainsText("目标已被击破", kOcrScore, QRectF(19.6, 16.0, 72.8, 74.2), ocr::Enhance::Upscale))
        {
            Logger::log(QStringLiteral("点击%1【%2】已被击破，无法挑战").arg(regionName, roleLabel));
            return false;
        }
        waitRandomWithEventProcessing(1500, 200);

        //点击前往
        if (actions.opencvRecognizesAndClick(screenshotPath + "narrow-domain-goto.png", 0.65, true, true).isEmpty())
        {
            Logger::log(QString("无法识别到【前往】按钮"));
            return false;
        }

        waitRandomWithEventProcessing(1500, 200);

        if (actions.yoloRecognizesAndClick(0.60, false, "common-btn-yellow_confirm").isEmpty())
        {
            Logger::log(QString("无法识别到【确定】按钮"));
            // return false;
        }

        bool hasItArrived = false;
        for (int i = 1; i <= 20 && TaskRunner::instance().isRunning(); ++i)
        {
            Logger::log(QString("正在移动到%1位置...(%2/20)").arg(roleLabel).arg(i));
            waitWithEventProcessing(2000);
            if (!actions.opencvRecognizesAndClick(screenshotPath + "narrow-domain-challenge.png", 0.65, true, true).
                         isEmpty())
            {
                Logger::log(QString("点击【挑战】按钮"));
                hasItArrived = true;
                break;
            }
        }
        if (!hasItArrived)
        {
            Logger::log(QString("超时未抵达到%1位置，狭间暗域任务结束").arg(roleLabel));
        }

        //判断是否进入战斗
        bool isEngageInBattle = false;
        for (int i = 0; i < 8 && TaskRunner::instance().isRunning(); ++i)
        {
            //先等1秒
            waitWithEventProcessing(1000);
            if (actions.yoloContainsLabels(0.45, {"common-exit-battle"}, false))
            {
                Logger::log(QString("已进入战斗场景"));
                waitRandomWithEventProcessing(1500, 200);
                //有准备就点 没有不用管
                if (!actions.opencvRecognizesAndClick(screenshotPath + "battle-ready.png", 0.65, true, true).isEmpty())
                {
                    Logger::log(QString("点击【准备】"));
                    waitRandomWithEventProcessing(1500, 200);
                }
                isEngageInBattle = true;
                break;
            }
        }
        if (!isEngageInBattle)
        {
            Logger::log(QString("等待进入战斗场景超时"));
            return false;
        }

        //等待分数达到阈值主动退出，超时3分钟也执行退出
        // 档位数据单位万；tier 为 0 时取自定义数值，再除以该等级本轮战斗次数与识别到的分数对比
        const NarrowDomainConfig narrowConfig = loadNarrowDomainConfig();
        const int roleThreshold =
            narrowDomainResolvedWan(narrowDomainRoleConfig(narrowConfig, role), role) / battleCount;
        bool isQualified = false;
        for (int i = 0; i < 100 && TaskRunner::instance().isRunning(); ++i)
        {
            waitWithEventProcessing(2000);
            const int currentScore = getCurrentScore(); //没试过他能不能识别出0
            Logger::log(QString("当前分数：%1").arg(currentScore));
            if (currentScore >= 0 && currentScore > roleThreshold * 1000 / 2)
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

        //正常都是战斗胜利，不会出现失败
        if (!utils::retryUntilSuccess(5, 1000, [&]
        {
            return actions.opencvContains(screenshotPath + "battle-victory.png", 0.65, true);
        }))
        {
            Logger::log(QString("等待战斗结束超时，任务结束"));
            return false;
        }

        waitRandomWithEventProcessing(1500, 200);

        if (!actions.opencvRecognizesAndClick(screenshotPath + "battle-victory.png", 0.65, true, true).isEmpty())
        {
            Logger::log(QString("结算【胜利】"));
            return true;
        }

        waitRandomWithEventProcessing(2500, 200);

        if (!utils::retryUntilSuccess(5, 1000, [&]
        {
            return actions.yoloContainsLabels(0.65, {"common-exit-yellow", "common-chat"}, false);
        }))
        {
            Logger::log(QString("退出结算界面超时，任务结束"));
            return false;
        }
        waitWithEventProcessing(1000);
        Logger::log(QStringLiteral("挑战完成：区域=%1（区域索引%2）、类型=%3（类型索引%4）、目标索引%5、战斗次数%6")
                    .arg(regionName)
                    .arg(regionIndex)
                    .arg(roleLabel)
                    .arg(static_cast<int>(role))
                    .arg(targetIndex)
                    .arg(battleCount));

        return true;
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

        // 当前已生效的阵容名称（空表示尚未切换/未知）
        QString currentLineupName;

        // 按目标角色检查是否需要切换阵容/御魂：
        // 1) 未开启 autoSwitchLineup 直接跳过；
        // 2) 该角色配置的阵容名称为空直接跳过；
        // 3) 目标阵容与当前阵容相同直接跳过；
        // 否则点击【式神录】执行御魂/预设切换，成功后更新当前阵容名称。
        auto switchLineupIfNeeded = [&](NarrowDomainRole role) -> bool
        {
            if (!autoSwitchLineup)
            {
                return true;
            }
            const QString& targetLineupName = narrowDomainRoleConfig(narrowConfig, role).lineupName;
            if (targetLineupName.isEmpty())
            {
                Logger::log(QStringLiteral("狭间暗域%1未配置阵容名称，跳过切换御魂")
                            .arg(narrowDomainRoleLabel(role)));
                return true;
            }
            if (targetLineupName == currentLineupName)
            {
                Logger::log(QStringLiteral("狭间暗域%1阵容【%2】与当前一致，无需切换御魂")
                            .arg(narrowDomainRoleLabel(role), targetLineupName));
                return true;
            }

            Logger::log(QStringLiteral("狭间暗域切换%1阵容：【%2】->【%3】")
                        .arg(narrowDomainRoleLabel(role),
                             currentLineupName.isEmpty() ? QStringLiteral("当前未知") : currentLineupName,
                             targetLineupName));
            if (!switchLineupSoulPreset(schemeName, targetLineupName))
            {
                Logger::log(QStringLiteral("狭间暗域切换%1阵容【%2】失败")
                            .arg(narrowDomainRoleLabel(role), targetLineupName));
                return false;
            }
            currentLineupName = targetLineupName;
            return true;
        };

        // 战斗开始前先为首领切换阵容/御魂（沿用原流程时机）
        if (!switchLineupIfNeeded(NarrowDomainRole::Leader))
        {
            return false;
        }

        bool isAttack = false;
        for (int i = 0; i < 99; ++i)
        {
            waitWithEventProcessing(3000);
            QJsonArray isAttackData = actions.ocrRecognizes(QRectF(29.4, 0.0, 38.2, 14.1), ocr::Enhance::Upscale,
                                                            kOcrScore);
            for (int j = 0; j < isAttackData.size(); ++j)
            {
                QJsonObject item = isAttackData[i].toObject();
                QString text = item["text"].toString();
                if (text.contains("进攻中"))
                {
                    isAttack = true;
                    break;
                }
            }

            if (isAttack)
            {
                break;
            }
            else
            {
                Logger::log(QString("狭间暗域【集结中】..."));
            }

            if (i == 98)
            {
                Logger::log(QString("狭间暗域等待超时..."));
                return false;
            }
        }
        Logger::log(QString("狭间暗域【战斗开始】"));

        // 按配置选中的区域顺序（4 选 2）取对应 ROI 点击
        const QStringList& allRegions = narrowDomainAllRegions();
        const QVector<QRectF>& areaRects = getAreaRectF();
        QVector<int> regionIndices;
        const int regionCount = qMin(narrowConfig.regions.size(), kNarrowDomainRegionPickCount);
        for (int i = 0; i < regionCount; ++i)
        {
            const QString& regionName = narrowConfig.regions.at(i);
            const int regionIndex = allRegions.indexOf(regionName);
            if (regionIndex < 0 || regionIndex >= areaRects.size())
            {
                Logger::log(QStringLiteral("狭间暗域区域:【%1】未找到对应ROI").arg(regionName));
                return false;
            }
            regionIndices.append(regionIndex);
        }
        if (regionIndices.isEmpty())
        {
            Logger::log(QStringLiteral("狭间暗域未配置可挑战区域"));
            return false;
        }

        // 挑战顺序：先全部区域的首领，再全部区域的精英，最后全部区域的副将；
        // 每个区域内按目标 index 升序挑战。战斗次数 = 区域数 × 每区域该等级目标数。
        constexpr NarrowDomainRole kChallengeOrder[] = {
            NarrowDomainRole::Leader,
            NarrowDomainRole::Elite,
            NarrowDomainRole::ViceLeader,
        };
        for (NarrowDomainRole role : kChallengeOrder)
        {
            const int targetCount = targetRectsForRole(role).size();
            const int battleCount = regionIndices.size() * targetCount;
            Logger::log(QStringLiteral("狭间暗域开始挑战%1（共%2场）")
                            .arg(narrowDomainRoleLabel(role))
                            .arg(battleCount));
            // 首领已在战斗开始前处理；切换挑战精英/副将时按需切换阵容与御魂
            if (role != NarrowDomainRole::Leader && !switchLineupIfNeeded(role))
            {
                return false;
            }
            for (int regionIndex : regionIndices)
            {
                for (int targetIndex = 0; targetIndex < targetCount; ++targetIndex)
                {
                    if (!TaskRunner::instance().isRunning())
                    {
                        return false;
                    }
                    if (!challengeNarrowDomainTarget(regionIndex, role, targetIndex, battleCount))
                    {
                        return false;
                    }
                }
            }
        }
        return true;
    }

    // 注册为系统方案：TaskRunner 按注册表调度（注册方式见 ScenarioRegistry.h）
    REGISTER_SCENARIO("SYSTEM_NARROW_DOMAIN", executeNarrowDomain, nullptr, false)
} // namespace scenarios
