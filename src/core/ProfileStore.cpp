//
// Created by CZY on 2025/9/30.
//

#include "src/core/ProfileStore.h"
#include <qcoreapplication.h>
#include "string"
#include <QDateTime>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QImage>
#include <QSaveFile>
#include <QString>

#include "src/core/AppPaths.h"
#include "src/core/AppVersion.h"
#include "src/core/Logger.h"
#include "src/vision/TemplateMatcher.h"
#include "src/vision/TemplateRef.h"

// 线程局部的方案上下文（声明见 ProfileStore.h）。
// 只在这里定义一份，各线程首次访问时各自构造。
thread_local QJsonArray m_configArray;
thread_local ItemInfo currentItem;

// 原子写入配置 JSON：QSaveFile 先写临时文件，commit() 时自动刷盘并原子替换目标文件。
// 直接 WriteOnly 截断重写时进程被杀/断电会留下写了一半的损坏文件，导致所有方案丢失。
static bool saveJsonAtomically(const QString& filePath, const QJsonArray& rootArray)
{
    QSaveFile file(filePath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        Logger::log("写入 JSON 文件失败: " + filePath);
        return false;
    }
    QJsonDocument newDoc(rootArray);
    file.write(newDoc.toJson(QJsonDocument::Indented));
    if (!file.commit()) {
        Logger::log("写入 JSON 文件失败: " + filePath);
        return false;
    }
    return true;
}



QString getPathByRecognitionImg(const std::string &configId, const std::string &fileName)
{
    // 统一走 AppPaths：带 8.3 短路径转换，中文安装路径下与其它资源路径行为一致
    QString basePath = AppPaths::instance().screenshotPath()
                     + QString::fromStdString(configId);

    // 确保目录存在
    QDir dir(basePath);
    if (!dir.exists()) {
        dir.mkpath("."); // 创建所有必要的父目录
    }

    // 拼接完整文件路径
    QString fullPath = basePath + "/" + QString::fromStdString(fileName);
    return fullPath;
}

// 往配置文件里追加一个对象
void addConfigToJsonFile(const QString &filePath, const QString &name)
{
    QJsonArray rootArray = m_configArray;

    // 2. 构造新对象
    QJsonObject newObj;
    newObj["id"]   = QUuid::createUuid().toString(QUuid::WithoutBraces);  // UUID
    newObj["name"] = name;
    newObj["visible"] = true;  // 新增方案默认在列表中显示
    newObj["type"] = "normal";
    newObj["steps"] = QJsonArray();  // 空数组

    // 3. 插入到数组里
    rootArray.append(newObj);

    // 4. 写回文件
    if (saveJsonAtomically(filePath, rootArray)) {
        Logger::log("已成功写入新配置: " + name);
    }
}

bool removeConfigById(const QString &filePath, const QString &idToRemove)
{
    QFile file(filePath);
    if (!file.exists()) {
        Logger::log("JSON 文件不存在: " + filePath);
        return false;
    }

    QJsonArray rootArray = m_configArray;

    // 2. 遍历删除
    bool removed = false;
    for (int i = 0; i < rootArray.size(); ++i) {
        QJsonObject obj = rootArray[i].toObject();
        if (obj["id"].toString() == idToRemove) {
            rootArray.removeAt(i);
            removed = true;
            break;
        }
    }

    if (!removed) {
        Logger::log("未找到指定 ID: " + idToRemove);
        return false;
    }

    // 3. 写回文件
    if (saveJsonAtomically(filePath, rootArray)) {
        Logger::log("已删除 ID=" + idToRemove + " 的配置");
        return true;
    }
    return false;
}


// imagePath 只允许是文件路径。历史配置里可能残留内联 base64（旧实现保存
// 失败时直接 return 留下的），这里统一规范成 data URI：运行期据此走内存
// 解码，而不会把它当成 11 万字符的路径交给 QFileInfo（Qt6Core 崩溃点）。
static QJsonValue normalizeImagePathField(const QJsonValue& value)
{
    if (!value.isString()) {
        return value;
    }
    const QString s = value.toString();
    if (!vision::looksLikeInlineImage(s)) {
        return value;
    }
    Logger::log(QStringLiteral("步骤 imagePath 仍是内联图（%1 字符），已规范为 data URI；"
                               "建议在编辑器里重新保存该步骤以落盘为 PNG")
                    .arg(s.size()));
    return QJsonValue(vision::normalizeImageRef(s));
}

