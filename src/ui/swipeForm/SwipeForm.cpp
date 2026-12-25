//
// Created by CZY on 2026/10/15.
//

#include "SwipeForm.h"

#include <QBuffer>
#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFileInfo>
#include <QFormLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QList>
#include <QMessageBox>
#include <QPainter>
#include <QPixmap>
#include <QPushButton>
#include <QRadioButton>
#include <QScrollArea>
#include <QSpinBox>
#include <QToolButton>
#include <QUuid>
#include <QVBoxLayout>
#include <windows.h>
#include <cmath>
#include <functional>
#include <opencv2/imgproc.hpp>

#include "src/core/AppPaths.h"
#include "src/core/Logger.h"
#include "src/core/ProfileStore.h"
#include "src/engine/ScriptActions.h"
#include "src/game/GameWindow.h"
#include "src/game/capture/CaptureService.h"
#include "src/ui/swipeForm/SwipePreviewWidget.h"
#include "src/ui/typeOpenCVForm/ImageLibraryDialog.h"
#include "src/ui/typeOpenCVForm/ScreenCaptureWidget.h"
#include "src/vision/DetectionCatalog.h"
#include "src/vision/TemplateRef.h"

namespace {

QDoubleSpinBox* makePercentSpinBox(QWidget* parent, double value)
{
    auto* box = new QDoubleSpinBox(parent);
    box->setRange(0.0, 100.0);
    box->setDecimals(1);
    box->setSingleStep(1.0);
    box->setSuffix(QStringLiteral("%"));
    box->setValue(value);
    box->setMinimumWidth(62);
    box->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    box->setKeyboardTracking(false);
    return box;
}

QDoubleSpinBox* makeScoreSpinBox(QWidget* parent, double value)
{
    auto* box = new QDoubleSpinBox(parent);
    box->setRange(0.0, 1.0);
    box->setDecimals(2);
    box->setSingleStep(0.01);
    box->setValue(value);
    box->setMinimumWidth(62);
    box->setMaximumWidth(110);
    box->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    box->setKeyboardTracking(false);
    return box;
}

QString imageToDataUri(const QPixmap& pix)
{
    if (pix.isNull()) {
        return QString();
    }
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    pix.save(&buffer, "PNG");
    buffer.close();
    return QStringLiteral("data:image/png;base64,") + QString::fromLatin1(bytes.toBase64());
}

} // namespace

// 单个滑动端点编辑控件：取点方式（坐标点/区域随机/OCR/OpenCV/YOLO）与对应参数。
// 由 SwipeForm 以程序化方式嵌入，字段命名与 SwipeEndpoint / ProfileStore 保持一致。
class SwipeEndpointEditor : public QWidget
{
public:
    explicit SwipeEndpointEditor(const QString& title, QWidget* parent = nullptr);
    std::function<void()> onChanged;

    void setInitialPoint(double x, double y);
    void loadFromJson(const QJsonObject& obj, const QString& prefix);
    void writeToJson(QJsonObject& obj, const QString& prefix) const;

    // 预览用：返回端点是否显示标记，pointPercent 为标记位置，roiPercent 为虚线框（可空）
    bool previewMarker(QPointF& pointPercent, QRectF& roiPercent) const;
    void applyPickedPoint(double xPercent, double yPercent);

private:
    QString currentMode() const;
    void markChanged();
    void updateModePage(int index);
    int enhanceFlags() const;
    void setEnhanceFlags(int flags);
    void setTemplatePixmap(const QPixmap& pix, int captureWidth, int captureHeight,
                           const QString& sourceLabel);
    void selectLocalTemplate();
    void captureTemplate();

    QComboBox* modeBox_ = nullptr;
    QWidget* pageContainer_ = nullptr;
    QList<QWidget*> pages_;

    // 坐标点
    QDoubleSpinBox* pointX_ = nullptr;
    QDoubleSpinBox* pointY_ = nullptr;

    // 矩形区域
    QDoubleSpinBox* rectX_ = nullptr;
    QDoubleSpinBox* rectY_ = nullptr;
    QDoubleSpinBox* rectW_ = nullptr;
    QDoubleSpinBox* rectH_ = nullptr;

    // OCR
    QLineEdit* ocrText_ = nullptr;
    QDoubleSpinBox* ocrScore_ = nullptr;
    QDoubleSpinBox* ocrRoiX_ = nullptr;
    QDoubleSpinBox* ocrRoiY_ = nullptr;
    QDoubleSpinBox* ocrRoiW_ = nullptr;
    QDoubleSpinBox* ocrRoiH_ = nullptr;
    QCheckBox* enhUpscale_ = nullptr;
    QCheckBox* enhGrayscale_ = nullptr;
    QCheckBox* enhContrast_ = nullptr;
    QCheckBox* enhSharpen_ = nullptr;
    QCheckBox* enhInvert_ = nullptr;

    // OpenCV
    QLabel* templateStatus_ = nullptr;
    QPixmap templatePixmap_;
    int captureWidth_ = 0;
    int captureHeight_ = 0;
    QDoubleSpinBox* opencvScore_ = nullptr;
    QCheckBox* colorCheck_ = nullptr;

    // YOLO
    QComboBox* yoloLabelBox_ = nullptr;
    QDoubleSpinBox* yoloScore_ = nullptr;
};

