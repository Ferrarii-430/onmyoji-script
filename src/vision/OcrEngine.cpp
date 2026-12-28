#include "src/vision/OcrEngine.h"

#include <QDebug>
#include <QJsonArray>
#include <QJsonObject>
#include <QString>

#include <mutex>

#include "src/core/AppPaths.h"
#include "src/core/Logger.h"
#include "src/core/SettingManager.h"
#include "src/vision/ocr/OcrLite.h"

namespace vision {

namespace {

// OCR 推理的全局串行锁。
// OcrLite 内部持有 ONNX session 与若干中间缓冲，detect() 不是可重入的：
// 多个标签页的任务线程同时识别会踩同一份状态，表现为结果错乱甚至崩溃。
// 单次识别耗时几十毫秒，排队代价远小于出错的排查成本。
std::mutex& ocrMutex()
{
    static std::mutex mutex;
    return mutex;
}

// 推理参数默认值与原 RapidOCR-json.exe 的调用参数保持一致（见旧 QProcess 实现与 cmd.txt），
// 其中 maxSideLen / boxScoreThresh / boxThresh / unClipRatio 可在设置中调整，运行时从全局配置读取。
constexpr int kOcrNumThread = 4;

// OCR 引擎单例：模型常驻，只加载一次；加载失败抛异常并保持未初始化，下次调用重试。
// 调用方必须持有 ocrMutex()（初始化与推理共用同一把锁）。
OcrLite& ocrLite()
{
    static OcrLite lite;
    static bool initialized = false;
    if (!initialized) {
        lite.setNumThread(kOcrNumThread);
        const QString modelsPath = AppPaths::instance().rapidOCRModelsPath();
        lite.initModels((modelsPath + AppPaths::instance().rapidOCRDetPath()).toStdString(),
                        (modelsPath + AppPaths::instance().rapidOCRClsPath()).toStdString(),
                        (modelsPath + AppPaths::instance().rapidOCRRecPath()).toStdString(),
                        (modelsPath + AppPaths::instance().rapidOCRKeysPath()).toStdString());
        initialized = true;
        // Logger::log(QString("进程内RapidOCR模型加载完成"));
    }
    return lite;
}

// OcrResult -> 与 exe stdout JSON 同构的 QJsonObject
QJsonObject ocrResultToJson(const OcrResult& result)
{
    QJsonArray dataArray;
    for (const auto& block : result.textBlocks) {
        QJsonObject item;
        QJsonArray box;
        for (const auto& point : block.boxPoint) {
            QJsonArray p;
            p.append(point.x);
            p.append(point.y);
            box.append(p);
        }
        item["box"] = box;
        item["score"] = static_cast<double>(block.boxScore);
        item["text"] = QString::fromStdString(block.text);
        dataArray.append(item);
    }
    QJsonObject root;
    root["data"] = dataArray;
    return root;
}

} // namespace

bool initInProcessOcr()
{
    std::lock_guard<std::mutex> lock(ocrMutex());
    try {
        ocrLite();
        return true;
    } catch (const Ort::Exception& e) {
        qWarning() << "PP-OCRv6 模型加载失败:" << e.what();
        Logger::log(QString("PP-OCRv6 模型加载失败: %1").arg(e.what()));
        return false;
    } catch (const std::exception& e) {
        qWarning() << "PP-OCRv6 引擎初始化异常:" << e.what();
        Logger::log(QString("PP-OCRv6 引擎初始化异常: %1").arg(e.what()));
        return false;
    }
}

QJsonObject runRapidOCR(const cv::Mat& image, int padding)
{
    if (image.empty()) {
        return QJsonObject();
    }

    // 多会话并发时在此排队，保证 OcrLite 内部状态不被同时访问
    std::lock_guard<std::mutex> lock(ocrMutex());

    try {
        cv::Mat bgr;
        if (image.channels() == 1) {
            cv::cvtColor(image, bgr, cv::COLOR_GRAY2BGR);
        } else if (image.channels() == 4) {
            cv::cvtColor(image, bgr, cv::COLOR_BGRA2BGR);
        } else {
            bgr = image;
        }
        const int maxSideLen = SETTING_CONFIG.getOcrMaxSideLen();
        const float boxScoreThresh = static_cast<float>(SETTING_CONFIG.getOcrBoxScoreThresh());
        const float boxThresh = static_cast<float>(SETTING_CONFIG.getOcrBoxThresh());
        const float unClipRatio = static_cast<float>(SETTING_CONFIG.getOcrUnclipRatio());
        const OcrResult result = ocrLite().detect(bgr, padding, maxSideLen,
                                                   boxScoreThresh, boxThresh, unClipRatio,
                                                   /*doAngle=*/false, /*mostAngle=*/false);
        return ocrResultToJson(result);
    } catch (const Ort::Exception& e) {
        qWarning() << "OCR推理失败:" << e.what();
        return QJsonObject();
    } catch (const std::exception& e) {
        qWarning() << "OCR推理异常:" << e.what();
        return QJsonObject();
    }
}

} // namespace vision
