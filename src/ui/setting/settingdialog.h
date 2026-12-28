//
// Created by CZY on 2025/10/15.
//

#ifndef SETTINGDIALOG_H
#define SETTINGDIALOG_H

#include <QDialog>

class QCheckBox;
class QDoubleSpinBox;
class QSpinBox;

QT_BEGIN_NAMESPACE
namespace Ui { class SettingDialog; }
QT_END_NAMESPACE

class SettingDialog : public QDialog {
Q_OBJECT

public:
    explicit SettingDialog(QWidget *parent = nullptr);
    ~SettingDialog() override;

protected:
    // 吞掉数字输入框/下拉框的滚轮事件，防止误改数值
    bool eventFilter(QObject *watched, QEvent *event) override;

private slots:
    void initSetting() const;  // 初始化设置显示
    void onSaveClicked();      // 保存配置
    void onCancelClicked();    // 取消
    void onConfigExportClicked(); // 导出方案配置到文件
    void onConfigImportClicked(); // 从文件导入方案配置

signals:
    // 设置内导入方案配置成功后发出，主窗口据此刷新方案列表与表单
    void configImported();

private:
    Ui::SettingDialog *ui;

    // 识别配置页控件（页面内容由 buildRecognitionPage 动态构建）
    QCheckBox *m_globalAutoCancelCollab = nullptr;
    QSpinBox *m_opencvColorHueTol = nullptr;
    QSpinBox *m_opencvColorSatTol = nullptr;
    QSpinBox *m_opencvColorValTol = nullptr;
    QDoubleSpinBox *m_yoloNmsThreshold = nullptr;
    QSpinBox *m_ocrMaxSideLen = nullptr;
    QDoubleSpinBox *m_ocrBoxScoreThresh = nullptr;
    QDoubleSpinBox *m_ocrBoxThresh = nullptr;
    QDoubleSpinBox *m_ocrUnclipRatio = nullptr;

    // 构建识别配置页的分组卡片与参数说明
    void buildRecognitionPage();

    // 保存配置到文件
    bool saveConfigToFile(const QJsonObject& config);
    // 应用配置到系统
    void applySettings();
};


#endif //SETTINGDIALOG_H