SwipeEndpointEditor::SwipeEndpointEditor(const QString& title, QWidget* parent)
    : QWidget(parent)
{
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(6);

    auto* titleLabel = new QLabel(QStringLiteral("<b>%1</b>").arg(title), this);
    root->addWidget(titleLabel);

    auto* modeRow = new QHBoxLayout;
    modeRow->setContentsMargins(0, 0, 0, 0);
    modeRow->setSpacing(6);
    modeRow->addWidget(new QLabel(QStringLiteral("取点方式"), this));
    modeBox_ = new QComboBox(this);
    modeBox_->addItem(QStringLiteral("坐标点"), QStringLiteral("POINT"));
    modeBox_->addItem(QStringLiteral("区域随机"), QStringLiteral("RECT"));
    modeBox_->addItem(QStringLiteral("OCR识别"), QStringLiteral("OCR"));
    modeBox_->addItem(QStringLiteral("OpenCV识别"), QStringLiteral("OPENCV"));
    modeBox_->addItem(QStringLiteral("YOLO识别"), QStringLiteral("YOLO"));
    modeRow->addWidget(modeBox_, 1);
    root->addLayout(modeRow);

    // 用普通容器承载各取点方式页面，只显示当前页；隐藏页不参与布局，
    // 避免 QStackedWidget 按最大页高度占位导致两端的空白与滚动异常
    pageContainer_ = new QWidget(this);
    auto* pageLayout = new QVBoxLayout(pageContainer_);
    pageLayout->setContentsMargins(0, 0, 0, 0);
    pageLayout->setSpacing(0);
    root->addWidget(pageContainer_);

    auto addPage = [this, pageLayout](QWidget* page) {
        pageLayout->addWidget(page);
        pages_.append(page);
        page->hide();
    };

    auto makeGrid = [](QWidget* page) {
        auto* grid = new QGridLayout(page);
        grid->setContentsMargins(0, 0, 0, 0);
        grid->setHorizontalSpacing(4);
        grid->setVerticalSpacing(6);
        return grid;
    };

    // 1) 坐标点
    QWidget* pointPage = new QWidget(this);
    auto* pointGrid = makeGrid(pointPage);
    pointX_ = makePercentSpinBox(pointPage, 0.0);
    pointY_ = makePercentSpinBox(pointPage, 0.0);
    pointGrid->addWidget(new QLabel("X", pointPage), 0, 0);
    pointGrid->addWidget(pointX_, 0, 1);
    pointGrid->addWidget(new QLabel("Y", pointPage), 0, 2);
    pointGrid->addWidget(pointY_, 0, 3);
    pointGrid->setColumnStretch(1, 1);
    pointGrid->setColumnStretch(3, 1);
    addPage(pointPage);

    // 2) 矩形区域随机取点
    QWidget* rectPage = new QWidget(this);
    auto* rectGrid = makeGrid(rectPage);
    rectX_ = makePercentSpinBox(rectPage, 0.0);
    rectY_ = makePercentSpinBox(rectPage, 0.0);
    rectW_ = makePercentSpinBox(rectPage, 10.0);
    rectH_ = makePercentSpinBox(rectPage, 10.0);
    rectGrid->addWidget(new QLabel("X", rectPage), 0, 0);
    rectGrid->addWidget(rectX_, 0, 1);
    rectGrid->addWidget(new QLabel("Y", rectPage), 0, 2);
    rectGrid->addWidget(rectY_, 0, 3);
    rectGrid->addWidget(new QLabel("宽", rectPage), 1, 0);
    rectGrid->addWidget(rectW_, 1, 1);
    rectGrid->addWidget(new QLabel("高", rectPage), 1, 2);
    rectGrid->addWidget(rectH_, 1, 3);
    rectGrid->setColumnStretch(1, 1);
    rectGrid->setColumnStretch(3, 1);
    addPage(rectPage);

    // 3) OCR 文字 ROI
    QWidget* ocrPage = new QWidget(this);
    auto* ocrGrid = makeGrid(ocrPage);
    ocrText_ = new QLineEdit(ocrPage);
    ocrText_->setPlaceholderText(QStringLiteral("要识别的文字（精确匹配）"));
    ocrScore_ = makeScoreSpinBox(ocrPage, 0.55);
    ocrRoiX_ = makePercentSpinBox(ocrPage, 0.0);
    ocrRoiY_ = makePercentSpinBox(ocrPage, 0.0);
    ocrRoiW_ = makePercentSpinBox(ocrPage, 100.0);
    ocrRoiH_ = makePercentSpinBox(ocrPage, 100.0);
    ocrGrid->addWidget(new QLabel(QStringLiteral("文字"), ocrPage), 0, 0);
    ocrGrid->addWidget(ocrText_, 0, 1, 1, 3);
    ocrGrid->addWidget(new QLabel(QStringLiteral("分数"), ocrPage), 1, 0);
    ocrGrid->addWidget(ocrScore_, 1, 1);
    auto* searchXLabel = new QLabel(QStringLiteral("搜索X"), ocrPage);
    searchXLabel->setToolTip(QStringLiteral("OCR 搜索区域左上角 X / 宽高（百分比）"));
    ocrGrid->addWidget(searchXLabel, 2, 0);
    ocrGrid->addWidget(ocrRoiX_, 2, 1);
    auto* searchYLabel = new QLabel(QStringLiteral("Y"), ocrPage);
    searchYLabel->setToolTip(QStringLiteral("OCR 搜索区域左上角 Y（百分比）"));
    ocrGrid->addWidget(searchYLabel, 2, 2);
    ocrGrid->addWidget(ocrRoiY_, 2, 3);
    ocrGrid->addWidget(new QLabel(QStringLiteral("宽"), ocrPage), 3, 0);
    ocrGrid->addWidget(ocrRoiW_, 3, 1);
    ocrGrid->addWidget(new QLabel(QStringLiteral("高"), ocrPage), 3, 2);
    ocrGrid->addWidget(ocrRoiH_, 3, 3);
    enhUpscale_ = new QCheckBox(QStringLiteral("放大"), ocrPage);
    enhGrayscale_ = new QCheckBox(QStringLiteral("灰度"), ocrPage);
    enhContrast_ = new QCheckBox(QStringLiteral("对比度"), ocrPage);
    enhSharpen_ = new QCheckBox(QStringLiteral("锐化"), ocrPage);
    enhInvert_ = new QCheckBox(QStringLiteral("反色"), ocrPage);
    enhUpscale_->setChecked(true);
    auto* enhWidget = new QWidget(ocrPage);
    auto* enhGrid = new QGridLayout(enhWidget);
    enhGrid->setContentsMargins(0, 0, 0, 0);
    enhGrid->setHorizontalSpacing(4);
    enhGrid->setVerticalSpacing(4);
    enhGrid->addWidget(enhUpscale_, 0, 0);
    enhGrid->addWidget(enhGrayscale_, 0, 1);
    enhGrid->addWidget(enhContrast_, 0, 2);
    enhGrid->addWidget(enhSharpen_, 1, 0);
    enhGrid->addWidget(enhInvert_, 1, 1);
    ocrGrid->addWidget(new QLabel(QStringLiteral("增强"), ocrPage), 4, 0);
    ocrGrid->addWidget(enhWidget, 4, 1, 1, 3);
    ocrGrid->setColumnStretch(1, 1);
    ocrGrid->setColumnStretch(3, 1);
    addPage(ocrPage);

    // 4) OpenCV 模板匹配
    QWidget* cvPage = new QWidget(this);
    auto* cvGrid = makeGrid(cvPage);
    templateStatus_ = new QLabel(QStringLiteral("未选择模板"), cvPage);
    templateStatus_->setWordWrap(true);
    templateStatus_->setMinimumWidth(0);
    templateStatus_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    templateStatus_->setStyleSheet(QStringLiteral("color:#6b7280;"));
    cvGrid->addWidget(new QLabel(QStringLiteral("模板"), cvPage), 0, 0);
    cvGrid->addWidget(templateStatus_, 0, 1, 1, 3);
    auto* cvBtnWidget = new QWidget(cvPage);
    auto* cvBtnRow = new QHBoxLayout(cvBtnWidget);
    cvBtnRow->setContentsMargins(0, 0, 0, 0);
    cvBtnRow->setSpacing(6);
    auto* btnLocal = new QPushButton(QStringLiteral("本地模板"), cvBtnWidget);
    auto* btnCapture = new QPushButton(QStringLiteral("截图"), cvBtnWidget);
    cvBtnRow->addWidget(btnLocal);
    cvBtnRow->addWidget(btnCapture);
    cvGrid->addWidget(cvBtnWidget, 1, 1, 1, 3);
    opencvScore_ = makeScoreSpinBox(cvPage, 0.55);
    cvGrid->addWidget(new QLabel(QStringLiteral("分数"), cvPage), 2, 0);
    cvGrid->addWidget(opencvScore_, 2, 1);
    colorCheck_ = new QCheckBox(QStringLiteral("启用HSV颜色校验"), cvPage);
    cvGrid->addWidget(colorCheck_, 3, 1, 1, 3);
    cvGrid->setColumnStretch(1, 1);
    cvGrid->setColumnStretch(3, 1);
    connect(btnLocal, &QPushButton::clicked, this, [this]() { selectLocalTemplate(); });
    connect(btnCapture, &QPushButton::clicked, this, [this]() { captureTemplate(); });
    addPage(cvPage);

    // 5) YOLO 标签
    QWidget* yoloPage = new QWidget(this);
    auto* yoloGrid = makeGrid(yoloPage);
    yoloLabelBox_ = new QComboBox(yoloPage);
    yoloLabelBox_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    yoloLabelBox_->setMinimumContentsLength(8);
    yoloLabelBox_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    const QList<LabelInfo> labels = DetectionCatalog::allLabels();
    for (const LabelInfo& info : labels) {
        QString display = info.className;
        if (!info.function.isEmpty()) {
            display += QStringLiteral("（%1）").arg(info.function);
        }
        yoloLabelBox_->addItem(display, info.className);
    }
    if (yoloLabelBox_->count() == 0) {
        yoloLabelBox_->addItem(QStringLiteral("（标签目录为空）"), QString());
    }
    yoloScore_ = makeScoreSpinBox(yoloPage, 0.55);
    yoloGrid->addWidget(new QLabel(QStringLiteral("标签"), yoloPage), 0, 0);
    yoloGrid->addWidget(yoloLabelBox_, 0, 1, 1, 3);
    yoloGrid->addWidget(new QLabel(QStringLiteral("分数"), yoloPage), 1, 0);
    yoloGrid->addWidget(yoloScore_, 1, 1);
    yoloGrid->setColumnStretch(1, 1);
    yoloGrid->setColumnStretch(3, 1);
    addPage(yoloPage);

    // 默认显示第一页
    updateModePage(modeBox_->currentIndex());
    connect(modeBox_, &QComboBox::currentIndexChanged, this, [this](int index) {
        updateModePage(index);
        markChanged();
    });

    auto hookSpin = [this](QDoubleSpinBox* box) {
        connect(box, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this,
                [this](double) { markChanged(); });
    };
    auto hookCheck = [this](QCheckBox* box) {
        connect(box, &QCheckBox::toggled, this, [this](bool) { markChanged(); });
    };
    auto hookCombo = [this](QComboBox* box) {
        connect(box, &QComboBox::currentIndexChanged, this, [this](int) { markChanged(); });
    };

    hookSpin(pointX_); hookSpin(pointY_);
    hookSpin(rectX_); hookSpin(rectY_); hookSpin(rectW_); hookSpin(rectH_);
    hookSpin(ocrScore_);
    hookSpin(ocrRoiX_); hookSpin(ocrRoiY_); hookSpin(ocrRoiW_); hookSpin(ocrRoiH_);
    hookCheck(enhUpscale_); hookCheck(enhGrayscale_); hookCheck(enhContrast_);
    hookCheck(enhSharpen_); hookCheck(enhInvert_);
    hookSpin(opencvScore_); hookCheck(colorCheck_);
    hookCombo(yoloLabelBox_); hookSpin(yoloScore_);
    connect(ocrText_, &QLineEdit::textChanged, this, [this](const QString&) { markChanged(); });
}

