#include "src/engine/scenarios/NarrowDomain.h"
#include "src/engine/scenarios/ScenarioRegistry.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QRandomGenerator>
#include <QString>
#include <QStringList>

#include "src/core/AppPaths.h"
#include "src/core/EventLoopUtils.h"
#include "src/core/Logger.h"
#include "src/core/ProfileStore.h"
#include "src/engine/ScriptActions.h"
#include "src/engine/TaskRunner.h"
#include "src/game/GameWindow.h"
#include "src/utils/ScenarioHelpers.h"
#include "src/vision/Geometry.h"

using core::waitWithEventProcessing;
using core::waitRandomWithEventProcessing;

namespace scenarios {

namespace {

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

} // namespace

bool executeNarrowDomain()
{
    Logger::log(QString("系统方案-狭间暗域：流程尚未实现（模板目录: %1）").arg(screenshotPath));

    // 运行配置按方案 id 读取，取不到时用默认值兜底；
    // 需要自定义参数时先在 config.json 该方案的 systemConfig 里加 key
    // const QString configId = currentItem.id;
    // const int exampleValue = getSystemConfigValue(configId, "exampleKey", 10).toInt(10);

    // 常用写法：
    // 模板图点击：actions.opencvRecognizesAndClick(screenshotPath + "narrow-domain-xxx.png", 0.65, true, false);
    // OCR 点击：  actions.ocrRecognizesAndClick("确定", kOcrScore, kRandomClick, QRectF(), ocr::Enhance::Upscale);
    // YOLO 判断：  actions.yoloContainsLabels(kYoloScore, {"common-exit-battle"}, false);
    // 可被停止打断的轮询等待：
    // for (int i = 0; i < kPollCount && TaskRunner::instance().isRunning(); ++i) {
    //     waitRandomWithEventProcessing(kPollInterval, 300);
    // }

    bool isAttack = false;
    for (int i = 0; i < 99; ++i)
    {
        waitWithEventProcessing(3000);
        QJsonArray isAttackData = actions.ocrRecognizes(QRectF(29.4, 0.0, 38.2, 14.1), ocr::Enhance::Upscale);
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
        } else
        {
            Logger::log(QString("狭间暗域【集结中】..."));
        }

        if (i == 98)
        {
            Logger::log(QString("狭间暗域等待超时..."));
            return false;
        }
    }
    Logger::log(QString("狭间暗【战斗开始】"));



    return false;
}

// 注册为系统方案：TaskRunner 按注册表调度（注册方式见 ScenarioRegistry.h）
REGISTER_SCENARIO("SYSTEM_NARROW_DOMAIN", executeNarrowDomain, nullptr, false)

} // namespace scenarios
