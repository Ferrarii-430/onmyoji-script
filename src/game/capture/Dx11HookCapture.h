#ifndef DX11HOOKCAPTURE_H
#define DX11HOOKCAPTURE_H

#include <windows.h>
#include <QString>
#include <opencv2/core/mat.hpp>

namespace capture {

// 通过注入的 DX11 hook DLL 截图（优先读取共享内存，落盘 PNG 作为回退）
bool captureByDllInjection(const QString& targetPid, cv::Mat& winImg);

// 读取 DLL 共享内存头部的当前画面尺寸（游戏后备缓冲区尺寸），不触发截图、不拷贝像素。
// 成功返回 true；DLL 未注入/共享内存尚未就绪/头部非法时返回 false。
bool getDx11CaptureSize(const QString& targetPid, cv::Size& size);

// 通过注入的 DX11 hook DLL 在指定坐标执行后台点击（截图坐标系）。
// 优先走跨进程事件快速路径，失败回退到注入器 -click。
bool clickByDllInjection(const QString& targetPid, int x, int y);

// 通过注入的 DX11 hook DLL 执行一次后台滑动（起止点均为截图坐标系）。
// trajectory 取值见 Dx11CaptureShared.h 的 DX11_SWIPE_TRAJECTORY_* 常量
// （与 MouseSimulator::TrajectoryType 一致）；durationMs 为按下到抬起总时长。
// 优先走跨进程事件快速路径，失败回退到注入器 -swipe。
bool swipeByDllInjection(const QString& targetPid, int x1, int y1, int x2, int y2,
                         int trajectory, int durationMs);

// 修改注入 DLL 的日志输出路径
bool dllSetLogPath(const QString& targetPid);

// 检查 hook DLL 是否已注入指定游戏进程（通过 DLL 创建的命名事件判断，
// 无需启动注入器进程）。用于退出时决定是否需要执行卸载。
// 命名事件带 PID 后缀，因此多开时能准确判断某一个实例的注入状态。
bool isDllInjected(DWORD pid);

// 停止/卸载注入的 DX11 hook
bool dllStopHook(const QString& targetPid);

} // namespace capture

#endif // DX11HOOKCAPTURE_H