void SwipeEndpointEditor::markChanged()
{
    if (onChanged) {
        onChanged();
    }
}

QString SwipeEndpointEditor::currentMode() const
{
    return modeBox_->currentData().toString();
}

void SwipeEndpointEditor::updateModePage(int index)
{
    if (!pageContainer_ || pages_.isEmpty()) {
        return;
    }
    const int target = (index >= 0 && index < pages_.size()) ? index : 0;
    for (int i = 0; i < pages_.size(); ++i) {
        pages_[i]->setVisible(i == target);
    }
    if (QLayout* layout = pageContainer_->layout()) {
        layout->activate();
    }
    pageContainer_->updateGeometry();
    updateGeometry();
}

void SwipeEndpointEditor::setInitialPoint(double x, double y)
{
    pointX_->setValue(x);
    pointY_->setValue(y);
    // 区域模式默认 10x10，以该点为中心保证初始预览合理
    const double w = rectW_->value();
    const double h = rectH_->value();
    rectX_->setValue(qBound(0.0, x - w / 2.0, 100.0 - w));
    rectY_->setValue(qBound(0.0, y - h / 2.0, 100.0 - h));
}

int SwipeEndpointEditor::enhanceFlags() const
{
    unsigned int flags = 0;
    if (enhUpscale_->isChecked()) flags |= static_cast<unsigned int>(ocr::Enhance::Upscale);
    if (enhGrayscale_->isChecked()) flags |= static_cast<unsigned int>(ocr::Enhance::Grayscale);
    if (enhContrast_->isChecked()) flags |= static_cast<unsigned int>(ocr::Enhance::Contrast);
    if (enhSharpen_->isChecked()) flags |= static_cast<unsigned int>(ocr::Enhance::Sharpen);
    if (enhInvert_->isChecked()) flags |= static_cast<unsigned int>(ocr::Enhance::AutoInvert);
    return static_cast<int>(flags);
}