// 往配置文件里追加一个对象 - 添加方案内容
void addConfigToJsonFile(const QString &filePath, const QString &configId, const QJsonObject& json)
{
    QJsonArray rootArray = m_configArray;


    //2.遍历找到对应的方案ID下标
    bool hasConfigId = false;
    for (int i = 0; i < rootArray.size(); ++i) {
        QJsonObject obj = rootArray[i].toObject();

        QString idInJsonClean = cleanString(obj["id"].toString());
        QString configIdClean = cleanString(configId);
        if (idInJsonClean.compare(configIdClean, Qt::CaseInsensitive) == 0) {
            //构造新对象
            QJsonObject newObj;
            newObj["stepsId"]    = safeValue(json, "stepsId");
            newObj["taskName"]   = safeValue(json, "taskName");
            newObj["type"]       = safeValue(json, "type");
            newObj["score"]      = safeValue(json, "score");
            newObj["ocrText"]    = safeValue(json, "ocrText");
            newObj["randomClick"]= safeValue(json, "randomClick");
            newObj["colorCheck"] = safeValue(json, "colorCheck");
            newObj["imagePath"]  = normalizeImagePathField(safeValue(json, "image"));
            newObj["captureWidth"]  = safeValue(json, "captureWidth");
            newObj["captureHeight"] = safeValue(json, "captureHeight");
            newObj["time"]       = safeValue(json, "time");
            newObj["randomWait"] = safeValue(json, "randomWait");
            newObj["offsetTime"] = safeValue(json, "offsetTime");
            newObj["jumpStepsId"] = safeValue(json, "jumpStepsId");
            newObj["identifyErrorHandle"] = safeValue(json, "identifyErrorHandle");
            newObj["yoloLabel"]  = safeValue(json, "yoloLabel");
            newObj["ocrRoiX"]    = safeValue(json, "ocrRoiX");
            newObj["ocrRoiY"]    = safeValue(json, "ocrRoiY");
            newObj["ocrRoiW"]    = safeValue(json, "ocrRoiW");
            newObj["ocrRoiH"]    = safeValue(json, "ocrRoiH");
            newObj["ocrEnhance"] = safeValue(json, "ocrEnhance");
            newObj["clickRoiX"]   = safeValue(json, "clickRoiX");
            newObj["clickRoiY"]   = safeValue(json, "clickRoiY");
            newObj["clickRoiW"]   = safeValue(json, "clickRoiW");
            newObj["clickRoiH"]   = safeValue(json, "clickRoiH");
            newObj["excludeLeft"]   = safeValue(json, "excludeLeft");
            newObj["excludeRight"]  = safeValue(json, "excludeRight");
            newObj["excludeTop"]    = safeValue(json, "excludeTop");
            newObj["excludeBottom"] = safeValue(json, "excludeBottom");
            newObj["autoCancelCollab"] = safeValue(json, "autoCancelCollab");
            newObj["swipeFromX"] = safeValue(json, "swipeFromX");
            newObj["swipeFromY"] = safeValue(json, "swipeFromY");
            newObj["swipeToX"]   = safeValue(json, "swipeToX");
            newObj["swipeToY"]   = safeValue(json, "swipeToY");
            newObj["swipeDurationMs"] = safeValue(json, "swipeDurationMs");
            newObj["swipeFromMode"] = safeValue(json, "swipeFromMode");
            newObj["swipeFromRectX"] = safeValue(json, "swipeFromRectX");
            newObj["swipeFromRectY"] = safeValue(json, "swipeFromRectY");
            newObj["swipeFromRectW"] = safeValue(json, "swipeFromRectW");
            newObj["swipeFromRectH"] = safeValue(json, "swipeFromRectH");
            newObj["swipeFromOcrText"] = safeValue(json, "swipeFromOcrText");
            newObj["swipeFromOcrScore"] = safeValue(json, "swipeFromOcrScore");
            newObj["swipeFromOcrRoiX"] = safeValue(json, "swipeFromOcrRoiX");
            newObj["swipeFromOcrRoiY"] = safeValue(json, "swipeFromOcrRoiY");
            newObj["swipeFromOcrRoiW"] = safeValue(json, "swipeFromOcrRoiW");
            newObj["swipeFromOcrRoiH"] = safeValue(json, "swipeFromOcrRoiH");
            newObj["swipeFromOcrEnhance"] = safeValue(json, "swipeFromOcrEnhance");
            newObj["swipeFromImage"] = normalizeImagePathField(safeValue(json, "swipeFromImage"));
            newObj["swipeFromOcvScore"] = safeValue(json, "swipeFromOcvScore");
            newObj["swipeFromColorCheck"] = safeValue(json, "swipeFromColorCheck");
            newObj["swipeFromCaptureWidth"] = safeValue(json, "swipeFromCaptureWidth");
            newObj["swipeFromCaptureHeight"] = safeValue(json, "swipeFromCaptureHeight");
            newObj["swipeFromYoloLabel"] = safeValue(json, "swipeFromYoloLabel");
            newObj["swipeFromYoloScore"] = safeValue(json, "swipeFromYoloScore");
            newObj["swipeToMode"] = safeValue(json, "swipeToMode");
            newObj["swipeToRectX"] = safeValue(json, "swipeToRectX");
            newObj["swipeToRectY"] = safeValue(json, "swipeToRectY");
            newObj["swipeToRectW"] = safeValue(json, "swipeToRectW");
            newObj["swipeToRectH"] = safeValue(json, "swipeToRectH");
            newObj["swipeToOcrText"] = safeValue(json, "swipeToOcrText");
            newObj["swipeToOcrScore"] = safeValue(json, "swipeToOcrScore");
            newObj["swipeToOcrRoiX"] = safeValue(json, "swipeToOcrRoiX");
            newObj["swipeToOcrRoiY"] = safeValue(json, "swipeToOcrRoiY");
            newObj["swipeToOcrRoiW"] = safeValue(json, "swipeToOcrRoiW");
            newObj["swipeToOcrRoiH"] = safeValue(json, "swipeToOcrRoiH");
            newObj["swipeToOcrEnhance"] = safeValue(json, "swipeToOcrEnhance");
            newObj["swipeToImage"] = normalizeImagePathField(safeValue(json, "swipeToImage"));
            newObj["swipeToOcvScore"] = safeValue(json, "swipeToOcvScore");
            newObj["swipeToColorCheck"] = safeValue(json, "swipeToColorCheck");
            newObj["swipeToCaptureWidth"] = safeValue(json, "swipeToCaptureWidth");
            newObj["swipeToCaptureHeight"] = safeValue(json, "swipeToCaptureHeight");
            newObj["swipeToYoloLabel"] = safeValue(json, "swipeToYoloLabel");
            newObj["swipeToYoloScore"] = safeValue(json, "swipeToYoloScore");

            //获取原来的 steps 数组并修改
            QJsonArray stepsArray = obj.value("steps").toArray();
            stepsArray.append(newObj);

            //写回到 obj
            obj["steps"] = stepsArray;

            //写回到 rootArray
            rootArray[i] = obj;

            hasConfigId = true;
            break;
        }
    }

    // 写回文件
    if (hasConfigId) {
        if (saveJsonAtomically(filePath, rootArray)) {
            Logger::log("已成功写入新配置: " + json["taskName"].toString());
        }
    } else {
        Logger::log("未找到 configId: " + configId);
    }
}


