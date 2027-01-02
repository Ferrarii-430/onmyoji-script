#ifndef NARROW_DOMAIN_H
#define NARROW_DOMAIN_H

#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QVector>

namespace scenarios {

// 狭间暗域三个首领等级
enum class NarrowDomainRole {
    Leader = 0,     // 首领
    ViceLeader = 1, // 副将
    Elite = 2       // 精英
};

// 代码内置的档位预设：tier 从 1 开始编号，valueWan 为档位数值（单位：万）
struct NarrowDomainTierPreset {
    int tier;
    int valueWan;
};

// 单个首领等级的用户配置
struct NarrowDomainRoleConfig {
    QString lineupName; // 阵容名称
    int tier = 1;       // 选中的预设档位序号；0 表示自定义档位
    int customWan = 0;  // 自定义档位数值（单位：万），仅 tier == 0 时生效
};

// 狭间暗域整份运行配置：区域固定 4 选 2，首领/副将/精英各一套阵容与档位。
// 用户在「狭间配置」弹窗里编辑，随方案对象的 narrowDomainConfig 持久化到 config.json。
struct NarrowDomainConfig {
    QStringList regions;
    NarrowDomainRoleConfig leader;
    NarrowDomainRoleConfig viceLeader;
    NarrowDomainRoleConfig elite;
};

// 区域选择数量：4 选 2
inline constexpr int kNarrowDomainRegionPickCount = 2;

// ------------------------------
// 代码内置配置数据（档位表基于难度【极】）
// ------------------------------
// 难度提醒：其余等级难度请使用自定义自行配置
const QString &narrowDomainDifficultyTip();

// 全部可选区域（4 个）
const QStringList &narrowDomainAllRegions();

// 指定首领等级的档位预设表
const QVector<NarrowDomainTierPreset> &narrowDomainTierPresets(NarrowDomainRole role);

// 角色在 JSON / 界面上的键名与中文名
QString narrowDomainRoleKey(NarrowDomainRole role);
QString narrowDomainRoleLabel(NarrowDomainRole role);

// 按角色取配置的读写入口
NarrowDomainRoleConfig &narrowDomainRoleConfig(NarrowDomainConfig &config, NarrowDomainRole role);
const NarrowDomainRoleConfig &narrowDomainRoleConfig(const NarrowDomainConfig &config,
                                                     NarrowDomainRole role);

// 档位选择 -> 最终数值（单位：万）：预设档位查表，自定义取 customWan
int narrowDomainResolvedWan(const NarrowDomainRoleConfig &roleConfig, NarrowDomainRole role);
// 档位可读文本，如「2档(580万)」「自定义(123万)」
QString narrowDomainTierText(const NarrowDomainRoleConfig &roleConfig, NarrowDomainRole role);

// 代码内置默认配置：区域默认选前 2 个，档位默认 1 档，阵容名称为空
NarrowDomainConfig defaultNarrowDomainConfig();

// JSON 与结构体互转：缺失/非法字段统一回落到默认值
NarrowDomainConfig narrowDomainConfigFromJson(const QJsonObject &json);
QJsonObject narrowDomainConfigToJson(const NarrowDomainConfig &config);

// 读取指定方案的狭间配置（configId 传空时取当前线程 currentItem.id）
NarrowDomainConfig loadNarrowDomainConfig(const QString &configId = QString());

// 挑战狭间暗域指定区域的单个目标：战报 -> 区域 -> 目标 -> 前往 -> 挑战 ->
// 等待成绩达到档位阈值后退出战斗 -> 结算胜利。
// regionIndex：区域索引 0~3（神龙/孔雀玉/白藏主/黑豹）
// role：目标等级（首领/副将/精英）
// targetIndex：目标在所属等级 ROI 列表中的索引（首领 0；副将 0~1；精英 0~2）
// battleCount：该等级本轮的总战斗次数（2 区域分别对应 2/4/6 等），
//              用于把配置的总档位数值分摊到单场战斗后与当前成绩比较
// 返回 true 表示成功完成该目标并结算；false 表示中途失败或目标已被击破。
bool challengeNarrowDomainTarget(int regionIndex, NarrowDomainRole role, int targetIndex,
                                 int battleCount);

// 系统方案-狭间暗域：执行一轮狭间暗域活动流程。
// 返回 true 表示本轮正常完成（继续下一轮循环），false 表示中途失败/任务达成（终止任务循环）。
// 由 TaskRunner 的循环驱动重复执行，循环次数设为 0 时即无限挂机。
bool executeNarrowDomain();

} // namespace scenarios

#endif // NARROW_DOMAIN_H
