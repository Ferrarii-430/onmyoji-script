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

// 道具类型的显示名（key 直接用游戏侧 buffName 的值）
QString itemDisplayName(const QString& key)
{
    static const QHash<QString, QString> m = {
        { QStringLiteral("bingdong"), QStringLiteral("冻结") },
        { QStringLiteral("jiansu"),   QStringLiteral("减速") },
        { QStringLiteral("jiasu"),    QStringLiteral("加速撒豆") },
        { QStringLiteral("up"),       QStringLiteral("概率up") },
        { QStringLiteral("haoyouup"), QStringLiteral("好友概率up") },
        { QStringLiteral("douzi"),    QStringLiteral("获取豆子") },
    };
    return m.value(key);
}

QString displayText(const QString& id, const QString& name)
{
    const QString in = itemDisplayName(id);
    if (!in.isEmpty()) {
        return QStringLiteral("【道具】%1").arg(in);
    }
    return name.isEmpty() ? id : QStringLiteral("%1  (%2)").arg(name, id);
}
} // namespace

ShikigamiPickerDialog::ShikigamiPickerDialog(const QString& csv, QWidget* parent, bool itemsOnly)
    : QDialog(parent)
{
    m_itemsOnly = itemsOnly;
    setWindowTitle(itemsOnly ? QStringLiteral("配置道具优先级")
                             : QStringLiteral("配置优先级队列"));
    resize(760, 540);

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(12, 12, 12, 12);
    root->setSpacing(8);

    auto* hint = new QLabel(
        QStringLiteral("双击左侧项（或选中后点「加入」）移入右侧队列；右侧从上到下就是优先级，可拖拽调整。"), this);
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
    m_all->setSelectionMode(QAbstractItemView::SingleSelection);
    m_all->setSelectionBehavior(QAbstractItemView::SelectRows);
    left->addWidget(m_all, 1);
    loadShikigami(itemsOnly); // 必须在 m_all 建好之后，否则 QListWidgetItem 拿到空父控件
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
        // 复选框已经去掉，改成按「当前选中项」加入
        QListWidgetItem* it = m_all->currentItem();
        if (it && !it->isHidden()) {
            ensureSelected(it->data(kIdRole).toString());
        }
    });
    connect(m_removeBtn, &QPushButton::clicked, this, [this]() {
        QListWidgetItem* it = m_picked->takeItem(m_picked->currentRow());
        if (!it) return;
        const QString id = it->data(kIdRole).toString();
        const QString text = it->text();
        delete it;
        if (!id.isEmpty()) {          // 放回左侧待选池
            auto* back = new QListWidgetItem(text);
            back->setData(kIdRole, id);
            m_all->addItem(back);
            m_all->sortItems();
        }
        syncRemoveButton();
    });
    connect(m_picked, &QListWidget::currentRowChanged, this,
            [this](int) { syncRemoveButton(); });
    connect(okBtn, &QPushButton::clicked, this, &QDialog::accept);
    connect(cancelBtn, &QPushButton::clicked, this, &QDialog::reject);

    // 双击左侧直接加入右侧
    connect(m_all, &QListWidget::itemDoubleClicked, this,
            [this](QListWidgetItem* it) {
                if (it) ensureSelected(it->data(kIdRole).toString());
            });

    syncRemoveButton();
}

void ShikigamiPickerDialog::loadShikigami(bool itemsOnly)
{
    if (itemsOnly) {
        // 道具优先级只需要那六个道具，不加载式神
        const QStringList keys = { QStringLiteral("bingdong"), QStringLiteral("jiansu"),
                                   QStringLiteral("jiasu"), QStringLiteral("up"),
                                   QStringLiteral("haoyouup"), QStringLiteral("douzi") };
        for (const QString& id : keys) {
            auto* item = new QListWidgetItem(displayText(id, QString()));
            item->setData(kIdRole, id);
            m_all->addItem(item);
        }
        return;
    }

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
    }
    m_all->sortItems();

    // 道具放在候选列表最顶部：优先级列表里它们也能参与排序，
    // 语义是「场上有这类型道具就先砸它」。
    const QStringList itemKeys = { QStringLiteral("bingdong"), QStringLiteral("jiansu"),
                                   QStringLiteral("jiasu"), QStringLiteral("up"),
                                   QStringLiteral("haoyouup"), QStringLiteral("douzi") };
    for (int i = itemKeys.size() - 1; i >= 0; --i) {
        const QString id = itemKeys[i];
        const QString nm = itemDisplayName(id);
        m_nameById.insert(id, nm);
        auto* item = new QListWidgetItem(displayText(id, nm));
        item->setData(kIdRole, id);
        m_all->insertItem(0, item);
    }
}

void ShikigamiPickerDialog::ensureSelected(const QString& id)
{
    if (id.isEmpty()) return;
    for (int i = 0; i < m_picked->count(); ++i) {
        if (m_picked->item(i)->data(kIdRole).toString() == id) return;
    }
    // 从左侧摘掉（左边只放还没选的），移进右侧队列
    QString text = displayText(id, m_nameById.value(id));
    for (int i = 0; i < m_all->count(); ++i) {
        if (m_all->item(i)->data(kIdRole).toString() == id) {
            text = m_all->item(i)->text();
            delete m_all->takeItem(i);
            break;
        }
    }
    auto* item = new QListWidgetItem(text, m_picked);
    item->setData(kIdRole, id);
    item->setFlags(item->flags() | Qt::ItemIsDragEnabled);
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