// 更新配置文件中的步骤对象 - 更新方案内容
void updateConfigInJsonFile(const QString &filePath, const QString &configId, const QJsonObject& json) {
    QJsonArray rootArray = m_configArray;


    // 2. 遍历找到对应的方案ID和步骤ID
    bool hasConfigId = false;
    bool hasStepsId = false;
    for (int i = 0; i < rootArray.size(); ++i) {
        QJsonObject obj = rootArray[i].toObject();

        QString idInJsonClean = cleanString(obj["id"].toString());
        QString configIdClean = cleanString(configId);
        if (idInJsonClean.compare(configIdClean, Qt::CaseInsensitive) == 0) {
            hasConfigId = true;

            // 获取steps数组
            QJsonArray stepsArray = obj.value("steps").toArray();

            // 遍历steps数组找到对应的stepsId
            for (int j = 0; j < stepsArray.size(); ++j) {
                QJsonObject stepObj = stepsArray[j].toObject();
                if (stepObj["stepsId"].toString() == json["stepsId"].toString()) {
                    // 更新步骤对象
                    QJsonObject updatedStep;
                    updatedStep["stepsId"]    = safeValue(json, "stepsId");
                    updatedStep["taskName"]   = safeValue(json, "taskName");
                    updatedStep["type"]       = safeValue(json, "type");
                    updatedStep["score"]      = safeValue(json, "score");
                    updatedStep["ocrText"]    = safeValue(json, "ocrText");
                    updatedStep["randomClick"]= safeValue(json, "randomClick");
                    updatedStep["colorCheck"] = safeValue(json, "colorCheck");
                    updatedStep["imagePath"]  = normalizeImagePathField(safeValue(json, "image"));
                    updatedStep["captureWidth"]  = safeValue(json, "captureWidth");
                    updatedStep["captureHeight"] = safeValue(json, "captureHeight");
                    updatedStep["time"]       = safeValue(json, "time");
                    updatedStep["randomWait"] = safeValue(json, "randomWait");
                    updatedStep["offsetTime"] = safeValue(json, "offsetTime");
                    updatedStep["jumpStepsId"] = safeValue(json, "jumpStepsId");
                    updatedStep["identifyErrorHandle"] = safeValue(json, "identifyErrorHandle");
                    updatedStep["yoloLabel"]  = safeValue(json, "yoloLabel");
                    updatedStep["ocrRoiX"]    = safeValue(json, "ocrRoiX");
                    updatedStep["ocrRoiY"]    = safeValue(json, "ocrRoiY");
                    updatedStep["ocrRoiW"]    = safeValue(json, "ocrRoiW");
                    updatedStep["ocrRoiH"]    = safeValue(json, "ocrRoiH");
                    updatedStep["ocrEnhance"] = safeValue(json, "ocrEnhance");
                    updatedStep["clickRoiX"]   = safeValue(json, "clickRoiX");
                    updatedStep["clickRoiY"]   = safeValue(json, "clickRoiY");
                    updatedStep["clickRoiW"]   = safeValue(json, "clickRoiW");
                    updatedStep["clickRoiH"]   = safeValue(json, "clickRoiH");
                    updatedStep["excludeLeft"]   = safeValue(json, "excludeLeft");
                    updatedStep["excludeRight"]  = safeValue(json, "excludeRight");
                    updatedStep["excludeTop"]    = safeValue(json, "excludeTop");
                    updatedStep["excludeBottom"] = safeValue(json, "excludeBottom");
                    updatedStep["autoCancelCollab"] = safeValue(json, "autoCancelCollab");
                    updatedStep["swipeFromX"] = safeValue(json, "swipeFromX");
                    updatedStep["swipeFromY"] = safeValue(json, "swipeFromY");
                    updatedStep["swipeToX"]   = safeValue(json, "swipeToX");
                    updatedStep["swipeToY"]   = safeValue(json, "swipeToY");
                    updatedStep["swipeDurationMs"] = safeValue(json, "swipeDurationMs");
                    updatedStep["swipeFromMode"] = safeValue(json, "swipeFromMode");
                    updatedStep["swipeFromRectX"] = safeValue(json, "swipeFromRectX");
                    updatedStep["swipeFromRectY"] = safeValue(json, "swipeFromRectY");
                    updatedStep["swipeFromRectW"] = safeValue(json, "swipeFromRectW");
                    updatedStep["swipeFromRectH"] = safeValue(json, "swipeFromRectH");
                    updatedStep["swipeFromOcrText"] = safeValue(json, "swipeFromOcrText");
                    updatedStep["swipeFromOcrScore"] = safeValue(json, "swipeFromOcrScore");
                    updatedStep["swipeFromOcrRoiX"] = safeValue(json, "swipeFromOcrRoiX");
                    updatedStep["swipeFromOcrRoiY"] = safeValue(json, "swipeFromOcrRoiY");
                    updatedStep["swipeFromOcrRoiW"] = safeValue(json, "swipeFromOcrRoiW");
                    updatedStep["swipeFromOcrRoiH"] = safeValue(json, "swipeFromOcrRoiH");
                    updatedStep["swipeFromOcrEnhance"] = safeValue(json, "swipeFromOcrEnhance");
                    updatedStep["swipeFromImage"] = normalizeImagePathField(safeValue(json, "swipeFromImage"));
                    updatedStep["swipeFromOcvScore"] = safeValue(json, "swipeFromOcvScore");
                    updatedStep["swipeFromColorCheck"] = safeValue(json, "swipeFromColorCheck");
                    updatedStep["swipeFromCaptureWidth"] = safeValue(json, "swipeFromCaptureWidth");
                    updatedStep["swipeFromCaptureHeight"] = safeValue(json, "swipeFromCaptureHeight");
                    updatedStep["swipeFromYoloLabel"] = safeValue(json, "swipeFromYoloLabel");
                    updatedStep["swipeFromYoloScore"] = safeValue(json, "swipeFromYoloScore");
                    updatedStep["swipeToMode"] = safeValue(json, "swipeToMode");
                    updatedStep["swipeToRectX"] = safeValue(json, "swipeToRectX");
                    updatedStep["swipeToRectY"] = safeValue(json, "swipeToRectY");
                    updatedStep["swipeToRectW"] = safeValue(json, "swipeToRectW");
                    updatedStep["swipeToRectH"] = safeValue(json, "swipeToRectH");
                    updatedStep["swipeToOcrText"] = safeValue(json, "swipeToOcrText");
                    updatedStep["swipeToOcrScore"] = safeValue(json, "swipeToOcrScore");
                    updatedStep["swipeToOcrRoiX"] = safeValue(json, "swipeToOcrRoiX");
                    updatedStep["swipeToOcrRoiY"] = safeValue(json, "swipeToOcrRoiY");
                    updatedStep["swipeToOcrRoiW"] = safeValue(json, "swipeToOcrRoiW");
                    updatedStep["swipeToOcrRoiH"] = safeValue(json, "swipeToOcrRoiH");
                    updatedStep["swipeToOcrEnhance"] = safeValue(json, "swipeToOcrEnhance");
                    updatedStep["swipeToImage"] = normalizeImagePathField(safeValue(json, "swipeToImage"));
                    updatedStep["swipeToOcvScore"] = safeValue(json, "swipeToOcvScore");
                    updatedStep["swipeToColorCheck"] = safeValue(json, "swipeToColorCheck");
                    updatedStep["swipeToCaptureWidth"] = safeValue(json, "swipeToCaptureWidth");
                    updatedStep["swipeToCaptureHeight"] = safeValue(json, "swipeToCaptureHeight");
                    updatedStep["swipeToYoloLabel"] = safeValue(json, "swipeToYoloLabel");
                    updatedStep["swipeToYoloScore"] = safeValue(json, "swipeToYoloScore");

                    // 替换原来的步骤对象
                    stepsArray[j] = updatedStep;

                    // 更新配置对象的steps数组
                    obj["steps"] = stepsArray;
                    // 更新根数组
                    rootArray[i] = obj;

                    hasStepsId = true;
                    break;
                }
            }
            break;
        }
    }

    // 写回文件
    if (hasConfigId && hasStepsId) {
        if (saveJsonAtomically(filePath, rootArray)) {
            Logger::log("已成功更新配置: " + json["taskName"].toString());
        }
    } else if (!hasConfigId) {
        Logger::log("未找到 configId: " + configId);
    } else {
        Logger::log("未找到 stepsId: " + json["stepsId"].toString());
    }
}


