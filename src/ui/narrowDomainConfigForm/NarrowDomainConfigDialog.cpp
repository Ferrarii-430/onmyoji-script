#include "NarrowDomainConfigDialog.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStringList>
#include <QVBoxLayout>
#include <QWheelEvent>

namespace {

// 自定义档位数值上限：单位万，足够覆盖任何难度档位，同时避免误输入过大
constexpr int kMaxCustomWan = 99999999;

// 自定义数值输入框：滚轮不改数值，避免切到其他控件时误改
class NoWheelSpinBox : public QSpinBox
{
public:
    explicit NoWheelSpinBox(QWidget *parent = nullptr) : QSpinBox(parent) {}

protected:
    void wheelEvent(QWheelEvent *event) override { event->ignore(); }
};

} // namespace

NarrowDomainConfigDialog::NarrowDomainConfigDialog(const QString &schemeName,
                                                   const scenarios::NarrowDomainConfig &config,
                                                   QWidget *parent)
    : QDialog(parent)
{
    setWindowTitle(schemeName.isEmpty()
                       ? QStringLiteral("狭间配置")
                       : QStringLiteral("狭间配置 - %1").arg(schemeName));
    resize(620, 680);
    setMinimumWidth(560);

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(14, 14, 14, 12);
    root->setSpacing(10);

    // 难度提醒：档位表基于难度【极】
    auto *tipLabel = new QLabel(
        QStringLiteral("提醒：%1").arg(scenarios::narrowDomainDifficultyTip()), this);
    tipLabel->setWordWrap(true);
    tipLabel->setStyleSheet(
        "color: #92400e; background-color: #fef3c7; border: 1px solid #f59e0b;"
        "border-radius: 6px; padding: 8px;");
    root->addWidget(tipLabel);

    // 1. 区域 4 选 2
    auto *regionGroup = new QGroupBox(
        QStringLiteral("区域选择（%1选%2）")
            .arg(scenarios::narrowDomainAllRegions().size())
            .arg(scenarios::kNarrowDomainRegionPickCount),
        this);
    auto *regionLayout = new QVBoxLayout(regionGroup);
    regionLayout->setSpacing(8);

    auto *regionRow = new QHBoxLayout;
    regionRow->setSpacing(16);
    int checkedCount = 0;
    for (const QString &region : scenarios::narrowDomainAllRegions()) {
        auto *check = new QCheckBox(region, regionGroup);
        // 最多只回显 2 个已选区域，防御异常配置
        if (config.regions.contains(region)
            && checkedCount < scenarios::kNarrowDomainRegionPickCount) {
            check->setChecked(true);
            ++checkedCount;
        }
        connect(check, &QCheckBox::toggled, this,
                [this, check](bool checked) { onRegionToggled(check, checked); });
        regionRow->addWidget(check);
        m_regionChecks.append(check);
    }
    regionRow->addStretch(1);
    regionLayout->addLayout(regionRow);

    m_regionHint = new QLabel(regionGroup);
    m_regionHint->setWordWrap(true);
    regionLayout->addWidget(m_regionHint);
    root->addWidget(regionGroup);
    refreshRegionHint();

    // 2. 首领 / 副将 / 精英配置
    root->addWidget(createRoleGroup(scenarios::NarrowDomainRole::Leader, config.leader, this));
    root->addWidget(createRoleGroup(scenarios::NarrowDomainRole::ViceLeader, config.viceLeader, this));
    root->addWidget(createRoleGroup(scenarios::NarrowDomainRole::Elite, config.elite, this));
    root->addStretch(1);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    buttons->button(QDialogButtonBox::Ok)->setText(QStringLiteral("确定"));
    buttons->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("取消"));
    root->addWidget(buttons);

    connect(buttons, &QDialogButtonBox::accepted, this, &NarrowDomainConfigDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &NarrowDomainConfigDialog::reject);
}

