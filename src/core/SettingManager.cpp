#include "src/core/SettingManager.h"

#include <QDebug>
#include <QDir>
#include <QWriteLocker>
#include <qjsondocument.h>
#include <qjsonparseerror.h>

#include "src/core/AppPaths.h"

bool SettingManager::loadConfig() {
    // 统一走 AppPaths：带 8.3 短路径转换，中文安装路径下与其它资源路径行为一致。
    // 直接转发给带路径的版本，避免同一流程里两次进入写锁（QReadWriteLock 不可重入）
    return loadConfig(AppPaths::instance().settingPath());
}

bool SettingManager::loadConfig(const QString& configPath) {
    QWriteLocker locker(&m_lock);
    m_configPath = configPath;

    QFile configFile(m_configPath);
    if (!configFile.exists()) {
        qWarning() << "配置文件不存在:" << m_configPath;
        m_loaded = false;
        return false;
    }

    if (!configFile.open(QIODevice::ReadOnly | QIODevice::Text)) {
        qWarning() << "无法打开配置文件:" << m_configPath;
        m_loaded = false;
        return false;
    }

    QByteArray configData = configFile.readAll();
    configFile.close();

    QJsonParseError parseError;
    QJsonDocument configDoc = QJsonDocument::fromJson(configData, &parseError);

    if (parseError.error != QJsonParseError::NoError) {
        qWarning() << "JSON解析错误:" << parseError.errorString();
        m_loaded = false;
        return false;
    }

    if (!configDoc.isObject()) {
        qWarning() << "配置文件格式错误: 根元素不是对象";
        m_loaded = false;
        return false;
    }

    m_config = configDoc.object();
    m_loaded = parseConfig();

    if (m_loaded) {
        qInfo() << "配置文件加载成功:" << m_configPath;
    }

    return m_loaded;
}