// 读取某方案完整的 systemConfig 数组(含控件描述)
QJsonArray getSystemConfig(const QString &configId)
{
    const QString target = cleanString(configId);
    for (const QJsonValue &val : m_configArray) {
        if (!val.isObject()) {
            continue;
        }
        QJsonObject obj = val.toObject();
        if (cleanString(obj["id"].toString()).compare(target, Qt::CaseInsensitive) == 0) {
            return obj.value("systemConfig").toArray();
        }
    }
    return QJsonArray();
}

// 读取某方案顶层 tip 字段(方案功能使用说明)，无则返回空字符串
QString getSystemTip(const QString &configId)
{
    const QString target = cleanString(configId);
    for (const QJsonValue &val : m_configArray) {
        if (!val.isObject()) {
            continue;
        }
        QJsonObject obj = val.toObject();
        if (cleanString(obj["id"].toString()).compare(target, Qt::CaseInsensitive) == 0) {
            return obj.value("tip").toString();
        }
    }
    return QString();
}

// 按 key 读取某方案的配置值(只取 value)，找不到返回 defaultValue
QJsonValue getSystemConfigValue(const QString &configId, const QString &key,
                                const QJsonValue &defaultValue)
{
    const QJsonArray systemConfig = getSystemConfig(configId);
    for (const QJsonValue &item : systemConfig) {
        QJsonObject field = item.toObject();
        if (field["key"].toString() == key) {
            return field.value("value");
        }
    }
    return defaultValue;
}

// 更新某方案某 key 的配置值并写回文件(只改 value)
void updateSystemConfigValue(const QString &filePath, const QString &configId,
                             const QString &key, const QJsonValue &value)
{
    QJsonArray rootArray = m_configArray;
    const QString target = cleanString(configId);

    bool updated = false;
    for (int i = 0; i < rootArray.size(); ++i) {
        QJsonObject obj = rootArray[i].toObject();
        if (cleanString(obj["id"].toString()).compare(target, Qt::CaseInsensitive) != 0) {
            continue;
        }

        QJsonArray systemConfig = obj.value("systemConfig").toArray();
        for (int j = 0; j < systemConfig.size(); ++j) {
            QJsonObject field = systemConfig[j].toObject();
            if (field["key"].toString() == key) {
                field["value"] = value;
                systemConfig[j] = field;
                updated = true;
                break;
            }
        }
        obj["systemConfig"] = systemConfig;
        rootArray[i] = obj;
        break;
    }

    if (!updated) {
        Logger::log("未找到 systemConfig 项: " + configId + " / " + key);
        return;
    }

    // 同步内存并写回文件
    m_configArray = rootArray;
    if (saveJsonAtomically(filePath, rootArray)) {
        Logger::log("已更新系统方案配置: " + key);
    }
}