QWidget *NarrowDomainConfigDialog::createRoleGroup(
    scenarios::NarrowDomainRole role,
    const scenarios::NarrowDomainRoleConfig &roleConfig,
    QWidget *parent)
{
    const QString roleLabel = scenarios::narrowDomainRoleLabel(role);
    auto *group = new QGroupBox(QStringLiteral("%1配置").arg(roleLabel), parent);
    auto *form = new QFormLayout(group);
    form->setContentsMargins(12, 12, 12, 12);
    form->setHorizontalSpacing(12);
    form->setVerticalSpacing(8);
    form->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);

    RoleWidgets &widgets = m_roles[static_cast<int>(role)];

    widgets.lineupEdit = new QLineEdit(group);
    widgets.lineupEdit->setText(roleConfig.lineupName);
    widgets.lineupEdit->setPlaceholderText(QStringLiteral("输入%1阵容名称").arg(roleLabel));
    widgets.lineupEdit->setClearButtonEnabled(true);
    form->addRow(QStringLiteral("阵容名称"), widgets.lineupEdit);

    auto *tierRow = new QWidget(group);
    auto *tierLayout = new QHBoxLayout(tierRow);
    tierLayout->setContentsMargins(0, 0, 0, 0);
    tierLayout->setSpacing(8);

    widgets.tierCombo = new QComboBox(tierRow);
    const QVector<scenarios::NarrowDomainTierPreset> &presets =
        scenarios::narrowDomainTierPresets(role);
    for (const scenarios::NarrowDomainTierPreset &preset : presets) {
        // 显示档位与对应数值，数值单位：万
        widgets.tierCombo->addItem(QStringLiteral("%1档：%2").arg(preset.tier).arg(preset.valueWan),
                                   preset.tier);
    }
    // 自定义档位：data 记 0，与「tier == 0 表示自定义」的存储约定一致
    widgets.tierCombo->addItem(QStringLiteral("自定义（单位：万）"), 0);

    int comboIndex = 0;
    if (roleConfig.tier == 0) {
        comboIndex = widgets.tierCombo->count() - 1;
    } else {
        const int found = widgets.tierCombo->findData(roleConfig.tier);
        if (found >= 0) {
            comboIndex = found;
        }
    }
    widgets.tierCombo->setCurrentIndex(comboIndex);

    widgets.customSpin = new NoWheelSpinBox(tierRow);
    widgets.customSpin->setRange(0, kMaxCustomWan);
    widgets.customSpin->setSuffix(QStringLiteral(" 万"));
    widgets.customSpin->setValue(qBound(0, roleConfig.customWan, kMaxCustomWan));
    widgets.customSpin->setMinimumWidth(120);
    widgets.customSpin->setToolTip(scenarios::narrowDomainDifficultyTip());

    widgets.valueLabel = new QLabel(tierRow);
    widgets.valueLabel->setStyleSheet("color: #6b7280;");
    widgets.valueLabel->setMinimumWidth(120);

    tierLayout->addWidget(widgets.tierCombo, 1);
    tierLayout->addWidget(widgets.customSpin);
    tierLayout->addWidget(widgets.valueLabel);
    form->addRow(QStringLiteral("档位选择"), tierRow);

    connect(widgets.tierCombo, qOverload<int>(&QComboBox::currentIndexChanged), this,
            [this, role](int) { refreshTierState(role); });
    connect(widgets.customSpin, qOverload<int>(&QSpinBox::valueChanged), this,
            [this, role](int) { refreshTierState(role); });

    refreshTierState(role);
    return group;
}

void NarrowDomainConfigDialog::onRegionToggled(QCheckBox *box, bool checked)
{
    if (checked) {
        int checkedCount = 0;
        for (const QCheckBox *check : m_regionChecks) {
            if (check->isChecked()) {
                ++checkedCount;
            }
        }
        if (checkedCount > scenarios::kNarrowDomainRegionPickCount) {
            // 已选满 2 个：撤销这一次勾选，保持「4 选 2」约束
            {
                QSignalBlocker blocker(box);
                box->setChecked(false);
            }
            m_regionHint->setStyleSheet("color: #dc2626; font-size: 9pt;");
            m_regionHint->setText(
                QStringLiteral("最多只能选择 %1 个区域，请先取消一个已选区域。")
                    .arg(scenarios::kNarrowDomainRegionPickCount));
            return;
        }
    }
    refreshRegionHint();
}

