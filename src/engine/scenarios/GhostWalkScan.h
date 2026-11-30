#ifndef GHOSTWALKSCAN_H
#define GHOSTWALKSCAN_H

namespace scenarios {

// 系统方案-百鬼夜行扫描：一轮 execute() =
//   等待实体出现（回合开始） -> 持续收集直到实体清空（回合结束） -> 汇总日志。
// TaskRunner 循环次数 0 时持续监听每一轮。数据来源为注入 DLL 的
// 实体扫描共享内存（OnmyojiDx11EntityShared_{pid}），无需截图识别。
bool executeGhostWalkScan();

// 跨轮次状态重置（当前实现无跨轮静态状态，保持接口一致）
void resetGhostWalkScanStatus();

} // namespace scenarios

#endif // GHOSTWALKSCAN_H