void SwipeEndpointEditor::setEnhanceFlags(int flags)
{
    const auto enhance = static_cast<ocr::Enhance>(flags);
    enhUpscale_->setChecked(ocr::hasFlag(enhance, ocr::Enhance::Upscale));
    enhGrayscale_->setChecked(ocr::hasFlag(enhance, ocr::Enhance::Grayscale));
    enhContrast_->setChecked(ocr::hasFlag(enhance, ocr::Enhance::Contrast));
    enhSharpen_->setChecked(ocr::hasFlag(enhance, ocr::Enhance::Sharpen));
    enhInvert_->setChecked(ocr::hasFlag(enhance, ocr::Enhance::AutoInvert));
}

void SwipeEndpointEditor::setTemplatePixmap(const QPixmap& pix, int captureWidth, int captureHeight,
                                            const QString& sourceLabel)
{
    templatePixmap_ = pix;
    captureWidth_ = captureWidth;
    captureHeight_ = captureHeight;
    if (templatePixmap_.isNull()) {
        templateStatus_->setText(QStringLiteral("未选择模板"));
        return;
    }
    QString info = sourceLabel;
    if (!info.isEmpty()) {
        info += QStringLiteral(" ");
    }
    info += QStringLiteral("(%1x%2)").arg(templatePixmap_.width()).arg(templatePixmap_.height());
    if (captureWidth_ > 0 && captureHeight_ > 0) {
        info += QStringLiteral(" 截取分辨率 %1x%2").arg(captureWidth_).arg(captureHeight_);
    }
    templateStatus_->setText(info);
}

