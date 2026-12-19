#ifndef SOUL_PRESET_SWITCHER_H
#define SOUL_PRESET_SWITCHER_H

#include <QString>

namespace utils {

// 切换御魂/队伍预设工具：进入预设界面，依次选择御魂分组与队伍预设并确认切换。
// 坐标为基于 16:9 窗口的百分比 ROI/滑动点，与其他场景脚本保持一致。
class SoulPresetSwitcher
{
public:
    // 执行一次完整的御魂/预设切换流程。
    // schemeName：御魂分组名称（分组列表）
    // lineupName：目标队伍预设名称（队伍预设列表）
    // 返回 true 表示切换成功；false 表示中途识别/点击失败（已记录日志）。
    static bool switchSoulPreset(const QString& schemeName, const QString& lineupName);
};

} // namespace utils

#endif // SOUL_PRESET_SWITCHER_H