void NarrowDomainConfigDialog::refreshRegionHint()
{
    QStringList selected;
    for (const QCheckBox *check : m_regionChecks) {
        if (check->isChecked()) {
            selected << check->text();
        }
    }
    m_regionHint->setStyleSheet("color: #6b7280; font-size: 9pt;");
    if (selected.size() == scenarios::kNarrowDomainRegionPickCount) {
        m_regionHint->setText(QStringLiteral("已选 %1/%2：%3")
                                  .arg(selected.size())
                                  .arg(scenarios::kNarrowDomainRegionPickCount)
                                  .arg(selected.join(QStringLiteral("、"))));
    } else {
        m_regionHint->setText(QStringLiteral("请选择 %1 个区域（已选 %2/%1）")
                                  .arg(scenarios::kNarrowDomainRegionPickCount)
                                  .arg(selected.size()));
    }
}

void NarrowDomainConfigDialog::refreshTierState(scenarios::NarrowDomainRole role)
{
    RoleWidgets &widgets = m_roles[static_cast<int>(role)];
    if (!widgets.tierCombo || !widgets.customSpin) {
        return;
    }

    const bool isCustom = widgets.tierCombo->currentData().toInt() == 0;
    // 自定义数值框只在选中「自定义」时显示，预设档位下不占用视线
    widgets.customSpin->setVisible(isCustom);
    if (isCustom) {
        widgets.customSpin->interpretText();
    }
    if (widgets.valueLabel) {
        const int valueWan = scenarios::narrowDomainResolvedWan(roleConfig(role), role);
        widgets.valueLabel->setText(QStringLiteral("当前数值：%1 万").arg(valueWan));
    }
}

scenarios::NarrowDomainRoleConfig NarrowDomainConfigDialog::roleConfig(
    scenarios::NarrowDomainRole role) const
{
    const RoleWidgets &widgets = m_roles[static_cast<int>(role)];
    scenarios::NarrowDomainRoleConfig result;
    if (!widgets.lineupEdit || !widgets.tierCombo) {
        return result;
    }
    result.lineupName = widgets.lineupEdit->text().trimmed();
    result.tier = widgets.tierCombo->currentData().toInt();
    result.customWan = widgets.customSpin ? widgets.customSpin->value() : 0;
    return result;
}

void NarrowDomainConfigDialog::accept()
{
    int checkedCount = 0;
    for (const QCheckBox *check : m_regionChecks) {
        if (check->isChecked()) {
            ++checkedCount;
        }
    }
    if (checkedCount != scenarios::kNarrowDomainRegionPickCount) {
        QMessageBox::warning(
            this, QStringLiteral("无法保存"),
            QStringLiteral("区域必须正好选择 %1 个，当前已选 %2 个。")
                .arg(scenarios::kNarrowDomainRegionPickCount)
                .arg(checkedCount));
        return;
    }

    // 自定义数值框若正在编辑（未回车），先同步一次，避免取到旧值
    for (RoleWidgets &widgets : m_roles) {
        if (widgets.customSpin) {
            widgets.customSpin->interpretText();
        }
    }
    QDialog::accept();
}

scenarios::NarrowDomainConfig NarrowDomainConfigDialog::config() const
{
    scenarios::NarrowDomainConfig result;
    for (const QCheckBox *check : m_regionChecks) {
        if (check->isChecked()) {
            result.regions << check->text();
        }
    }
    result.leader = roleConfig(scenarios::NarrowDomainRole::Leader);
    result.viceLeader = roleConfig(scenarios::NarrowDomainRole::ViceLeader);
    result.elite = roleConfig(scenarios::NarrowDomainRole::Elite);
    return result;
}
