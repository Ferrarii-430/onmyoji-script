//
// Created by CZY on 2025/9/30.
//

// You may need to build the project (run Qt uic code generator) to get "ui_EditTaskDialog.h" resolved

#include "edittaskdialog.h"
#include <QJsonObject>
#include <QMessageBox>
#include <QPushButton>
#include "src/core/ConfigTypeEnum.h"

#include "src/core/Logger.h"
#include "src/core/SettingManager.h"
#include "src/engine/ScriptActions.h"
#include "src/game/GameWindow.h"
#include "src/vision/TemplateRef.h"
#include "src/ui/typeOpenCVForm/typeopencvform.h"
#include "src/ui/waitForm/waitform.h"
#include "ui_EditTaskDialog.h"

EditTaskDialog::EditTaskDialog(EditMode mode, const QJsonObject &stepData, const QString &configId, QWidget *parent) :
    QDialog(parent), ui(new Ui::EditTaskDialog), m_mode(mode), m_stepData(stepData) {
    setWindowTitle(mode == EditMode::Add ? "新增任务" : "编辑任务");
    ui->setupUi(this);

    ui->buttonBox->button(QDialogButtonBox::Ok)->setText("保存");
    ui->buttonBox->button(QDialogButtonBox::Cancel)->setText("取消");

    QPushButton* testButton = ui->buttonBox->addButton(tr("测试"), QDialogButtonBox::ActionRole);

    // 直接对按钮设样式，避免 QDialogButtonBox 内部角色/焦点差异导致
    // 圆角、尺寸不一致；三个按钮分别配色：保存绿 / 测试橙 / 取消灰
    auto styleDialogButton = [](QPushButton* btn, const QString& bg,
                                const QString& hover, const QString& pressed) {
        btn->setFixedSize(88, 32);
        btn->setCursor(Qt::PointingHandCursor);
        btn->setStyleSheet(QString(
            "QPushButton { background-color: %1; color: #ffffff; border: none;"
            " border-radius: 5px; padding: 0; font-weight: bold; }"
            "QPushButton:hover { background-color: %2; }"
            "QPushButton:pressed { background-color: %3; }")
            .arg(bg, hover, pressed));
    };
    styleDialogButton(ui->buttonBox->button(QDialogButtonBox::Ok),
                      "#34a853", "#3fbb60", "#2c8f46");
    styleDialogButton(testButton,
                      "#f59e0b", "#fbad2e", "#d9880a");
    styleDialogButton(ui->buttonBox->button(QDialogButtonBox::Cancel),
                      "#64748b", "#7586a0", "#55637d");

    typeForm = new TypeOpenCVForm(this);
    waitForm = new WaitForm(this);
    ocrForm = new OcrForm(this);
    yoloForm = new YoloForm(this);
    roiClickForm = new RoiClickForm(this);
    swipeForm = new SwipeForm(this);

    // 下拉项、步骤类型、表单页在此处一一对应；调整顺序只改这里即可，
    // 其余逻辑均按类型字符串（itemData）分发，不依赖下拉项下标
    const QList<QPair<QString, QString>> pages = {
        {"OpenCV识图", "OPENCV"},
        {"OCR识别", "OCR"},
        {"YOLO识别", "YOLO"},
        {"范围点击", "CLICK_ROI"},
        {"滑动", "SWIPE"},
        {"等待", "WAIT"},
    };
    for (const auto& page : pages) {
        ui->comboBox->addItem(page.first, page.second);
        ui->stackedWidget->addWidget(formForType(page.second));
    }

    connect(ui->comboBox, &QComboBox::currentIndexChanged, this, [this, testButton](int index){
        ui->stackedWidget->setCurrentIndex(index);
        // 只有“等待”没有可测试的识别动作
        testButton->setDisabled(ui->comboBox->itemData(index).toString() == "WAIT");
    });

    // 初始化数据
    QString initType = pages.first().second;
    if (mode == EditMode::Edit && !stepData.isEmpty()) {
        const QString type = stepData["type"].toString();
        if (ui->comboBox->findData(type) >= 0) {
            initType = type;
            if (type == "OPENCV") typeForm->loadFromJson(configId, stepData);
            else if (type == "OCR") ocrForm->loadFromJson(configId, stepData);
            else if (type == "YOLO") yoloForm->loadFromJson(configId, stepData);
            else if (type == "CLICK_ROI") roiClickForm->loadFromJson(configId, stepData);
            else if (type == "SWIPE") swipeForm->loadFromJson(configId, stepData);
            else if (type == "WAIT") waitForm->loadFromJson(configId, stepData);
        }
    }
    const int initIndex = ui->comboBox->findData(initType);
    ui->comboBox->setCurrentIndex(initIndex);
    ui->stackedWidget->setCurrentIndex(initIndex);
    testButton->setDisabled(initType == "WAIT");

    // 保存按钮
    connect(ui->buttonBox, &QDialogButtonBox::accepted, this, [this]() {
        m_resultData = collectData();
        accept();  // 关闭对话框，返回 QDialog::Accepted
    });

    // 取消按钮
    connect(ui->buttonBox, &QDialogButtonBox::rejected, this, [this]() {
        reject();
    });

    connect(testButton, &QPushButton::clicked, this, &EditTaskDialog::onTestButtonClick);
}

