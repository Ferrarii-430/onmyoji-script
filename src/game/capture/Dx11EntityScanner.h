//
// 百鬼夜行实体扫描共享内存读取器。
// DLL 侧 (dx11_hook/src/main.cpp::EntityScanWorkerThread) 每秒做一次进程内
// 差分，把实时实体表写入 OnmyojiDx11EntityShared_{pid}。本类按绑定 PID
// 映射该共享内存并转成 Qt 友好结构，供系统方案/界面读取。
// sequence 读前/读后校验：不一致视为写入中途的撕裂帧，丢弃重读。
//
#ifndef DX11_ENTITY_SCANNER_H
#define DX11_ENTITY_SCANNER_H

#include <QString>
#include <QVector>
#include <windows.h>

#include <cstdint>

#include "src/game/capture/Dx11CaptureShared.h"

class Dx11EntityScanner
{
public:
    struct Entity {
        uint64_t addr = 0;   // 最近观测的 x float32 地址
        float x = 0;         // 游戏坐标 x
        float y = 0;         // 邻居 y（噪声较多仅供参考）
        float vx = 0;        // 速度（单位/秒，负值=向左）
        uint32_t heroId = 0; // 邻近归属参考值（0=无）
        uint32_t obs = 0;    // 轨迹观测帧数
    };

    struct Snapshot {
        uint32_t sequence = 0;
        uint32_t status = 1;     // DLL 侧状态：0 = 本帧有有效数据，非 0 = 无
        uint32_t scanMs = 0;
        uint32_t trackTotal = 0;
        uint32_t beanNum = 0;      // 豆子数
        uint32_t chooseIndex = 0;  // 押注选择（0 基）
        QVector<uint32_t> options; // 3 选 1 候选
        QVector<Entity> entities;
    };

    static Dx11EntityScanner& instance();

    // 绑定目标 PID（映射对应共享内存）；pid 变化时自动重映射。
    // DLL 未注入/共享内存未创建时返回 false。
    bool ensureOpen(DWORD pid);
    void close();
    bool isOpen() const { return view_ != nullptr; }
    DWORD boundPid() const { return pid_; }

    // 读取新一帧（按 sequence 去重）。空实体帧也会返回——调用方需要它来
    // 判断「回合结束」，早期版本把空帧过滤掉会让结束判定永远不触发。
    bool poll(Snapshot& out);
    // 忽略 sequence 直接读一帧（首轮快照用）
    Snapshot readCurrent();

private:
    Dx11EntityScanner() = default;
    ~Dx11EntityScanner();
    Dx11EntityScanner(const Dx11EntityScanner&) = delete;
    Dx11EntityScanner& operator=(const Dx11EntityScanner&) = delete;

    bool mapForPid(DWORD pid);

    HANDLE mapping_ = nullptr;
    const Dx11EntityShared* view_ = nullptr;
    DWORD pid_ = 0;
    uint32_t lastSequence_ = 0;
};

#endif // DX11_ENTITY_SCANNER_H
