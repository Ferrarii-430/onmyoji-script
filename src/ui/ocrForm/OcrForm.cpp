//
// Created by CZY on 2025/10/11.
//

// You may need to build the project (run Qt uic code generator) to get "ui_temp.h" resolved

#include "OcrForm.h"

#include <QClipboard>
#include <QDebug>
#include <QGuiApplication>
#include <QJsonObject>
#include <QMessageBox>
#include <QRegularExpression>
#include <cmath>
#include <windows.h>
#include <opencv2/imgproc.hpp>

#include "src/core/Logger.h"
#include "ui_OcrForm.h"
#include "src/core/ProfileStore.h"
#include "src/engine/ScriptActions.h"
#include "src/game/GameWindow.h"
#include "src/game/capture/CaptureService.h"
#include "src/platform/DPIHelper.h"
#include "RoiPreviewWidget.h"
//TODO form窗体模板

namespace {

constexpr int kRoiValueCount = 4;

// 解析剪贴板文本为区域百分比（x, y, w, h）。除导出格式 "76.5, 0.0, 23.5, 8.9" 外，
// 也兼容带括号的 "(76.5, 0.0, 23.5, 8.9)"、中文标点，以及直接粘贴
// QRectF(76.5, 0.0, 23.5, 8.9) 这类代码片段。
bool parseRoiPercentText(const QString &text, double (&values)[kRoiValueCount])
{
    static const QRegularExpression pattern(
        QStringLiteral("(-?\\d+(?:\\.\\d+)?)\\s*[，,]\\s*"
                       "(-?\\d+(?:\\.\\d+)?)\\s*[，,]\\s*"
                       "(-?\\d+(?:\\.\\d+)?)\\s*[，,]\\s*"
                       "(-?\\d+(?:\\.\\d+)?)"));

    const QRegularExpressionMatch match = pattern.match(text);
    if (!match.hasMatch()) {
        return false;
    }

    for (int i = 0; i < kRoiValueCount; ++i) {
        bool ok = false;
        values[i] = match.captured(i + 1).toDouble(&ok);
        if (!ok || !std::isfinite(values[i])) {
            return false;
        }
    }
    return true;
}

// 导入值统一夹到有效范围，越界时按图片边界裁剪
void clampRoiValues(double (&values)[kRoiValueCount])
{
    values[0] = qBound(0.0, values[0], 100.0);
    values[1] = qBound(0.0, values[1], 100.0);
    values[2] = qBound(0.0, values[2], 100.0 - values[0]);
    values[3] = qBound(0.0, values[3], 100.0 - values[1]);
}

} // namespace

OcrForm::OcrForm(QWidget *parent) :
    QWidget(parent), ui(new Ui::OcrForm) {
    ui->setupUi(this);

    ui->stepInputBox->hide(); // 初始状态隐藏
    ui->stepInputLabel->hide(); // 初始状态隐藏

    ui->opencvErrorHandle->addItem("继续执行任务","next");
    ui->opencvErrorHandle->addItem("跳转步骤","jump");
    ui->opencvErrorHandle->addItem("跳过本次循环","continue");
    ui->opencvErrorHandle->addItem("停止执行任务","break");
    ui->opencvErrorHandle->addItem("重试","retry");
    ui->opencvErrorHandle->setCurrentIndex(ui->opencvErrorHandle->findData("break"));

    ui->spinScoreBox->setValue(0.55);

    connect(ui->btnCaptureImage, &QToolButton::clicked, this, &OcrForm::onCaptureImageClicked);
    connect(ui->btnExportRoi, &QToolButton::clicked, this, &OcrForm::onExportRoiClicked);
    connect(ui->btnImportRoi, &QToolButton::clicked, this, &OcrForm::onImportRoiClicked);
    connect(ui->roiXBox, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, &OcrForm::updateRoiPreview);
    connect(ui->roiYBox, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, &OcrForm::updateRoiPreview);
    connect(ui->roiWBox, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, &OcrForm::updateRoiPreview);
    connect(ui->roiHBox, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, &OcrForm::updateRoiPreview);

    // 鼠标在预览上拖拽 ROI 时反向同步数值框；阻断信号避免 valueChanged 回环
    connect(ui->roiPreview, &RoiPreviewWidget::roiChanged, this, [this](double x, double y, double w, double h)
    {
        const QSignalBlocker bx(ui->roiXBox);
        const QSignalBlocker by(ui->roiYBox);
        const QSignalBlocker bw(ui->roiWBox);
        const QSignalBlocker bh(ui->roiHBox);
        ui->roiXBox->setValue(x);
        ui->roiYBox->setValue(y);
        ui->roiWBox->setValue(w);
        ui->roiHBox->setValue(h);
    });

    connect(ui->opencvErrorHandle, &QComboBox::currentIndexChanged, this, [this](int index)
    {
        // 当值为1时显示stepInput，其他值隐藏
        if (index == 1) {
            initStepInputBoxSelect(currentConfigId,stepDataCopy["stepsId"].toString());
            ui->stepInputBox->show();
            ui->stepInputLabel->show();
        } else {
            ui->stepInputBox->hide();
            ui->stepInputLabel->hide();
        }
    });

    updateRoiPreview();
}