QJsonObject EditTaskDialog::collectData() const {
    const QString type = currentType();
    QJsonObject obj;
    if (type == "OPENCV") obj = typeForm->toJson();
    else if (type == "OCR") obj = ocrForm->toJson();
    else if (type == "YOLO") obj = yoloForm->toJson();
    else if (type == "CLICK_ROI") obj = roiClickForm->toJson();
    else if (type == "SWIPE") obj = swipeForm->toJson();
    else if (type == "WAIT") obj = waitForm->toJson();

    // 编辑模式下保留原始 stepsId，防止切换类型后各表单 stepDataCopy 为空而生成新 UUID
    if (m_mode == EditMode::Edit && m_stepData.contains("stepsId")) {
        obj["stepsId"] = m_stepData["stepsId"];
    }

    return obj;
}

QString EditTaskDialog::currentType() const {
    return ui->comboBox->currentData().toString();
}

QWidget* EditTaskDialog::formForType(const QString& type) const {
    if (type == "OPENCV") return typeForm;
    if (type == "OCR") return ocrForm;
    if (type == "YOLO") return yoloForm;
    if (type == "CLICK_ROI") return roiClickForm;
    if (type == "SWIPE") return swipeForm;
    if (type == "WAIT") return waitForm;
    return nullptr;
}

QJsonObject EditTaskDialog::resultData() const {
    return m_resultData;
}

EditTaskDialog::~EditTaskDialog() {
    delete ui;
}


// 是否为内联图片（data:image/...;base64, 或裸 base64）。
//
// 旧实现用 QByteArray::fromBase64 是否解出非空字节来判断，而 Qt 的宽松解码
// 会跳过非法字符，导致 "xxx.png"、"abc" 这类普通字符串也返回 true ——
// 文件路径被误当成 base64 送进解码流程。现在改为严格判定：
// 前缀形态 + 纯 base64 字符集 + 解码后必须是已知图片魔数。
bool isBase64(const QString &str) {
    return vision::looksLikeInlineImage(str);
}

