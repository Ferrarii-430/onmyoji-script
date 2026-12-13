//
// Created by CZY on 2025/10/11.
//

#ifndef OCR_FORM_H
#define OCR_FORM_H

#include <QJsonObject>
#include <QWidget>
#include <QPixmap>


QT_BEGIN_NAMESPACE
namespace Ui { class OcrForm; }
QT_END_NAMESPACE

class OcrForm : public QWidget {
Q_OBJECT

public:
    explicit OcrForm(QWidget *parent = nullptr);
    ~OcrForm() override;
    void loadFromJson(const QString &configId, const QJsonObject& obj);
    void initStepInputBoxSelect(QString configId, const QString& stepsId);
    QJsonObject toJson() const;

private slots:
    void onCaptureImageClicked();
    // 区域数值与剪贴板互转，格式：76.5, 0.0, 23.5, 8.9
    void onExportRoiClicked();
    void onImportRoiClicked();
    void updateRoiPreview();

private:
    // 汇总各增强复选框，返回 ocr::Enhance 位掩码；未勾选任何项时为 0
    int enhanceFlagsFromUi() const;
    // 按位掩码回填各增强复选框
    void setEnhanceFlagsToUi(int flags) const;

    Ui::OcrForm *ui;
    QString currentConfigId;
    QJsonObject stepDataCopy;
    QMap<QString,QString> stepSelect;
};


#endif //OCR_FORM_H