bool SettingManager::parseConfig() {
    // 解析鼠标控制模式
    if (m_config.contains("mouseControlMode") && m_config["mouseControlMode"].isString()) {
        m_mouseControlMode = m_config["mouseControlMode"].toString();
    } else {
        qWarning() << "配置缺少 mouseControlMode 字段或类型错误，使用默认值:" << m_mouseControlMode;
    }

    // 解析鼠标速度
    if (m_config.contains("mouseSpeed") && m_config["mouseSpeed"].isDouble()) {
        m_mouseSpeed = m_config["mouseSpeed"].toInt();
        // 验证范围
        if (m_mouseSpeed < 1 || m_mouseSpeed > 10) {
            qWarning() << "mouseSpeed 值超出范围 (1-10)，使用默认值: 7";
            m_mouseSpeed = 7;
        }
    } else {
        qWarning() << "配置缺少 mouseSpeed 字段或类型错误，使用默认值:" << m_mouseSpeed;
    }

    // 解析截图模式
    if (m_config.contains("screenshotMode") && m_config["screenshotMode"].isString()) {
        m_screenshotMode = m_config["screenshotMode"].toString();
    } else {
        qWarning() << "配置缺少 screenshotMode 字段或类型错误，使用默认值:" << m_screenshotMode;
    }

    // 解析是否持久化截图
    if (m_config.contains("persistScreenshot") && m_config["persistScreenshot"].isBool()) {
        m_persistScreenshot = m_config["persistScreenshot"].toBool();
    } else {
        qWarning() << "配置缺少 persistScreenshot 字段或类型错误，使用默认值:" << m_persistScreenshot;
    }

    // 解析鼠标点击模式（PostMessage / InputMouse / Hook）
    if (m_config.contains("mouseClickMode") && m_config["mouseClickMode"].isString()) {
        m_mouseClickMode = m_config["mouseClickMode"].toString();
    } else {
        qWarning() << "配置缺少 mouseClickMode 字段或类型错误，使用默认值:" << m_mouseClickMode;
    }

    // 解析全局「自动协作关闭」；旧配置缺失该字段时保持默认关闭，不刷警告日志
    if (m_config.contains("globalAutoCancelCollab") && m_config["globalAutoCancelCollab"].isBool()) {
        m_globalAutoCancelCollab = m_config["globalAutoCancelCollab"].toBool();
    } else {
        m_globalAutoCancelCollab = false;
    }

    // 解析 OCR 最大边长；缺失或非法时回退默认值
    if (m_config.contains("ocrMaxSideLen") && m_config["ocrMaxSideLen"].isDouble()) {
        m_ocrMaxSideLen = m_config["ocrMaxSideLen"].toInt();
        if (m_ocrMaxSideLen < 0 || m_ocrMaxSideLen > 8000) {
            qWarning() << "ocrMaxSideLen 值超出范围 (0-8000)，使用默认值: 3084";
            m_ocrMaxSideLen = 3084;
        }
    } else {
        m_ocrMaxSideLen = 3084;
    }

    // 解析 OCR 文本框置信度阈值
    if (m_config.contains("ocrBoxScoreThresh") && m_config["ocrBoxScoreThresh"].isDouble()) {
        m_ocrBoxScoreThresh = m_config["ocrBoxScoreThresh"].toDouble();
        if (m_ocrBoxScoreThresh < 0.05 || m_ocrBoxScoreThresh > 1.0) {
            qWarning() << "ocrBoxScoreThresh 值超出范围 (0.05-1.0)，使用默认值: 0.5";
            m_ocrBoxScoreThresh = 0.5;
        }
    } else {
        m_ocrBoxScoreThresh = 0.5;
    }

    // 解析 OCR 检测阈值
    if (m_config.contains("ocrBoxThresh") && m_config["ocrBoxThresh"].isDouble()) {
        m_ocrBoxThresh = m_config["ocrBoxThresh"].toDouble();
        if (m_ocrBoxThresh < 0.05 || m_ocrBoxThresh > 1.0) {
            qWarning() << "ocrBoxThresh 值超出范围 (0.05-1.0)，使用默认值: 0.3";
            m_ocrBoxThresh = 0.3;
        }
    } else {
        m_ocrBoxThresh = 0.3;
    }

    // 解析 OCR 文本框扩边比例
    if (m_config.contains("ocrUnclipRatio") && m_config["ocrUnclipRatio"].isDouble()) {
        m_ocrUnclipRatio = m_config["ocrUnclipRatio"].toDouble();
        if (m_ocrUnclipRatio < 1.0 || m_ocrUnclipRatio > 3.0) {
            qWarning() << "ocrUnclipRatio 值超出范围 (1.0-3.0)，使用默认值: 1.6";
            m_ocrUnclipRatio = 1.6;
        }
    } else {
        m_ocrUnclipRatio = 1.6;
    }

    // 解析 OpenCV HSV 颜色校验色相容差 (H: 0-179)
    if (m_config.contains("opencvColorHueTol") && m_config["opencvColorHueTol"].isDouble()) {
        m_opencvColorHueTol = m_config["opencvColorHueTol"].toInt();
        if (m_opencvColorHueTol < 0 || m_opencvColorHueTol > 179) {
            qWarning() << "opencvColorHueTol 值超出范围 (0-179)，使用默认值: 25";
            m_opencvColorHueTol = 25;
        }
    } else {
        m_opencvColorHueTol = 25;
    }

    // 解析 OpenCV HSV 颜色校验饱和度容差 (S: 0-255)
    if (m_config.contains("opencvColorSatTol") && m_config["opencvColorSatTol"].isDouble()) {
        m_opencvColorSatTol = m_config["opencvColorSatTol"].toInt();
        if (m_opencvColorSatTol < 0 || m_opencvColorSatTol > 255) {
            qWarning() << "opencvColorSatTol 值超出范围 (0-255)，使用默认值: 60";
            m_opencvColorSatTol = 60;
        }
    } else {
        m_opencvColorSatTol = 60;
    }

    // 解析 OpenCV HSV 颜色校验明度容差 (V: 0-255)
    if (m_config.contains("opencvColorValTol") && m_config["opencvColorValTol"].isDouble()) {
        m_opencvColorValTol = m_config["opencvColorValTol"].toInt();
        if (m_opencvColorValTol < 0 || m_opencvColorValTol > 255) {
            qWarning() << "opencvColorValTol 值超出范围 (0-255)，使用默认值: 60";
            m_opencvColorValTol = 60;
        }
    } else {
        m_opencvColorValTol = 60;
    }

    // 解析 YOLO NMS IoU 阈值
    if (m_config.contains("yoloNmsThreshold") && m_config["yoloNmsThreshold"].isDouble()) {
        m_yoloNmsThreshold = m_config["yoloNmsThreshold"].toDouble();
        if (m_yoloNmsThreshold < 0.05 || m_yoloNmsThreshold > 1.0) {
            qWarning() << "yoloNmsThreshold 值超出范围 (0.05-1.0)，使用默认值: 0.55";
            m_yoloNmsThreshold = 0.55;
        }
    } else {
        m_yoloNmsThreshold = 0.55;
    }

    return true;
}

bool SettingManager::reloadConfig() {
    if (m_configPath.isEmpty()) {
        return loadConfig();
    }
    return loadConfig(m_configPath);
}
