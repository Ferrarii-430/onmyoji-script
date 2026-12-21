#ifndef UITEXTREADER_H
#define UITEXTREADER_H

#include <QPair>
#include <QString>
#include <QVector>

#include <cstdint>

#include "src/platform/NtdllMemory.h"

// 读取游戏界面上的 UI 文本（内存方式，绕过 OCR）。
//
// 背景：荣誉值这类数值区域极小（窗口高度的 3%，窗口缩到 745x420 时字高只有十几像素），
// OCR 很容易把旁边同样格式的「a/b」数值一起框进来，识别结果不稳定。
// NeoX 的文本绘制项在堆上按固定布局排列，直接读内存既准又快。
//
// 布局（实测 onmyoji.exe 桌面版）：
//   +0x00  char[16]  字体路径 "font/uifont.ttf\0"
//   +0x10  int64     字号（6..64）
//   +0x18  int64     字号（6..64）
//   +0x20  float     行高（1..200）
//   +0x28  void*     附带对象
//   +0x30  wchar_t*  UTF-16LE 文本，NUL 结尾
//
// 数值变化时游戏通常重建字符串对象，因此每轮都要重读 +0x30 的指针，不能缓存字符串内容；
// 记录本身的地址在面板存续期内稳定，可以缓存偏移，只在记录大量失效时重扫。
//
// 底层读取走 platform::NtdllMemory（NtOpenProcess / NtReadVirtualMemory /
// NtQueryVirtualMemory，运行时从 ntdll 动态解析），不经过常被 hook 的
// OpenProcess / ReadProcessMemory / VirtualQueryEx。
class UiTextReader
{
public:
    struct Item {
        uint64_t recordAddr = 0; // 绘制项地址
        uint64_t regionBase = 0; // 所属内存区域基址（同一 UI 面板的文本记录通常在同一区域）
        uint64_t textAddr = 0;   // 文本指针（每次读取都可能变化）
        QString font;            // 字体路径
        QString text;            // 当前显示的文字
    };

    static UiTextReader& instance();

    UiTextReader(const UiTextReader&) = delete;
    UiTextReader& operator=(const UiTextReader&) = delete;

    // 绑定目标进程；pid 变化时重新打开句柄并清空记录缓存。
    // 句柄只申请读权限，未以管理员启动会失败。
    bool bind(DWORD pid);
    void close();
    bool isOpen() const { return memory_.isOpen(); }
    DWORD boundPid() const { return memory_.pid(); }

    // 读取当前所有可解析的 UI 文本。必要时做一次全量扫描（约数秒），
    // 之后走缓存，单次读取在毫秒级。
    bool readAll(QVector<Item>& out);

    // 强制重扫一次（面板切换 / 场景重载后记录地址会变，调用方找不到目标时用）
    bool refresh();

    // 读取形如 "2790/4000" 的数值。
    // expectedMax > 0 时只取分母等于它的一条（用于在多个同类数值中定位目标，
    // 例如斗技面板上同时有 a/2200、a/1600、a/5000、a/4000）。
    // raw 非空时回填原始文本。
    bool readFraction(int expectedMax, int* current, int* maxValue,
                      QString* raw = nullptr);

    // 一次性读取（任务里用的就是这个）：不轮询、不持有监听状态。
    // 命中缓存毫秒级返回；没取到就强制重扫一次再读，仍没取到即失败。
    // 首次调用若需全量扫描约 6s，之后同一进程内都是缓存命中。
    bool readFractionOnce(int expectedMax, int* current, int* maxValue,
                          QString* raw = nullptr);

private:
    UiTextReader() = default;
    ~UiTextReader() = default;

    bool ensureScanned();
    bool scanRecords();
    bool readItem(uint64_t recordAddr, Item& out);

    platform::NtdllMemory memory_;

    // 已发现的绘制项：首字段为区域基址，次字段为区域内偏移
    QVector<QPair<uint64_t, uint32_t>> records_;
    qint64 lastScanMs_ = 0;
};

#endif // UITEXTREADER_H
