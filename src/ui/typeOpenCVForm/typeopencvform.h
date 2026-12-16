//
// Created by CZY on 2025/9/30.
//

#ifndef TYPEOPENCVFORM_H
#define TYPEOPENCVFORM_H

#include <QJsonObject>
#include <QWidget>


QT_BEGIN_NAMESPACE
namespace Ui { class TypeOpenCVForm; }
QT_END_NAMESPACE

class TypeOpenCVForm : public QWidget {
Q_OBJECT

public:
    explicit TypeOpenCVForm(QWidget *parent = nullptr);
    ~TypeOpenCVForm() override;
    void loadFromJson(const QString &configId, const QJsonObject &obj);
    void initStepInputBoxSelect(QString configId, const QString &stepsId);
    QJsonObject toJson() const;


private slots:
    void onCaptureButtonClicked();
    void onSelectLocalButtonClicked();
    void updatePreview() const;

private:
    Ui::TypeOpenCVForm *ui;
    QPixmap capturedImage;  // 保存截图
    QPixmap originalPixmap_;
    QString currentConfigId;
    QJsonObject stepDataCopy;
    QMap<QString,QString> stepSelect;
    int templateCaptureWidth_ = 0;   // 模板截取时游戏窗口客户区宽度
    int templateCaptureHeight_ = 0;  // 模板截取时游戏窗口客户区高度
};


#endif //TYPEOPENCVFORM_H