void SwipeEndpointEditor::selectLocalTemplate()
{
    ImageLibraryDialog dlg(this);
    if (dlg.exec() != QDialog::Accepted) {
        return;
    }
    const QString path = dlg.selectedImagePath();
    if (path.isEmpty()) {
        return;
    }
    QPixmap pix(path);
    if (pix.isNull()) {
        Logger::log(QString("读取本地模板图片失败: %1").arg(path));
        return;
    }
    const QSize captureSize = dlg.selectedCaptureSize();
    setTemplatePixmap(pix, captureSize.width(), captureSize.height(), QFileInfo(path).fileName());
    markChanged();
}

void SwipeEndpointEditor::captureTemplate()
{
    auto* sc = new ScreenCaptureWidget(nullptr);
    sc->show();
    connect(sc, &ScreenCaptureWidget::captureFinished, this, [this, sc](const QPixmap& pix) {
        sc->deleteLater();
        int capW = 0;
        int capH = 0;
        if (GameWindow::instance().locate()) {
            const HWND hwnd = GameWindow::instance().handle();
            if (hwnd) {
                RECT rc{};
                if (GetClientRect(hwnd, &rc)) {
                    capW = rc.right - rc.left;
                    capH = rc.bottom - rc.top;
                }
            }
        }
        setTemplatePixmap(pix, capW, capH, QStringLiteral("截图模板"));
        markChanged();
    });
}

void SwipeEndpointEditor::loadFromJson(const QJsonObject& obj, const QString& prefix)
{
    const QString mode = obj.value(prefix + QStringLiteral("Mode")).toString().trimmed().toUpper();
    int modeIndex = modeBox_->findData(mode.isEmpty() ? QStringLiteral("POINT") : mode);
    if (modeIndex < 0) {
        modeIndex = modeBox_->findData(QStringLiteral("POINT"));
    }
    modeBox_->setCurrentIndex(modeIndex);

    // 旧配置只有 X/Y（缺 Mode），按坐标点回显；缺字段时保留构造函数初始值
    if (obj.contains(prefix + QStringLiteral("X"))) {
        pointX_->setValue(obj.value(prefix + QStringLiteral("X")).toDouble());
    }
    if (obj.contains(prefix + QStringLiteral("Y"))) {
        pointY_->setValue(obj.value(prefix + QStringLiteral("Y")).toDouble());
    }
    if (obj.contains(prefix + QStringLiteral("RectX"))) {
        rectX_->setValue(obj.value(prefix + QStringLiteral("RectX")).toDouble());
    }
    if (obj.contains(prefix + QStringLiteral("RectY"))) {
        rectY_->setValue(obj.value(prefix + QStringLiteral("RectY")).toDouble());
    }
    if (obj.contains(prefix + QStringLiteral("RectW"))) {
        rectW_->setValue(obj.value(prefix + QStringLiteral("RectW")).toDouble());
    }
    if (obj.contains(prefix + QStringLiteral("RectH"))) {
        rectH_->setValue(obj.value(prefix + QStringLiteral("RectH")).toDouble());
    }

    if (obj.contains(prefix + QStringLiteral("OcrText"))) {
        ocrText_->setText(obj.value(prefix + QStringLiteral("OcrText")).toString());
    }
    if (obj.contains(prefix + QStringLiteral("OcrScore"))) {
        ocrScore_->setValue(obj.value(prefix + QStringLiteral("OcrScore")).toDouble(0.55));
    }
    if (obj.contains(prefix + QStringLiteral("OcrRoiX"))) {
        ocrRoiX_->setValue(obj.value(prefix + QStringLiteral("OcrRoiX")).toDouble(0.0));
    }
    if (obj.contains(prefix + QStringLiteral("OcrRoiY"))) {
        ocrRoiY_->setValue(obj.value(prefix + QStringLiteral("OcrRoiY")).toDouble(0.0));
    }
    if (obj.contains(prefix + QStringLiteral("OcrRoiW"))) {
        ocrRoiW_->setValue(obj.value(prefix + QStringLiteral("OcrRoiW")).toDouble(100.0));
    }
    if (obj.contains(prefix + QStringLiteral("OcrRoiH"))) {
        ocrRoiH_->setValue(obj.value(prefix + QStringLiteral("OcrRoiH")).toDouble(100.0));
    }
    if (obj.contains(prefix + QStringLiteral("OcrEnhance"))) {
        setEnhanceFlags(obj.value(prefix + QStringLiteral("OcrEnhance"))
                            .toInt(static_cast<int>(ocr::Enhance::Upscale)));
    }

    // OpenCV 模板
    templatePixmap_ = QPixmap();
    captureWidth_ = 0;
    captureHeight_ = 0;
    if (obj.contains(prefix + QStringLiteral("CaptureWidth"))) {
        captureWidth_ = obj.value(prefix + QStringLiteral("CaptureWidth")).toInt(0);
    }
    if (obj.contains(prefix + QStringLiteral("CaptureHeight"))) {
        captureHeight_ = obj.value(prefix + QStringLiteral("CaptureHeight")).toInt(0);
    }
    const QString imageRef = obj.value(prefix + QStringLiteral("Image")).toString();
    if (!imageRef.isEmpty()) {
        if (vision::looksLikeInlineImage(imageRef)) {
            const QByteArray bytes = vision::decodeInlineImage(imageRef);
            QPixmap pix;
            if (!bytes.isEmpty() && pix.loadFromData(bytes)) {
                setTemplatePixmap(pix, captureWidth_, captureHeight_, QStringLiteral("内联模板"));
            } else {
                templateStatus_->setText(QStringLiteral("模板图片解码失败"));
            }
        } else {
            const QFileInfo fi(imageRef);
            const QString path = fi.isAbsolute() ? imageRef
                                                 : AppPaths::instance().screenshotPath() + imageRef;
            QPixmap pix(path);
            if (!pix.isNull()) {
                setTemplatePixmap(pix, captureWidth_, captureHeight_, fi.fileName());
            } else {
                templateStatus_->setText(QStringLiteral("模板加载失败: %1").arg(imageRef));
            }
        }
    } else {
        templateStatus_->setText(QStringLiteral("未选择模板"));
    }
    if (obj.contains(prefix + QStringLiteral("OcvScore"))) {
        opencvScore_->setValue(obj.value(prefix + QStringLiteral("OcvScore")).toDouble(0.55));
    }
    if (obj.contains(prefix + QStringLiteral("ColorCheck"))) {
        colorCheck_->setChecked(obj.value(prefix + QStringLiteral("ColorCheck")).toBool(false));
    }

    // YOLO 标签
    const QString yoloLabel = obj.value(prefix + QStringLiteral("YoloLabel")).toString();
    if (!yoloLabel.isEmpty()) {
        int idx = yoloLabelBox_->findData(yoloLabel);
        if (idx < 0) {
            yoloLabelBox_->addItem(yoloLabel, yoloLabel);
            idx = yoloLabelBox_->count() - 1;
        }
        yoloLabelBox_->setCurrentIndex(idx);
    }
    if (obj.contains(prefix + QStringLiteral("YoloScore"))) {
        yoloScore_->setValue(obj.value(prefix + QStringLiteral("YoloScore")).toDouble(0.55));
    }

    updateModePage(modeBox_->currentIndex());
}