OcrForm::~OcrForm() {
    delete ui;
}

void OcrForm::loadFromJson(const QString &configId, const QJsonObject &obj)
{
    currentConfigId = configId;
    stepDataCopy = obj;
    ui->lineTaskNameEdit->setText(obj["taskName"].toString());
    ui->ocrTextEdit->setText(obj["ocrText"].toString());
    ui->spinScoreBox->setValue(obj["score"].toDouble());
    ui->randomClickCheckBox->setChecked(obj["randomClick"].toBool());
    ui->autoCancelCollabCheckBox->setChecked(obj["autoCancelCollab"].toBool(false));

    // 识别区域（百分比）；旧配置无该字段时默认整张图片
    ui->roiXBox->setValue(obj["ocrRoiX"].toDouble(0.0));
    ui->roiYBox->setValue(obj["ocrRoiY"].toDouble(0.0));
    ui->roiWBox->setValue(obj["ocrRoiW"].toDouble(100.0));
    ui->roiHBox->setValue(obj["ocrRoiH"].toDouble(100.0));
    updateRoiPreview();

    // 识别增强开关。旧配置无该字段时按「仅放大」处理：小裁剪图自动放大是本就存在的
    // 行为，若默认成 0 会让已有的 OCR 步骤失去放大，破坏旧逻辑。
    setEnhanceFlagsToUi(obj["ocrEnhance"].toInt(
        static_cast<int>(ocr::Enhance::Upscale)));

    QString currentIdentifyErrorHandle= obj["identifyErrorHandle"].toString();
    int identifyErrorHandleIndex = ui->opencvErrorHandle->findData(currentIdentifyErrorHandle);
    if (identifyErrorHandleIndex >= 0) {
        ui->opencvErrorHandle->setCurrentIndex(identifyErrorHandleIndex);
        if (identifyErrorHandleIndex == 1)
        {
            initStepInputBoxSelect(configId,obj["stepsId"].toString());
        }
    } else {
        // 如果配置值不在选项中，使用默认值（停止执行任务）
        ui->opencvErrorHandle->setCurrentIndex(ui->opencvErrorHandle->findData("break"));
    }
}

void OcrForm::updateRoiPreview()
{
    if (!ui || !ui->roiPreview) {
        return;
    }

    ui->roiPreview->setRoiPercent(ui->roiXBox->value(),
                                  ui->roiYBox->value(),
                                  ui->roiWBox->value(),
                                  ui->roiHBox->value());
}

int OcrForm::enhanceFlagsFromUi() const
{
    unsigned int flags = static_cast<unsigned int>(ocr::Enhance::None);
    if (ui->enhanceUpscaleBox->isChecked()) {
        flags |= static_cast<unsigned int>(ocr::Enhance::Upscale);
    }
    if (ui->enhanceGrayscaleBox->isChecked()) {
        flags |= static_cast<unsigned int>(ocr::Enhance::Grayscale);
    }
    if (ui->enhanceContrastBox->isChecked()) {
        flags |= static_cast<unsigned int>(ocr::Enhance::Contrast);
    }
    if (ui->enhanceSharpenBox->isChecked()) {
        flags |= static_cast<unsigned int>(ocr::Enhance::Sharpen);
    }
    if (ui->enhanceInvertBox->isChecked()) {
        flags |= static_cast<unsigned int>(ocr::Enhance::AutoInvert);
    }
    return static_cast<int>(flags);
}