// 批量更新某方案的一组配置值并写回文件(只改 value)，用于「存为默认值」
bool updateSystemConfigValues(const QString &filePath, const QString &configId,
                              const QJsonObject &values)
{
    QJsonArray rootArray = m_configArray;
    const QString target = cleanString(configId);

    for (int i = 0; i < rootArray.size(); ++i) {
        QJsonObject obj = rootArray[i].toObject();
        if (cleanString(obj["id"].toString()).compare(target, Qt::CaseInsensitive) != 0) {
            continue;
        }

        QJsonArray systemConfig = obj.value("systemConfig").toArray();
        for (int j = 0; j < systemConfig.size(); ++j) {
            QJsonObject field = systemConfig[j].toObject();
            const QString key = field["key"].toString();
            if (values.contains(key)) {
                field["value"] = values.value(key);
                systemConfig[j] = field;
            }
        }
        obj["systemConfig"] = systemConfig;
        rootArray[i] = obj;

        // 同步内存并写回文件
        m_configArray = rootArray;
        if (saveJsonAtomically(filePath, rootArray)) {
            Logger::log(QString("已更新系统方案默认值: %1 项").arg(values.size()));
            return true;
        }
        return false;
    }

    Logger::log("未找到系统方案: " + configId);
    return false;
}

// ------------------------------
// 超鬼王专属：鬼王列表配置(bossConfig)
// ------------------------------
QJsonArray getBossConfig(const QString &configId)
{
    const QString target = cleanString(configId);
    for (const QJsonValue &val : m_configArray) {
        if (!val.isObject()) {
            continue;
        }
        const QJsonObject obj = val.toObject();
        if (cleanString(obj["id"].toString()).compare(target, Qt::CaseInsensitive) == 0) {
            return obj.value("bossConfig").toArray();
        }
    }
    return QJsonArray();
}

QJsonObject findBossConfig(const QString &configId, const QString &bossName)
{
    for (const QJsonValue &val : getBossConfig(configId)) {
        const QJsonObject entry = val.toObject();
        if (entry.value("bossName").toString() == bossName) {
            return entry;
        }
    }
    return QJsonObject();
}

void updateBossConfig(const QString &filePath, const QString &configId, const QJsonArray &list)
{
    QJsonArray rootArray = m_configArray;
    const QString target = cleanString(configId);

    bool updated = false;
    for (int i = 0; i < rootArray.size(); ++i) {
        QJsonObject obj = rootArray[i].toObject();
        if (cleanString(obj["id"].toString()).compare(target, Qt::CaseInsensitive) != 0) {
            continue;
        }
        // 整份数组覆盖写：顺序即界面顺序，空数组表示清空
        obj["bossConfig"] = list;
        rootArray[i] = obj;
        updated = true;
        break;
    }

    if (!updated) {
        Logger::log("未找到 bossConfig 所属方案: " + configId);
        return;
    }

    // 同步内存并写回文件
    m_configArray = rootArray;
    if (saveJsonAtomically(filePath, rootArray)) {
        Logger::log(QString("已保存鬼王配置: %1（共 %2 条）")
                        .arg(configId.left(8)).arg(list.size()));
    }
}

// ------------------------------
// 狭间暗域专属：狭间配置(narrowDomainConfig)
// ------------------------------
QJsonObject getNarrowDomainConfig(const QString &configId)
{
    const QString target = cleanString(configId);
    for (const QJsonValue &val : m_configArray) {
        if (!val.isObject()) {
            continue;
        }
        const QJsonObject obj = val.toObject();
        if (cleanString(obj["id"].toString()).compare(target, Qt::CaseInsensitive) == 0) {
            return obj.value("narrowDomainConfig").toObject();
        }
    }
    return QJsonObject();
}

void updateNarrowDomainConfig(const QString &filePath, const QString &configId,
                              const QJsonObject &config)
{
    QJsonArray rootArray = m_configArray;
    const QString target = cleanString(configId);

    bool updated = false;
    for (int i = 0; i < rootArray.size(); ++i) {
        QJsonObject obj = rootArray[i].toObject();
        if (cleanString(obj["id"].toString()).compare(target, Qt::CaseInsensitive) != 0) {
            continue;
        }
        // 整份对象覆盖写：区域与三档首领配置一起保存
        obj["narrowDomainConfig"] = config;
        rootArray[i] = obj;
        updated = true;
        break;
    }

    if (!updated) {
        Logger::log("未找到 narrowDomainConfig 所属方案: " + configId);
        return;
    }

    // 同步内存并写回文件
    m_configArray = rootArray;
    if (saveJsonAtomically(filePath, rootArray)) {
        Logger::log(QString("已保存狭间配置: %1").arg(configId.left(8)));
    }
}

// ------------------------------
// 配置导出 / 导入（带版本校验）
// ------------------------------
QString exportConfigToFile(const QString &targetFilePath)
{
    if (targetFilePath.isEmpty()) {
        return QStringLiteral("导出路径为空");
    }

    // 导出包装格式：{ app, appVersion, configVersion, exportedAt, programs:[...] }，
    // programs 为 config.json 的原始数组内容；版本号供导入时做兼容校验
    QJsonObject wrapper;
    wrapper["app"] = QStringLiteral("onmyoji-script");
    wrapper["appVersion"] = APP_VERSION;
    wrapper["configVersion"] = kConfigVersion;
    wrapper["exportedAt"] = QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd hh:mm:ss"));
    wrapper["programs"] = getLastConfigJSON(); // 先 refreshConfig 再取，保证导出最新内容

    QSaveFile file(targetFilePath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        return QStringLiteral("无法打开导出文件: %1").arg(targetFilePath);
    }
    QJsonDocument doc(wrapper);
    file.write(doc.toJson(QJsonDocument::Indented));
    if (!file.commit()) {
        return QStringLiteral("写入导出文件失败: %1").arg(targetFilePath);
    }

    Logger::log(QStringLiteral("配置导出成功: %1（共 %2 个方案，配置版本 v%3）")
                    .arg(targetFilePath)
                    .arg(wrapper["programs"].toArray().size())
                    .arg(kConfigVersion));
    return QString();
}