void EditTaskDialog::onTestButtonClick()
{
    if (!GameWindow::instance().locate())
    {
        Logger::log(QString("窗口未找到"));
        return;
    }

    const QString type = currentType();
    if (type == "OPENCV") {
        QString savePath;
        QJsonObject json = typeForm->toJson();
        QString imagePath = json["image"].toString(); //此时还是image 保存到config文件后是imagePath
        const double score = json["score"].toDouble();
        const bool randomClick = json["randomClick"].toBool();
        const cv::Size captureSize(json["captureWidth"].toInt(0), json["captureHeight"].toInt(0));
        const ClickExclude exclude{
            json["excludeLeft"].toDouble(0.0),
            json["excludeRight"].toDouble(0.0),
            json["excludeTop"].toDouble(0.0),
            json["excludeBottom"].toDouble(0.0)
        };
        if (isBase64(imagePath))
        {
            savePath  = ScriptActions::instance().opencvRecognizesAndClickByBase64(imagePath, score, randomClick, false, captureSize, exclude);
        }else
        {
            savePath = ScriptActions::instance().opencvRecognizesAndClick(imagePath, score, randomClick, false, exclude);
        }
        if (savePath.isEmpty())
        {
            Logger::log(QString("测试OpenCV识别失败"));
            return;
        }
        emit imagePathRequested(savePath); // 发射信号
    } else if (type == "OCR") {
        QJsonObject json = ocrForm->toJson();
        QString ocrText = json["ocrText"].toString();
        const double score = json["score"].toDouble();
        const bool randomClick = json["randomClick"].toBool();
        const QRectF roiPercent(json["ocrRoiX"].toDouble(), json["ocrRoiY"].toDouble(),
                                json["ocrRoiW"].toDouble(), json["ocrRoiH"].toDouble());
        const auto enhance = static_cast<ocr::Enhance>(
            json["ocrEnhance"].toInt(static_cast<int>(ocr::Enhance::Upscale)));
        QString savePath = ScriptActions::instance().ocrRecognizesAndClick(ocrText, score, randomClick, roiPercent, enhance);
        if (savePath.isEmpty())
        {
            Logger::log(QString("测试OCR识别失败"));
            return;
        }
        emit imagePathRequested(savePath); // 发射信号
    } else if (type == "YOLO") {
        QJsonObject json = yoloForm->toJson();
        QString yoloLabel = json["yoloLabel"].toString();
        const double score = json["score"].toDouble();
        const bool randomClick = json["randomClick"].toBool();
        const ClickExclude exclude{
            json["excludeLeft"].toDouble(0.0),
            json["excludeRight"].toDouble(0.0),
            json["excludeTop"].toDouble(0.0),
            json["excludeBottom"].toDouble(0.0)
        };
        QString savePath = ScriptActions::instance().yoloRecognizesAndClick(score, randomClick, yoloLabel, exclude);
        if (savePath.isEmpty())
        {
            Logger::log(QString("测试YOLO识别失败"));
            return;
        }
        emit imagePathRequested(savePath); // 发射信号
    } else if (type == "CLICK_ROI") {
        QJsonObject json = roiClickForm->toJson();
        const bool randomClick = json["randomClick"].toBool();
        const QRectF roiPercent(json["clickRoiX"].toDouble(), json["clickRoiY"].toDouble(),
                                json["clickRoiW"].toDouble(), json["clickRoiH"].toDouble());
        QString savePath = ScriptActions::instance().clickInRoi(roiPercent, randomClick);
        if (savePath.isEmpty())
        {
            Logger::log(QString("测试范围点击失败"));
            return;
        }
        emit imagePathRequested(savePath); // 发射信号
    } else if (type == "SWIPE") {
        QJsonObject json = swipeForm->toJson();
        const SwipeEndpoint fromEndpoint =
            ScriptActions::swipeEndpointFromConfig(json, QStringLiteral("swipeFrom"));
        const SwipeEndpoint toEndpoint =
            ScriptActions::swipeEndpointFromConfig(json, QStringLiteral("swipeTo"));
        // 轨迹类型与任务执行一致：跟随设置页的全局鼠标控制模式
        QString savePath = ScriptActions::instance().swipeBetweenEndpoints(
            fromEndpoint, toEndpoint,
            SETTING_CONFIG.getMouseControlMode(),
            json["swipeDurationMs"].toInt(500));
        if (savePath.isEmpty())
        {
            Logger::log(QString("测试滑动失败"));
            return;
        }
        emit imagePathRequested(savePath); // 发射信号
    }
    // 等待（WAIT）无可测试动作
}

bool EditTaskDialog::validateWaitFormData(const QJsonObject &data)
{
    QString taskName = data["taskName"].toString().trimmed();
    bool randomWait = data["randomWait"].toBool();
    int time = data["time"].toInt();
    int offsetTime = data["offsetTime"].toInt();

    if (taskName.isEmpty()) {
        QMessageBox::warning(this, "警告", "任务名称不能为空！");
        return false;
    }

    if (time <= 0)
    {
        QMessageBox::warning(this, "警告", "等待时间不能 ＜= 0 ！");
        return false;
    }

    if (offsetTime <= 0)
    {
        QMessageBox::warning(this, "警告", "偏移时间不能 <= 0 ！");
        return false;
    }

    if (randomWait)
    {
        if (offsetTime >= time)
        {
            QMessageBox::warning(this, "警告", "偏移时间不能 >= 等待时间 ！");
            return false;
        }
    }

    return true;
}

bool EditTaskDialog::validateOpenCVFormData(const QJsonObject &data)
{
    QString taskName = data["taskName"].toString().trimmed();
    QString imagePath = data["image"].toString().trimmed(); //此时还是image 不是imagePath

    if (taskName.isEmpty()) {
        QMessageBox::warning(this, "警告", "任务名称不能为空！");
        return false;
    }

    if (imagePath.isEmpty()) {
        QMessageBox::warning(this, "警告", "截图不能为空！");
        return false;
    }

    return true;
}

bool EditTaskDialog::validateOcrFormData(const QJsonObject &data)
{
    QString taskName = data["taskName"].toString().trimmed();
    QString ocrText = data["ocrText"].toString().trimmed();

    if (taskName.isEmpty()) {
        QMessageBox::warning(this, "警告", "任务名称不能为空！");
        return false;
    }

    if (ocrText.isEmpty()) {
        QMessageBox::warning(this, "警告", "OCR文本不能为空！");
        return false;
    }

    return true;
}

bool EditTaskDialog::validateYoloFormData(const QJsonObject &data)
{
    QString taskName = data["taskName"].toString().trimmed();
    QString yoloLabel = data["yoloLabel"].toString().trimmed();

    if (taskName.isEmpty()) {
        QMessageBox::warning(this, "警告", "任务名称不能为空！");
        return false;
    }

    if (yoloLabel.isEmpty()) {
        QMessageBox::warning(this, "警告", "识别标签不能为空！");
        return false;
    }

    return true;
}

