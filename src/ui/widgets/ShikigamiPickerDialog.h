#pragma once

// 式神优先级选择弹窗：
//   左侧：shishen.json 全量式神 + 搜索框，勾选即加入右侧
//   右侧：优先级队列，支持拖拽调整顺序
// 确定后以「id,id,id」的形式返回，顺序即优先级。

#include <QDialog>
#include <QHash>
#include <QJsonObject>
#include <QString>
#include <QStringList>

class QLineEdit;
class QListWidget;
class QListWidgetItem;
class QPushButton;

class ShikigamiPickerDialog : public QDialog
{
public:
    // csv: 已选中的式神 id（逗号分隔，靠前优先）
    explicit ShikigamiPickerDialog(const QString& csv, QWidget* parent = nullptr,
                                   bool itemsOnly = false);

    // 按当前优先级顺序输出 id csv
    QString selectedCsv() const;

private:
    void loadShikigami(bool itemsOnly);
    void ensureSelected(const QString& id);
    void applyFilter(const QString& text);
    void syncRemoveButton();

    QLineEdit*   m_search = nullptr;
    QListWidget* m_all = nullptr;
    QListWidget* m_picked = nullptr;
    QPushButton* m_removeBtn = nullptr;
    QHash<QString, QString> m_nameById;   // id -> 名称
    bool m_itemsOnly = false;
};