void SwipeEndpointEditor::writeToJson(QJsonObject& obj, const QString& prefix) const
{
    obj[prefix + QStringLiteral("Mode")] = currentMode();
    obj[prefix + QStringLiteral("X")] = pointX_->value();
    obj[prefix + QStringLiteral("Y")] = pointY_->value();
    obj[prefix + QStringLiteral("RectX")] = rectX_->value();
    obj[prefix + QStringLiteral("RectY")] = rectY_->value();
    obj[prefix + QStringLiteral("RectW")] = rectW_->value();
    obj[prefix + QStringLiteral("RectH")] = rectH_->value();

    obj[prefix + QStringLiteral("OcrText")] = ocrText_->text();
    obj[prefix + QStringLiteral("OcrScore")] = ocrScore_->value();
    obj[prefix + QStringLiteral("OcrRoiX")] = ocrRoiX_->value();
    obj[prefix + QStringLiteral("OcrRoiY")] = ocrRoiY_->value();
    obj[prefix + QStringLiteral("OcrRoiW")] = ocrRoiW_->value();
    obj[prefix + QStringLiteral("OcrRoiH")] = ocrRoiH_->value();
    obj[prefix + QStringLiteral("OcrEnhance")] = enhanceFlags();

    obj[prefix + QStringLiteral("Image")] = imageToDataUri(templatePixmap_);
    obj[prefix + QStringLiteral("OcvScore")] = opencvScore_->value();
    obj[prefix + QStringLiteral("ColorCheck")] = colorCheck_->isChecked();
    obj[prefix + QStringLiteral("CaptureWidth")] = captureWidth_;
    obj[prefix + QStringLiteral("CaptureHeight")] = captureHeight_;

    obj[prefix + QStringLiteral("YoloLabel")] = yoloLabelBox_->currentData().toString();
    obj[prefix + QStringLiteral("YoloScore")] = yoloScore_->value();
}

bool SwipeEndpointEditor::previewMarker(QPointF& pointPercent, QRectF& roiPercent) const
{
    const QString mode = currentMode();
    if (mode == QStringLiteral("POINT")) {
        pointPercent = QPointF(pointX_->value(), pointY_->value());
        roiPercent = QRectF();
        return true;
    }
    if (mode == QStringLiteral("RECT")) {
        const QRectF roi(rectX_->value(), rectY_->value(),
                         rectW_->value(), rectH_->value());
        roiPercent = roi;
        pointPercent = roi.center();
        return roi.width() > 0.0 && roi.height() > 0.0;
    }
    // OCR/OpenCV/YOLO 运行期才识别出 ROI，静态预览不显示端点标记
    pointPercent = QPointF(pointX_->value(), pointY_->value());
    roiPercent = QRectF();
    return false;
}

void SwipeEndpointEditor::applyPickedPoint(double xPercent, double yPercent)
{
    const QString mode = currentMode();
    if (mode == QStringLiteral("POINT")) {
        pointX_->setValue(xPercent);
        pointY_->setValue(yPercent);
        return;
    }
    if (mode == QStringLiteral("RECT")) {
        const double w = rectW_->value();
        const double h = rectH_->value();
        const double x = qBound(0.0, xPercent - w / 2.0, std::max(0.0, 100.0 - w));
        const double y = qBound(0.0, yPercent - h / 2.0, std::max(0.0, 100.0 - h));
        rectX_->setValue(x);
        rectY_->setValue(y);
    }
}