QString importConfigFromFile(const QString &sourceFilePath)
{
    QFile file(sourceFilePath);
    if (!file.exists()) {
        return QStringLiteral("导入文件不存在: %1").arg(sourceFilePath);
    }
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return QStringLiteral("无法打开导入文件: %1").arg(sourceFilePath);
    }
    const QByteArray data = file.readAll();
    file.close();

    const QJsonDocument doc = QJsonDocument::fromJson(data);
    if (doc.isNull()) {
        return QStringLiteral("文件不是有效的 JSON: %1").arg(sourceFilePath);
    }

    // 兼容两种导入格式：
    // 1. 本程序导出的包装对象 { configVersion, programs:[...] }
    // 2. 裸数组：旧版/手工备份的 config.json 原文，视为无版本的低版本配置
    QJsonArray programs;
    int fileVersion = 0;
    if (doc.isArray()) {
        programs = doc.array();
    } else if (doc.isObject()) {
        const QJsonObject wrapper = doc.object();
        fileVersion = wrapper["configVersion"].toInt(0);
        programs = wrapper["programs"].toArray();
    } else {
        return QStringLiteral("无法识别的配置格式（既不是数组也不是对象）");
    }

    // 版本校验：高于程序支持的版本可能包含未知语义的字段，直接拒绝
    if (fileVersion > kConfigVersion) {
        return QStringLiteral("配置版本过高（文件 v%1 > 程序支持 v%2），请先升级程序后再导入")
                   .arg(fileVersion).arg(kConfigVersion);
    }

    // 基本校验：每个方案必须是带非空 id 的对象，防止误导入任意 JSON 破坏配置
    for (const QJsonValue &val : programs) {
        if (!val.isObject() || val.toObject()["id"].toString().isEmpty()) {
            return QStringLiteral("配置内容无效：存在缺少 id 的方案条目");
        }
    }

    const QString configPath = AppPaths::instance().configPath();

    // 导入前备份当前配置，出问题可用 config.json.bak 手动还原
    if (QFile::exists(configPath)) {
        const QString backupPath = configPath + QStringLiteral(".bak");
        QFile::remove(backupPath);
        if (!QFile::copy(configPath, backupPath)) {
            return QStringLiteral("备份当前配置失败，已取消导入（原配置未改动）");
        }
    }

    if (!saveJsonAtomically(configPath, programs)) {
        return QStringLiteral("写入配置文件失败（原配置未改动）");
    }

    refreshConfig();

    if (fileVersion < kConfigVersion) {
        Logger::log(QStringLiteral("已导入低版本配置（文件 v%1，程序 v%2），缺失字段将按各处默认值处理")
                        .arg(fileVersion).arg(kConfigVersion));
    }

    // 模板图片不随 config.json 导出，引用模板的步骤需要手动补齐图片
    int imageRefs = 0;
    for (const QJsonValue &val : programs) {
        for (const QJsonValue &stepVal : val.toObject()["steps"].toArray()) {
            if (!stepVal.toObject()["imagePath"].toString().isEmpty()) {
                ++imageRefs;
            }
        }
    }
    if (imageRefs > 0) {
        Logger::log(QStringLiteral("提示：共 %1 个步骤引用 OpenCV 模板图片，模板不随配置导出，"
                                   "请手动拷贝 src/resource/screenshot 下的对应模板文件").arg(imageRefs));
    }

    Logger::log(QStringLiteral("配置导入成功: %1（共 %2 个方案，原配置已备份为 config.json.bak）")
                    .arg(sourceFilePath).arg(programs.size()));
    return QString();
}

QJsonValue safeValue(const QJsonObject &obj, const QString &key) {
    if (!obj.contains(key) || obj.value(key).isNull()) {
        return QJsonValue::Null;
    }
    const QJsonValue val = obj.value(key);
    if (val.isString() && val.toString().isEmpty()) return QJsonValue::Null;
    if (val.isDouble() && qIsNaN(val.toDouble())) return QJsonValue::Null;
    if (val.isBool()) return val; // 布尔类型直接返回
    return val;
}

