#include "ShikigamiPickerDialog.h"

#include <QCoreApplication>
#include <QFile>
#include <QHBoxLayout>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QVBoxLayout>

namespace {
constexpr int kIdRole = Qt::UserRole + 1;

QString displayText(const QString& id, const QString& name)
{
    return name.isEmpty() ? id : QStringLiteral("%1  (%2)").arg(name, id);
}
} // namespace

ShikigamiPickerDialog::ShikigamiPickerDialog(const QString& csv, QWidget* parent)
    : QDialog(parent)
{
    setWindowTitle(QStringLiteral("选择优先式神"));
    resize(760, 540);

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(12, 12, 12, 12);
    root->setSpacing(8);

    auto* hint = new QLabel(
        QStringLiteral("勾选左侧式神加入优先级；右侧列表可拖拽调整顺序，靠上的优先。"), this);
    hint->setStyleSheet(QStringLiteral("color:#6b7280;"));
    root->addWidget(hint);

    auto* body = new QHBoxLayout();
    body->setSpacing(10);
    root->addLayout(body, 1);

    // 左：搜索 + 全量列表
    auto* left = new QVBoxLayout();
    m_search = new QLineEdit(this);
    m_search->setPlaceholderText(QStringLiteral("搜索式神名称或 id"));
    m_search->setClearButtonEnabled(true);
    left->addWidget(m_search);

    m_all = new QListWidget(this);
    m_all->setSelectionMode(QAbstractItemView::NoSelection);
    left->addWidget(m_all, 1);
    loadShikigami();          // 必须在 m_all 建好之后，否则 QListWidgetItem 拿到空父控件
    body->addLayout(left, 1);

    // 中：添加按钮
    auto* mid = new QVBoxLayout();
    mid->addStretch(1);
    auto* addBtn = new QPushButton(QStringLiteral("加入 →"), this);
    addBtn->setCursor(Qt::PointingHandCursor);
    mid->addWidget(addBtn);
    m_removeBtn = new QPushButton(QStringLiteral("← 移除"), this);
    m_removeBtn->setCursor(Qt::PointingHandCursor);
    mid->addWidget(m_removeBtn);
    mid->addStretch(1);
    body->addLayout(mid);

    // 右：优先级队列（可拖拽）
    auto* right = new QVBoxLayout();
    right->addWidget(new QLabel(QStringLiteral("优先级（从上到下）"), this));
    m_picked = new QListWidget(this);
    m_picked->setDragDropMode(QAbstractItemView::InternalMove);
    m_picked->setDefaultDropAction(Qt::MoveAction);
    m_picked->setSelectionMode(QAbstractItemView::SingleSelection);
    right->addWidget(m_picked, 1);
    body->addLayout(right, 1);

    // 底部
    auto* bottom = new QHBoxLayout();
    bottom->addStretch(1);
    auto* okBtn = new QPushButton(QStringLiteral("确定"), this);
    okBtn->setDefault(true);
    auto* cancelBtn = new QPushButton(QStringLiteral("取消"), this);
    bottom->addWidget(okBtn);
    bottom->addWidget(cancelBtn);
    root->addLayout(bottom);

    // 初始化已选
    for (const QString& one : csv.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
        const QString id = one.trimmed();
        if (!id.isEmpty()) ensureSelected(id);
    }

    connect(m_search, &QLineEdit::textChanged, this,
            [this](const QString& t) { applyFilter(t); });
    connect(addBtn, &QPushButton::clicked, this, [this]() {
        for (int i = 0; i < m_all->count(); ++i) {
            QListWidgetItem* it = m_all->item(i);
            if (it->checkState() == Qt::Checked) {
                ensureSelected(it->data(kIdRole).toString());
            }
        }
    });
    connect(m_removeBtn, &QPushButton::clicked, this, [this]() {
        delete m_picked->takeItem(m_picked->currentRow());
        syncRemoveButton();
    });
    connect(m_picked, &QListWidget::currentRowChanged, this,
            [this](int) { syncRemoveButton(); });
    connect(okBtn, &QPushButton::clicked, this, &QDialog::accept);
    connect(cancelBtn, &QPushButton::clicked, this, &QDialog::reject);

    // 勾选即加入，减少一次点击
    connect(m_all, &QListWidget::itemChanged, this, [this](QListWidgetItem* it) {
        if (it->checkState() == Qt::Checked) {
            ensureSelected(it->data(kIdRole).toString());
        }
    });

    syncRemoveButton();
}

void ShikigamiPickerDialog::loadShikigami()
{
    QFile f(QCoreApplication::applicationDirPath()
            + QStringLiteral("/src/resource/shishen.json"));
    if (!f.open(QIODevice::ReadOnly)) {
        return;
    }
    const QJsonObject root = QJsonDocument::fromJson(f.readAll()).object();
    for (auto it = root.constBegin(); it != root.constEnd(); ++it) {
        const QString id = it.key();
        const QString name = it.value().toObject()
                                 .value(QStringLiteral("name")).toString();
        m_nameById.insert(id, name);

        auto* item = new QListWidgetItem(displayText(id, name), m_all);
        item->setData(kIdRole, id);
        item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
        item->setCheckState(Qt::Unchecked);
    }
    m_all->sortItems();
}

void ShikigamiPickerDialog::ensureSelected(const QString& id)
{
    if (id.isEmpty()) return;
    for (int i = 0; i < m_picked->count(); ++i) {
        if (m_picked->item(i)->data(kIdRole).toString() == id) return;
    }
    auto* item = new QListWidgetItem(displayText(id, m_nameById.value(id)), m_picked);
    item->setData(kIdRole, id);
    item->setFlags(item->flags() | Qt::ItemIsDragEnabled);

    // 左侧同步勾选，避免重复添加
    for (int i = 0; i < m_all->count(); ++i) {
        if (m_all->item(i)->data(kIdRole).toString() == id) {
            m_all->item(i)->setCheckState(Qt::Checked);
            break;
        }
    }
    syncRemoveButton();
}

void ShikigamiPickerDialog::applyFilter(const QString& text)
{
    const QString t = text.trimmed();
    for (int i = 0; i < m_all->count(); ++i) {
        QListWidgetItem* it = m_all->item(i);
        const bool hit = t.isEmpty()
                         || it->text().contains(t, Qt::CaseInsensitive)
                         || it->data(kIdRole).toString().contains(t);
        it->setHidden(!hit);
    }
}

void ShikigamiPickerDialog::syncRemoveButton()
{
    m_removeBtn->setEnabled(m_picked->currentRow() >= 0);
}

QString ShikigamiPickerDialog::selectedCsv() const
{
    QStringList ids;
    for (int i = 0; i < m_picked->count(); ++i) {
        ids << m_picked->item(i)->data(kIdRole).toString();
    }
    return ids.join(QLatin1Char(','));
}