bool EditTaskDialog::validateRoiClickFormData(const QJsonObject &data)
{
    QString taskName = data["taskName"].toString().trimmed();

    if (taskName.isEmpty()) {
        QMessageBox::warning(this, "警告", "任务名称不能为空！");
        return false;
    }

    // 与 ScriptActions::clickInRoi 相同的有效性判断：区域宽高百分比必须 > 0
    if (data["clickRoiW"].toDouble() <= 0 || data["clickRoiH"].toDouble() <= 0) {
        QMessageBox::warning(this, "警告", "点击区域的宽/高必须 > 0！");
        return false;
    }

    return true;
}

bool EditTaskDialog::validateSwipeFormData(const QJsonObject &data)
{
    QString taskName = data["taskName"].toString().trimmed();

    if (taskName.isEmpty()) {
        QMessageBox::warning(this, "警告", "任务名称不能为空！");
        return false;
    }

    auto validateEndpoint = [this, &data](const QString& prefix, const QString& label) -> bool {
        const SwipeEndpoint ep = ScriptActions::swipeEndpointFromConfig(data, prefix);
        switch (ep.mode)
        {
            case SwipeEndpoint::Mode::Point:
                if (ep.pointPercent.x() < 0.0 || ep.pointPercent.x() > 100.0
                    || ep.pointPercent.y() < 0.0 || ep.pointPercent.y() > 100.0) {
                    QMessageBox::warning(this, "警告",
                        QString("%1坐标必须在 0~100 百分比范围内！").arg(label));
                    return false;
                }
                return true;
            case SwipeEndpoint::Mode::Rect:
                if (ep.rectPercent.width() <= 0.0 || ep.rectPercent.height() <= 0.0) {
                    QMessageBox::warning(this, "警告",
                        QString("%1随机区域的宽/高必须大于 0！").arg(label));
                    return false;
                }
                return true;
            case SwipeEndpoint::Mode::Ocr:
                if (ep.ocrText.trimmed().isEmpty()) {
                    QMessageBox::warning(this, "警告",
                        QString("%1OCR 识别文本不能为空！").arg(label));
                    return false;
                }
                return true;
            case SwipeEndpoint::Mode::Opencv:
                if (ep.templatePath.trimmed().isEmpty()) {
                    QMessageBox::warning(this, "警告",
                        QString("%1OpenCV 模板图片不能为空！").arg(label));
                    return false;
                }
                return true;
            case SwipeEndpoint::Mode::Yolo:
                if (ep.yoloLabel.trimmed().isEmpty()) {
                    QMessageBox::warning(this, "警告",
                        QString("%1YOLO 识别标签不能为空！").arg(label));
                    return false;
                }
                return true;
        }
        return true;
    };

    if (!validateEndpoint(QStringLiteral("swipeFrom"), QStringLiteral("点1（按下）"))
        || !validateEndpoint(QStringLiteral("swipeTo"), QStringLiteral("点2（抬起）"))) {
        return false;
    }

    // 仅固定坐标点模式做重合检查；区域/识别模式为随机取点，不在此静态拦截
    const SwipeEndpoint from = ScriptActions::swipeEndpointFromConfig(data, QStringLiteral("swipeFrom"));
    const SwipeEndpoint to = ScriptActions::swipeEndpointFromConfig(data, QStringLiteral("swipeTo"));
    if (from.mode == SwipeEndpoint::Mode::Point && to.mode == SwipeEndpoint::Mode::Point
        && qFuzzyCompare(from.pointPercent.x(), to.pointPercent.x())
        && qFuzzyCompare(from.pointPercent.y(), to.pointPercent.y())) {
        QMessageBox::warning(this, "警告", "点1（按下）与点2（抬起）不能重合！");
        return false;
    }

    return true;
}

// 在 EditTaskDialog 中添加验证方法
bool EditTaskDialog::validateData() {
    QJsonObject data = resultData();
    QString type = data["type"].toString();
    bool isValidate = true;

    if (comparesEqual(type, "OPENCV"))
    {
        isValidate = validateOpenCVFormData(data);
    }else if (comparesEqual(type, "WAIT"))
    {
        isValidate = validateWaitFormData(data);
    }else if (comparesEqual(type, "OCR"))
    {
        isValidate = validateOcrFormData(data);
    }else if (comparesEqual(type, "YOLO"))
    {
        isValidate = validateYoloFormData(data);
    }else if (comparesEqual(type, "CLICK_ROI"))
    {
        isValidate = validateRoiClickFormData(data);
    }else if (comparesEqual(type, "SWIPE"))
    {
        isValidate = validateSwipeFormData(data);
    }

    return isValidate;
}

// 重写 accept()
void EditTaskDialog::accept() {
    if (!validateData()) {
        return; // 验证失败，不关闭对话框
    }
    QDialog::accept();
}