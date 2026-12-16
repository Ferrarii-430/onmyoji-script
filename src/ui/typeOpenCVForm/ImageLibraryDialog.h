#pragma once

// 本地模板资源库选择弹窗：
//   扫描 src/resource/screenshot 下的模板图片，网格展示缩略图与文件名，
//   支持按名称搜索、右侧预览大图与分辨率信息；选中后确定即可作为当前
//   OpenCV 步骤的模板图（后续由步骤保存流程统一落盘）。
//   同时读取该模板的 benchmark/<name>.json 侧载截取分辨率，保证匹配基准一致。

#include <QDialog>
#include <QSize>
#include <QString>

class QLabel;
class QLineEdit;
class QListWidget;
class QListWidgetItem;
class QPushButton;

class ImageLibraryDialog : public QDialog
{
    Q_OBJECT

public:
    explicit ImageLibraryDialog(QWidget* parent = nullptr);

    // 用户确认选中的图片绝对路径；未选择时为空
    QString selectedImagePath() const;
    // 选中模板记录的游戏窗口截取分辨率；无侧载时为 (0,0)
    QSize selectedCaptureSize() const;

private:
    void loadImages();
    void applyFilter(const QString& text);
    void onCurrentItemChanged(QListWidgetItem* current);
    void acceptCurrent();

    QLineEdit*    m_search = nullptr;
    QListWidget*  m_list = nullptr;
    QLabel*       m_preview = nullptr;
    QLabel*       m_nameLabel = nullptr;
    QLabel*       m_metaLabel = nullptr;
    QLabel*       m_countLabel = nullptr;
    QPushButton*  m_okBtn = nullptr;

    QSize m_selectedCaptureSize;
};