SwipeForm::SwipeForm(QWidget *parent) :
    QWidget(parent) {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(6);

    auto* topForm = new QFormLayout;
    topForm->setContentsMargins(0, 0, 0, 0);
    topForm->setHorizontalSpacing(6);
    topForm->setVerticalSpacing(8);
    taskNameEdit_ = new QLineEdit(this);
    topForm->addRow(QStringLiteral("任务名称"), taskNameEdit_);
    root->addLayout(topForm);

    // 中段配置可滚动：两端支持多种取点方式，内容较高避免挤压预览
    auto* scroll = new QScrollArea(this);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto* content = new QWidget(scroll);
    auto* contentLayout = new QVBoxLayout(content);
    contentLayout->setContentsMargins(0, 0, 4, 0);
    contentLayout->setSpacing(10);

    fromEditor_ = new SwipeEndpointEditor(QStringLiteral("起点A（按下）"), content);
    fromEditor_->setInitialPoint(0.0, 0.0);
    toEditor_ = new SwipeEndpointEditor(QStringLiteral("终点B（抬起）"), content);
    toEditor_->setInitialPoint(100.0, 100.0);
    contentLayout->addWidget(fromEditor_);
    contentLayout->addWidget(toEditor_);

    auto* optionsForm = new QFormLayout;
    optionsForm->setContentsMargins(0, 0, 0, 0);
    optionsForm->setHorizontalSpacing(6);
    optionsForm->setVerticalSpacing(8);

    durationBox_ = new QSpinBox(content);
    durationBox_->setRange(100, 10000);
    durationBox_->setSingleStep(100);
    durationBox_->setSuffix(QStringLiteral(" ms"));
    durationBox_->setValue(500);
    durationBox_->setToolTip(QStringLiteral("从按下到抬起的总时长（毫秒）"));
    optionsForm->addRow(QStringLiteral("滑动时长"), durationBox_);

    errorHandleBox_ = new QComboBox(content);
    errorHandleBox_->addItem(QStringLiteral("继续执行任务"), QStringLiteral("next"));
    errorHandleBox_->addItem(QStringLiteral("跳转步骤"), QStringLiteral("jump"));
    errorHandleBox_->addItem(QStringLiteral("跳过本次循环"), QStringLiteral("continue"));
    errorHandleBox_->addItem(QStringLiteral("停止执行任务"), QStringLiteral("break"));
    errorHandleBox_->addItem(QStringLiteral("重试"), QStringLiteral("retry"));
    errorHandleBox_->setCurrentIndex(errorHandleBox_->findData(QStringLiteral("break")));
    optionsForm->addRow(QStringLiteral("失败处理"), errorHandleBox_);

    stepInputLabel_ = new QLabel(QStringLiteral("跳转步骤"), content);
    stepInputBox_ = new QComboBox(content);
    stepInputLabel_->hide();
    stepInputBox_->hide();
    optionsForm->addRow(stepInputLabel_, stepInputBox_);

    autoCancelCollabCheckBox_ = new QCheckBox(content);
    auto* autoCancelCollabLabel = new QLabel(QStringLiteral("自动协作关闭"), content);
    autoCancelCollabLabel->setToolTip(
        QStringLiteral("开启后本步骤滑动前自动扫描协作邀请弹窗并点击关闭，避免滑到弹窗上（仅当前步骤生效，非全局）"));
    optionsForm->addRow(autoCancelCollabLabel, autoCancelCollabCheckBox_);

    contentLayout->addLayout(optionsForm);
    contentLayout->addStretch();
    scroll->setWidget(content);
    root->addWidget(scroll, 1);

    auto* previewBar = new QHBoxLayout;
    previewBar->setContentsMargins(0, 0, 0, 0);
    previewBar->setSpacing(6);
    previewBar->addWidget(new QLabel(QStringLiteral("点击取点到"), this));
    radioPoint1_ = new QRadioButton(QStringLiteral("点1"), this);
    radioPoint2_ = new QRadioButton(QStringLiteral("点2"), this);
    radioPoint1_->setChecked(true);
    previewBar->addWidget(radioPoint1_);
    previewBar->addWidget(radioPoint2_);
    previewBar->addStretch();
    captureButton_ = new QToolButton(this);
    captureButton_->setText(QStringLiteral("截图获取"));
    captureButton_->setToolTip(QStringLiteral("截取当前游戏画面作为预览底图"));
    previewBar->addWidget(captureButton_);
    root->addLayout(previewBar);

    swipePreview_ = new SwipePreviewWidget(this);
    swipePreview_->setMinimumHeight(150);
    swipePreview_->setMaximumHeight(190);
    root->addWidget(swipePreview_);

    fromEditor_->onChanged = [this]() { updateSwipePreview(); };
    toEditor_->onChanged = [this]() { updateSwipePreview(); };

    connect(captureButton_, &QToolButton::clicked, this, &SwipeForm::onCaptureImageClicked);
    connect(radioPoint1_, &QRadioButton::toggled, this, [this](bool checked) {
        if (checked && swipePreview_) {
            swipePreview_->setActivePoint(1);
        }
    });
    connect(radioPoint2_, &QRadioButton::toggled, this, [this](bool checked) {
        if (checked && swipePreview_) {
            swipePreview_->setActivePoint(2);
        }
    });

    // 点击预览取点：按当前端点取点方式写回坐标/区域，识别模式自动忽略
    connect(swipePreview_, &SwipePreviewWidget::pointPicked, this,
            [this](int pointIndex, double x, double y) {
        SwipeEndpointEditor* editor = (pointIndex == 2) ? toEditor_ : fromEditor_;
        if (editor) {
            editor->applyPickedPoint(x, y);
        }
        updateSwipePreview();
    });

    connect(errorHandleBox_, &QComboBox::currentIndexChanged, this, [this](int index) {
        // 当值为1（跳转步骤）时显示stepInput，其他值隐藏
        if (index == 1) {
            initStepInputBoxSelect(currentConfigId, stepDataCopy["stepsId"].toString());
            stepInputBox_->show();
            stepInputLabel_->show();
        } else {
            stepInputBox_->hide();
            stepInputLabel_->hide();
        }
    });

    updateSwipePreview();
}