// 把步骤 JSON 里的 image（内联图或旧版裸 base64）落盘成 <stepsId>.png，
// 并把 image 字段改写为文件名。
//
// 关键约束：无论如何都不能让 base64 留在 image 字段里。旧实现在解码/保存
// 失败时直接 return，image 仍是 11 万字符的 base64，随后被写成 imagePath，
// 运行期 QFileInfo::absoluteFilePath() 会崩在 Qt6Core（0xC0000005）。
// 现在的策略是「失败即清空」：宁可在编辑器里提示重新截图，也不能让坏数据
// 进入执行链路。
void saveBase64ImageToFile(QJsonObject &data) {
    const QString image = data.value("image").toString();
    QString stepsId = data.value("stepsId").toString();

    if (image.isEmpty() || stepsId.isEmpty()) {
        qWarning() << "image 或 stepsId 为空，无法保存";
        return;
    }

    // stepsId 直接参与文件名，剔除路径分隔符/穿越，避免写出目录外
    stepsId.remove(QLatin1Char('/')).remove(QLatin1Char('\\')).remove(QStringLiteral(".."));
    if (stepsId.isEmpty()) {
        qWarning() << "stepsId 非法，无法保存模板图片";
        data["image"] = QJsonValue::Null;
        return;
    }

    // 已经是落盘后的文件名/绝对路径，无需重复解码
    if (!vision::looksLikeInlineImage(image)) {
        return;
    }

    // 1. 解码（data URI 与裸 base64 都支持，且必须是可识别的图片）
    const QByteArray bytes = vision::decodeInlineImage(image);
    QImage img;
    if (bytes.isEmpty() || !img.loadFromData(bytes)) {
        Logger::log(QStringLiteral("模板图片解码失败（%1 字节），已清空该步骤的 image，"
                                   "请重新截图后保存")
                        .arg(bytes.size()));
        data["image"] = QJsonValue::Null;
        return;
    }

    // 2. 确定目录（统一走 AppPaths：带 8.3 短路径转换）
    const QString dirPath = AppPaths::instance().screenshotPath();
    if (!QDir().mkpath(dirPath)) {
        Logger::log(QStringLiteral("创建模板目录失败：%1，已清空该步骤的 image").arg(dirPath));
        data["image"] = QJsonValue::Null;
        return;
    }

    // 3. 图片保存路径（dirPath 已带尾部斜杠）
    const QString filePath = dirPath + stepsId + QStringLiteral(".png");
    if (!img.save(filePath, "PNG")) {
        Logger::log(QStringLiteral("模板图片保存失败：%1，已清空该步骤的 image").arg(filePath));
        data["image"] = QJsonValue::Null;
        return;
    }

    qDebug() << "图片保存成功：" << filePath;

    // 4. 保存模板截取分辨率侧载（供后续按模板原生分辨率匹配）
    const int captureWidth = data.value("captureWidth").toInt(0);
    const int captureHeight = data.value("captureHeight").toInt(0);
    if (captureWidth > 0 && captureHeight > 0) {
        vision::saveTemplateCaptureSize(filePath, cv::Size(captureWidth, captureHeight));
        Logger::log(QString("已保存模板侧载分辨率: %1x%2 -> %3.json")
                    .arg(captureWidth).arg(captureHeight).arg(filePath));
    } else {
        Logger::log(QString("[WARN] 模板截取分辨率无效(%1x%2)，未生成侧载文件，将使用默认1920x1080基准")
                    .arg(captureWidth).arg(captureHeight));
    }

    // 5. 写回文件名到 JSON（imagePath 只允许是路径，不允许是内联数据）
    data["image"] = stepsId + QStringLiteral(".png");
}

QString cleanString(const QString &s) {
    QString result = s;
    // 去掉空格、回车、换行、制表符
    result.remove(QRegularExpression("[\\s\\r\\n\\t]+"));
    // 去掉零宽空格等 Unicode 控制字符
    result.remove(QRegularExpression("[\u200B-\u200D\uFEFF]"));
    return result;
}


bool removeConfigById(const QString &filePath, const QString &configId, const QString &stepsId)
{
    QFile file(filePath);
    if (!file.exists()) {
        Logger::log("JSON 文件不存在: " + filePath);
        return false;
    }

    QJsonArray rootArray = m_configArray;

    // 遍历删除
    bool hasConfigId = false;
    bool hasStepsId = false;
    QString imagePathToDelete; // 存储要删除的图片路径

    for (int i = 0; i < rootArray.size(); ++i) {
        QJsonObject rootArrayObj = rootArray[i].toObject();
        if (rootArrayObj["id"].toString() == configId) {
            QJsonArray stepsArray = rootArrayObj["steps"].toArray();
            hasConfigId = true;

            for (int j = 0; j < stepsArray.size(); ++j) {
                QJsonObject stepsObj = stepsArray[j].toObject();
                if (stepsObj["stepsId"].toString() == stepsId) {
                    // 找到对应的stepsId，获取 imagePath
                    if (stepsObj.contains("imagePath") && !stepsObj["imagePath"].isNull()) {
                        imagePathToDelete = stepsObj["imagePath"].toString();
                        // 只处理合法文件路径：历史配置里可能是内联 base64，
                        // 拼出来的「路径」毫无意义，也不该拿去做文件操作
                        QString invalidReason;
                        if (!imagePathToDelete.isEmpty()
                            && vision::isValidTemplatePath(imagePathToDelete, &invalidReason)) {
                            QString savePath =
                                AppPaths::instance().screenshotPath() + imagePathToDelete;
                            QFile imageFile(savePath);
                            if (imageFile.exists()) {
                                if (imageFile.remove()) {
                                    Logger::log("已删除图片文件: " + savePath);
                                } else {
                                    Logger::log("删除图片文件失败: " + savePath);
                                }
                            } else {
                                Logger::log("图片文件不存在: " + savePath);
                            }
                        } else if (!imagePathToDelete.isEmpty()) {
                            Logger::log(QStringLiteral("步骤图片不是文件路径，跳过删除（%1）")
                                            .arg(invalidReason));
                        }
                    }

                    // 从 stepsArray 中删除该步骤
                    stepsArray.removeAt(j);

                    // 写回到 obj
                    rootArrayObj["steps"] = stepsArray;

                    // 写回到 rootArray
                    rootArray[i] = rootArrayObj;

                    hasStepsId = true;
                    break;
                }
            }
        }

        if (hasConfigId && hasStepsId)
        {
            break;
        }
    }

    if (!hasConfigId) {
        Logger::log("未找到指定 ConfigId: " + configId);
        return false;
    }

    if (!hasStepsId) {
        Logger::log("未找到指定 StepsId: " + stepsId);
        return false;
    }

    // 写回文件
    if (saveJsonAtomically(filePath, rootArray)) {
        Logger::log("已删除 stepsId=" + stepsId + " 的配置");
        return true;
    }
    return false;
}