void OcrForm::setEnhanceFlagsToUi(const int flags) const
{
    const auto enhance = static_cast<ocr::Enhance>(flags);
    ui->enhanceUpscaleBox->setChecked(ocr::hasFlag(enhance, ocr::Enhance::Upscale));
    ui->enhanceGrayscaleBox->setChecked(ocr::hasFlag(enhance, ocr::Enhance::Grayscale));
    ui->enhanceContrastBox->setChecked(ocr::hasFlag(enhance, ocr::Enhance::Contrast));
    ui->enhanceSharpenBox->setChecked(ocr::hasFlag(enhance, ocr::Enhance::Sharpen));
    ui->enhanceInvertBox->setChecked(ocr::hasFlag(enhance, ocr::Enhance::AutoInvert));
}

void OcrForm::onCaptureImageClicked()
{
    if (!GameWindow::instance().locate()) {
        QMessageBox::warning(this, tr("截图失败"), tr("未找到游戏窗口，请先启动游戏。"));
        return;
    }

    const cv::Mat winImg = capture::captureGameWindow();
    if (winImg.empty()) {
        QMessageBox::warning(this, tr("截图失败"), tr("获取游戏画面失败，请检查截图模式设置。"));
        return;
    }

    // 与识别链路使用同一份截图，因此预览比例即实际识别区域比例
    cv::Mat rgb;
    cv::cvtColor(winImg, rgb, cv::COLOR_BGR2RGB);
    const QImage qimg(rgb.data, rgb.cols, rgb.rows,
                      static_cast<int>(rgb.step), QImage::Format_RGB888);

    // QImage 未拷贝 rgb 的数据，转成 QPixmap 前必须深拷贝，避免 rgb 析构后悬垂
    ui->roiPreview->setImage(QPixmap::fromImage(qimg.copy()));
    updateRoiPreview();
    Logger::log(QString("已获取游戏截图作为预览底图：%1x%2").arg(winImg.cols).arg(winImg.rows));

    // 截图诊断：跨分辨率排查时，对比两个环境下这行日志即可。
    // 一次输出截图尺寸、客户区、窗口矩形、DPI，以及当前 ROI 换算成的像素矩形。
    // 只记录信息、不做任何拦截或弹窗。
    {
        const HWND hwnd = GameWindow::instance().handle();
        RECT clientRect{};
        RECT windowRect{};
        if (hwnd) {
            GetClientRect(hwnd, &clientRect);
            GetWindowRect(hwnd, &windowRect);
        }
        const int clientW = clientRect.right - clientRect.left;
        const int clientH = clientRect.bottom - clientRect.top;
        const int windowW = windowRect.right - windowRect.left;
        const int windowH = windowRect.bottom - windowRect.top;

        const double captureAspect = winImg.rows > 0
                                         ? static_cast<double>(winImg.cols) / winImg.rows
                                         : 0.0;
        const double clientAspect = clientH > 0
                                        ? static_cast<double>(clientW) / clientH
                                        : 0.0;

        const double roiX = ui->roiXBox->value();
        const double roiY = ui->roiYBox->value();
        const double roiW = ui->roiWBox->value();
        const double roiH = ui->roiHBox->value();
        const int pixX = static_cast<int>(std::lround(winImg.cols * roiX / 100.0));
        const int pixY = static_cast<int>(std::lround(winImg.rows * roiY / 100.0));
        const int pixW = static_cast<int>(std::lround(winImg.cols * roiW / 100.0));
        const int pixH = static_cast<int>(std::lround(winImg.rows * roiH / 100.0));

        constexpr double kRefAspect = 16.0 / 9.0;
        const bool aspectOff = captureAspect > 0.0
                               && std::abs(captureAspect - kRefAspect) / kRefAspect > 0.02;
        const double clientScale = winImg.cols > 0
                                       ? static_cast<double>(clientW) / winImg.cols
                                       : 0.0;

        qDebug() << QString("[截图诊断] 截图 %1x%2（比例 %3）| 客户区 %4x%5（比例 %6，÷截图 %7）| 窗口 %8x%9 | DPI %10x | "
                            "ROI(%11,%12,%13,%14)% -> 像素(%15,%16,%17,%18) | %19")
                        .arg(winImg.cols)
                        .arg(winImg.rows)
                        .arg(QString::number(captureAspect, 'f', 4))
                        .arg(clientW)
                        .arg(clientH)
                        .arg(QString::number(clientAspect, 'f', 4))
                        .arg(QString::number(clientScale, 'f', 2))
                        .arg(windowW)
                        .arg(windowH)
                        .arg(QString::number(DPIHelper::GetWindowDPIScaling(hwnd), 'f', 2))
                        .arg(roiX)
                        .arg(roiY)
                        .arg(roiW)
                        .arg(roiH)
                        .arg(pixX)
                        .arg(pixY)
                        .arg(pixW)
                        .arg(pixH)
                        .arg(aspectOff ? QStringLiteral("⚠ 画幅非 16:9")
                                       : QStringLiteral("画幅 16:9"));
    }
}

