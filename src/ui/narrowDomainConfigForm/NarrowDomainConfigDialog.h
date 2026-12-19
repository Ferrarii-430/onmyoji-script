//
// 狭间暗域专属配置弹窗：区域 4 选 2 + 首领/副将/精英的阵容名称与档位选择。
//

#ifndef NARROWDOMAINCONFIGDIALOG_H
#define NARROWDOMAINCONFIGDIALOG_H

#include <QDialog>
#include <QVector>

#include "src/engine/scenarios/NarrowDomain.h"

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QSpinBox;
class QWidget;

// 只负责编辑与校验，不落盘：点「确定」后由调用方把 config() 写回方案对象的
// narrowDomainConfig 字段（随 config.json 持久化）。
class NarrowDomainConfigDialog : public QDialog {
    Q_OBJECT

public:
    // schemeName 仅用于窗口标题；config 为进入编辑时的初始内容
    explicit NarrowDomainConfigDialog(const QString &schemeName,
                                      const scenarios::NarrowDomainConfig &config,
                                      QWidget *parent = nullptr);

    // 当前编辑结果：区域按界面顺序收集，阵容名称已去首尾空白
    scenarios::NarrowDomainConfig config() const;

public slots:
    // 区域必须正好选中 2 个，校验不通过时停在弹窗内
    void accept() override;

private:
    struct RoleWidgets {
        QLineEdit *lineupEdit = nullptr;
        QComboBox *tierCombo = nullptr;
        QSpinBox *customSpin = nullptr;
        QLabel *valueLabel = nullptr;
    };

    // 生成单个首领等级的分组框（阵容名称 + 档位选择 + 自定义数值）
    QWidget *createRoleGroup(scenarios::NarrowDomainRole role,
                             const scenarios::NarrowDomainRoleConfig &roleConfig,
                             QWidget *parent);
    // 区域勾选：最多只能选 2 个，超出的勾选自动撤销并给出行内提示
    void onRegionToggled(QCheckBox *box, bool checked);
    void refreshRegionHint();
    // 档位切换后：自定义数值框仅在「自定义」时显示，并刷新当前档位数值
    void refreshTierState(scenarios::NarrowDomainRole role);
    scenarios::NarrowDomainRoleConfig roleConfig(scenarios::NarrowDomainRole role) const;

    QVector<QCheckBox *> m_regionChecks;
    QLabel *m_regionHint = nullptr;
    // 下标对应 NarrowDomainRole 的枚举值：0 首领 / 1 副将 / 2 精英
    RoleWidgets m_roles[3];
};

#endif // NARROWDOMAINCONFIGDIALOG_H