//更新方案名称
void updateProgrammeContent(const QString &filePath, const QString &configId, const QString &name)
{
    if (configId.isEmpty())
    {
        Logger::log(QString("当前未选择方案"));
        return;
    }

    QJsonArray rootArray = m_configArray;


    bool hasConfigId = false;
    for (int i = 0; i < rootArray.size(); ++i)
    {
        QJsonObject obj = rootArray[i].toObject();
        if (obj["id"].toString() == configId)
        {
            obj["name"] = name;//更新
            hasConfigId = true;

            //回写
            rootArray[i] = obj;

            break;
        }
    }

    // 写回文件
    if (hasConfigId) {
        if (saveJsonAtomically(filePath, rootArray)) {
            Logger::log("已成功更新配置: " + name);
        }
    } else {
        Logger::log("未找到 configId: " + configId);
    }
}

bool moveProgramme(const QString &filePath, const QString &configId, const int stepsIndex, const bool status)
{
    QFile file(filePath);
    if (!file.exists()) {
        Logger::log("JSON 文件不存在: " + filePath);
        return false;
    }

    QJsonArray rootArray = m_configArray;

    // 遍历数据后移动
    bool hasConfigId = false;
    bool hasStepsId = false;
    for (int i = 0; i < rootArray.size(); ++i) {
        QJsonObject rootArrayObj = rootArray[i].toObject();
        if (rootArrayObj["id"].toString() == configId) {
            hasConfigId = true;
            QJsonArray stepsArray = rootArrayObj["steps"].toArray();

            // 检查 stepsIndex 是否有效
            if (stepsIndex < 0 || stepsIndex >= stepsArray.size()) {
                Logger::log("stepsIndex 超出范围: " + QString::number(stepsIndex));
                return false;
            }

            hasStepsId = true;

            // 在这里上移或者下移stepsIndex对应的下标数据
            if (status) {
                // status为true表示上移
                if (stepsIndex > 0) {
                    // 交换当前元素和前一个元素
                    QJsonValue currentStep = stepsArray[stepsIndex];
                    QJsonValue prevStep = stepsArray[stepsIndex - 1];

                    stepsArray[stepsIndex] = prevStep;
                    stepsArray[stepsIndex - 1] = currentStep;

                    Logger::log(QString("步骤【 %1 】上移成功").arg(currentStep["taskName"].toString()));
                } else {
                    Logger::log(QString("已经是第一个步骤，无法上移"));
                    return false;
                }
            } else {
                // status为false表示下移
                if (stepsIndex < stepsArray.size() - 1) {
                    // 交换当前元素和后一个元素
                    QJsonValue currentStep = stepsArray[stepsIndex];
                    QJsonValue nextStep = stepsArray[stepsIndex + 1];

                    stepsArray[stepsIndex] = nextStep;
                    stepsArray[stepsIndex + 1] = currentStep;

                    Logger::log(QString("步骤【 %1 】下移成功").arg(currentStep["taskName"].toString()));
                } else {
                    Logger::log(QString("已经是最后一个步骤，无法下移"));
                    return false;
                }
            }

            // 更新 steps 数组
            rootArrayObj["steps"] = stepsArray;
            rootArray[i] = rootArrayObj;
            break;
        }
    }

    if (!hasConfigId) {
        Logger::log("未找到指定 ConfigId: " + configId);
        return false;
    }

    if (!hasStepsId) {
        Logger::log("未找到指定 stepsIndex 的下标数据: " + QString::number(stepsIndex));
        return false;
    }

    // 写回文件
    if (saveJsonAtomically(filePath, rootArray)) {
        // Logger::log(QString("步骤移动成功并保存到文件"));
        return true;
    }
    return false;
}

void refreshConfig()
{
    QFile file(AppPaths::instance().configPath());
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        Logger::log(QString("无法打开配置文件：" + file.errorString() + "路径:" + AppPaths::instance().configPath()));
        return;
    }

    QByteArray data = file.readAll();
    QJsonDocument doc = QJsonDocument::fromJson(data);
    if (!doc.isArray()) return;

    QJsonArray arr = doc.array();

    // 保存全局数据
    m_configArray = arr;
}

QJsonArray getConfigJSON()
{
    return m_configArray;
}

QJsonArray getLastConfigJSON()
{
    refreshConfig();
    return m_configArray;
}

//修改当前选择的方案
void commonSetCurrentItem(const QString &id, const QString &taskName)
{
    currentItem.id = id;
    currentItem.taskName = taskName;
}

QMap<QString,QString> getStepsSelect(const QString &configId, const QString &currentStepsId)
{
    QMap<QString,QString> stepsSelect;
    QJsonArray rootArray = m_configArray;

    bool hasConfigId = false;
    bool hasStepsId = false;
    for (int i = 0; i < rootArray.size(); ++i)
    {
        QJsonObject obj = rootArray[i].toObject();
        if (comparesEqual(obj["id"].toString(), configId))
        {
            // 获取steps数组
            QJsonArray stepsArray = obj.value("steps").toArray();
            for (int j = 0; j < stepsArray.size(); ++j)
            {
                QJsonObject stepsObj = stepsArray[j].toObject();
                if (!comparesEqual(stepsObj["stepsId"].toString(), currentStepsId)) //不可以跳转到当前的Step
                {
                    QString key = QString("步骤%1-%2").arg(j + 1).arg(stepsObj["taskName"].toString());
                    stepsSelect.insert(key,stepsObj["stepsId"].toString());
                    hasStepsId = true;
                }
            }
            hasConfigId = true;
            break;
        }
    }

    if (!hasConfigId) {
        Logger::log("未找到指定 ConfigId: " + configId);
        return stepsSelect;
    }

    if (!hasStepsId) {
        Logger::log("未找到指定 StepsId: " + currentStepsId);
        return stepsSelect;
    }

    return stepsSelect;
}