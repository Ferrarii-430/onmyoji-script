//
// Created by CZY on 2026/10/15.
//

#ifndef SWIPE_FORM_H
#define SWIPE_FORM_H

#include <QJsonObject>
#include <QMap>
#include <QString>
#include <QWidget>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QRadioButton;
class QSpinBox;
class QToolButton;
class SwipeEndpointEditor;
class SwipePreviewWidget;

// 滑动步骤表单：
// 起点（按下）/终点（抬起）各自可设为：
//   - 固定百分比坐标点
//   - 百分比矩形区域内随机点
//   - OCR / OpenCV / YOLO 识别 ROI 框内随机点（运行时先识别再拖拽）
// 旧配置没有 *Mode 字段时仍按原百分比坐标点执行，保持兼容。
// 预览复用截图获取作为底图，点击预览可快速取坐标（仅坐标/区域模式生效）。
class SwipeForm : public QWidget {
Q_OBJECT

public:
    explicit SwipeForm(QWidget *parent = nullptr);
    ~SwipeForm() override;
    void loadFromJson(const QString &configId, const QJsonObject& obj);
    void initStepInputBoxSelect(QString configId, const QString& stepsId);
    QJsonObject toJson() const;

private slots:
    void onCaptureImageClicked();
    void updateSwipePreview();

private:
    SwipeEndpointEditor* fromEditor_ = nullptr;
    SwipeEndpointEditor* toEditor_ = nullptr;
    QLineEdit* taskNameEdit_ = nullptr;
    QSpinBox* durationBox_ = nullptr;
    QComboBox* errorHandleBox_ = nullptr;
    QLabel* stepInputLabel_ = nullptr;
    QComboBox* stepInputBox_ = nullptr;
    QCheckBox* autoCancelCollabCheckBox_ = nullptr;
    QRadioButton* radioPoint1_ = nullptr;
    QRadioButton* radioPoint2_ = nullptr;
    QToolButton* captureButton_ = nullptr;
    SwipePreviewWidget* swipePreview_ = nullptr;

    QString currentConfigId;
    QJsonObject stepDataCopy;
    QMap<QString,QString> stepSelect;
};
#endif //SWIPE_FORM_H