SwipeForm::~SwipeForm() = default;

void SwipeForm::loadFromJson(const QString &configId, const QJsonObject &obj)
{
    currentConfigId = configId;
    stepDataCopy = obj;

    taskNameEdit_->setText(obj["taskName"].toString());
    autoCancelCollabCheckBox_->setChecked(obj["autoCancelCollab"].toBool(false));

    // 起点（按下）/终点（抬起）：旧配置无 *Mode 字段按坐标点回显，缺省沿用初始点
    fromEditor_->loadFromJson(obj, QStringLiteral("swipeFrom"));
    toEditor_->loadFromJson(obj, QStringLiteral("swipeTo"));
    updateSwipePreview();

    durationBox_->setValue(obj["swipeDurationMs"].toInt(500));

    const QString currentIdentifyErrorHandle = obj["identifyErrorHandle"].toString();
    const int identifyErrorHandleIndex = errorHandleBox_->findData(currentIdentifyErrorHandle);
    if (identifyErrorHandleIndex >= 0) {
        errorHandleBox_->setCurrentIndex(identifyErrorHandleIndex);
        if (identifyErrorHandleIndex == 1) {
            initStepInputBoxSelect(configId, obj["stepsId"].toString());
            const QString targetId = obj["jumpStepsId"].toString().trimmed();
            const int stepInputBoxIndex = stepInputBox_->findData(targetId);
            if (stepInputBoxIndex != -1) {
                stepInputBox_->setCurrentIndex(stepInputBoxIndex);
            }
        }
    } else {
        // 如果配置值不在选项中，使用默认值（停止执行任务）
        errorHandleBox_->setCurrentIndex(errorHandleBox_->findData(QStringLiteral("break")));
    }
}

void SwipeForm::updateSwipePreview()
{
    if (!swipePreview_ || !fromEditor_ || !toEditor_) {
        return;
    }

    QPointF p;
    QRectF roi;
    const bool fromVisible = fromEditor_->previewMarker(p, roi);
    swipePreview_->setPointVisible(1, fromVisible);
    swipePreview_->setPoint1Percent(p.x(), p.y());
    swipePreview_->setPointRoiPercent(1, fromVisible ? roi : QRectF());

    const bool toVisible = toEditor_->previewMarker(p, roi);
    swipePreview_->setPointVisible(2, toVisible);
    swipePreview_->setPoint2Percent(p.x(), p.y());
    swipePreview_->setPointRoiPercent(2, toVisible ? roi : QRectF());
}

void SwipeForm::onCaptureImageClicked()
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

    // 与滑动链路使用同一份截图，因此预览比例即实际滑动坐标比例
    cv::Mat rgb;
    cv::cvtColor(winImg, rgb, cv::COLOR_BGR2RGB);
    const QImage qimg(rgb.data, rgb.cols, rgb.rows,
                      static_cast<int>(rgb.step), QImage::Format_RGB888);

    // QImage 未拷贝 rgb 的数据，转成 QPixmap 前必须深拷贝，避免 rgb 析构后悬垂
    swipePreview_->setImage(QPixmap::fromImage(qimg.copy()));
    updateSwipePreview();
    Logger::log(QString("已获取游戏截图作为预览底图：%1x%2").arg(winImg.cols).arg(winImg.rows));
}

void SwipeForm::initStepInputBoxSelect(QString configId, const QString &stepsId)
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
        stepInputBox_->clear();
        for (auto it = stepSelect.cbegin(); it != stepSelect.cend(); ++it) {
            stepInputBox_->addItem(it.key(), it.value());
        }
    }
}

QJsonObject SwipeForm::toJson() const
{
    QJsonObject obj;
    if (stepDataCopy.isEmpty())
    {
        obj["stepsId"] = QUuid::createUuid().toString(QUuid::WithoutBraces);  // UUID;
    }
    else
    {
        obj["stepsId"] = stepDataCopy["stepsId"]; //复制原始UUID
    }
    obj["type"] = "SWIPE";
    obj["taskName"] = taskNameEdit_->text();
    obj["autoCancelCollab"] = autoCancelCollabCheckBox_->isChecked();

    fromEditor_->writeToJson(obj, QStringLiteral("swipeFrom"));
    toEditor_->writeToJson(obj, QStringLiteral("swipeTo"));

    obj["swipeDurationMs"] = durationBox_->value();
    obj["identifyErrorHandle"] = errorHandleBox_->currentData().toString();

    //如果是跳转
    if (comparesEqual(obj["identifyErrorHandle"].toString(), "jump"))
    {
        obj["jumpStepsId"] = stepInputBox_->currentData().toString();
    }
    else
    {
        obj["jumpStepsId"] = QJsonValue::Null;
    }
    return obj;
}