void OcrForm::onExportRoiClicked()
{
    // 与 BorderBreakthrough 中 QRectF(x, y, w, h) 的参数顺序一致，便于直接粘贴复用
    const QString text = QStringLiteral("%1, %2, %3, %4")
                             .arg(ui->roiXBox->value(), 0, 'f', 1)
                             .arg(ui->roiYBox->value(), 0, 'f', 1)
                             .arg(ui->roiWBox->value(), 0, 'f', 1)
                             .arg(ui->roiHBox->value(), 0, 'f', 1);
    QGuiApplication::clipboard()->setText(text);
    Logger::log(QString("已导出识别区域到剪贴板：%1").arg(text));
}

void OcrForm::onImportRoiClicked()
{
    double values[kRoiValueCount] = {0.0, 0.0, 100.0, 100.0};
    if (!parseRoiPercentText(QGuiApplication::clipboard()->text(), values)) {
        QMessageBox::warning(this, tr("导入区域失败"),
                             tr("剪贴板内容不是有效的区域格式。\n"
                                "支持：76.5, 0.0, 23.5, 8.9 或 (76.5, 0.0, 23.5, 8.9)"));
        return;
    }
    clampRoiValues(values);

    // 阻断 valueChanged 回环，四个数值填完后统一刷新一次预览
    const QSignalBlocker bx(ui->roiXBox);
    const QSignalBlocker by(ui->roiYBox);
    const QSignalBlocker bw(ui->roiWBox);
    const QSignalBlocker bh(ui->roiHBox);
    ui->roiXBox->setValue(values[0]);
    ui->roiYBox->setValue(values[1]);
    ui->roiWBox->setValue(values[2]);
    ui->roiHBox->setValue(values[3]);
    updateRoiPreview();

    Logger::log(QString("已从剪贴板导入识别区域：%1, %2, %3, %4")
                    .arg(values[0], 0, 'f', 1)
                    .arg(values[1], 0, 'f', 1)
                    .arg(values[2], 0, 'f', 1)
                    .arg(values[3], 0, 'f', 1));
}

void OcrForm::initStepInputBoxSelect(QString configId, const QString &stepsId)
{
    if (configId.isEmpty())
    {
        configId = currentItem.id;
    }

    if (stepSelect.empty())
    {
        stepSelect = getStepsSelect(configId, stepsId);
    }

    if (!stepSelect.empty())
    {
        ui->stepInputBox->clear();
        for (auto it = stepSelect.cbegin(); it != stepSelect.cend(); ++it) {
            ui->stepInputBox->addItem(it.key(), it.value());
        }
    }
}

QJsonObject OcrForm::toJson() const {
    if (!ui) {
        qWarning() << "ui 是空指针";
        return {};
    }

    QJsonObject obj;
    if (stepDataCopy.isEmpty())
    {
        obj["stepsId"] = QUuid::createUuid().toString(QUuid::WithoutBraces);  // UUID;
    }else
    {
        obj["stepsId"] = stepDataCopy["stepsId"]; //复制原始UUID
    }
    obj["type"] = "OCR";
    obj["taskName"] = ui->lineTaskNameEdit->text();
    obj["ocrText"] = ui->ocrTextEdit->text();
    obj["score"] = ui->spinScoreBox->value();
    obj["randomClick"] = ui->randomClickCheckBox->isChecked();
    obj["autoCancelCollab"] = ui->autoCancelCollabCheckBox->isChecked();
    obj["ocrRoiX"] = ui->roiXBox->value();
    obj["ocrRoiY"] = ui->roiYBox->value();
    obj["ocrRoiW"] = ui->roiWBox->value();
    obj["ocrRoiH"] = ui->roiHBox->value();
    obj["ocrEnhance"] = enhanceFlagsFromUi();
    obj["identifyErrorHandle"] = ui->opencvErrorHandle->currentData().toString();

    //如果是跳转
    if (comparesEqual(obj["identifyErrorHandle"], "jump"))
    {
        obj["jumpStepsId"] = ui->stepInputBox->currentText().toInt();
    }
    return obj;
}
