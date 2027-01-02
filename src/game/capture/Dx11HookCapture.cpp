#include "src/game/capture/Dx11HookCapture.h"

#include <windows.h>
#include <algorithm>
#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QThread>
#include <QTimer>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include "src/core/AppPaths.h"
#include "src/core/Logger.h"
#include "src/core/SettingManager.h"
#include "src/game/GameContext.h"
#include "src/game/capture/Dx11CaptureShared.h"
#include "src/vision/ImageIo.h"

namespace capture {

namespace {

// 最大重试次数（快速路径信号截图）
constexpr int kFastPathMaxRetries = 3;
// 快速路径等待新帧的超时（毫秒）——需覆盖低帧率场景（如加载画面 ~10FPS）
constexpr int kFastPathFrameWaitMs = 500;
// 快速路径单次等待轮询间隔
constexpr int kFastPathPollIntervalMs = 2;

bool waitForProcessResponsive(QProcess& process, int timeoutMs)
{
    QElapsedTimer timer;
    timer.start();

    while (process.state() != QProcess::NotRunning) {
        const int remaining = timeoutMs - static_cast<int>(timer.elapsed());
        if (remaining <= 0) {
            return false;
        }

        process.waitForFinished(std::min(50, remaining));
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    }
    return true;
}

// ------------------------------
// 截图共享内存常驻缓存（按 PID 隔离）
// 原实现每次读取（含 2ms 轮询读序号）都做 OpenFileMapping → MapView →
// Unmap → Close 全套系统调用，等一帧最多 250 轮、读一帧 2 次映射。
// 命名 section 由内核引用计数管理：本进程持有 handle 期间对象不会销毁；
// 游戏重启、DLL 重新注入后，同名 CreateFileMapping 打开的仍是同一对象并
// 重置 header（sequence 从 0 重新自增），读端 != prevSeq 判定依旧成立，
// 因此打开成功一次后常驻复用即可，无需失效重建。
//
// 多开场景下缓存必须与 PID 绑定：切换目标实例时若不重建映射，
// 会一直读到上一个游戏进程的画面（表现为绑定 B 却截到 A）。
//
// 并发场景下缓存还必须与线程绑定：每个会话的任务跑在自己的 worker 线程，
// 线程 A 操作 PID 100、线程 B 操作 PID 200，若共用一份缓存会互相把对方的
// 映射踢掉（每帧重建映射，性能塌陷且可能读到半帧）。
// 用 thread_local 后每个执行线程只服务自己绑定的实例。
// ------------------------------
struct CaptureChannel {
    DWORD pid = 0;
    HANDLE mapping = nullptr;
    void* view = nullptr;
    HANDLE readyEvent = nullptr;  // “新帧就绪”事件，nullptr 表示旧版 DLL 未创建
};

thread_local CaptureChannel g_channel;

// 释放当前线程持有的共享内存句柄
void releaseChannel()
{
    if (g_channel.view) {
        UnmapViewOfFile(g_channel.view);
    }
    if (g_channel.mapping) {
        CloseHandle(g_channel.mapping);
    }
    if (g_channel.readyEvent) {
        CloseHandle(g_channel.readyEvent);
    }
    g_channel = CaptureChannel{};
}

// 线程退出时释放句柄。否则会话关闭后线程结束，映射要等进程退出才回收，
// 反复开关标签页会累积内核句柄。
struct ChannelGuard {
    ~ChannelGuard() { releaseChannel(); }
};
thread_local ChannelGuard g_channelGuard;

// 目标 PID 变化时释放旧句柄，保证后续读取的是当前实例的数据
void resetChannelIfPidChanged(DWORD pid)
{
    if (g_channel.pid == pid) {
        return;
    }

    releaseChannel();
    g_channel.pid = pid;
}

// 确保共享内存视图已打开：首次调用执行打开，成功后常驻复用；
// 共享内存尚不存在（DLL 未截到第一帧）等失败场景下每次重试，不缓存失败。
bool ensureSharedCaptureView(DWORD pid)
{
    resetChannelIfPidChanged(pid);

    if (g_channel.view) {
        return true;
    }

    HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE,
                                      game::captureSharedName(pid).c_str());
    if (!mapping) {
        return false;
    }

    // 全量映射（大小 0 = 整个 section）：header 与像素数据在同一 view 内，
    // 读序号/读整帧都无需再二次映射
    void* view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
    if (!view) {
        CloseHandle(mapping);
        return false;
    }

    g_channel.mapping = mapping;
    g_channel.view = view;
    return true;
}

// 读取共享内存中当前帧的序号（共享内存不可用时返回 0）
uint32_t readDx11SharedSequence(DWORD pid)
{
    if (!ensureSharedCaptureView(pid)) {
        return 0;
    }

    // 头部也要先确认映射区至少有一个 header 那么大：section 由 DLL 创建，
    // 版本不一致时可能比本端结构体小，直接解引用会读越界
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(g_channel.view, &mbi, sizeof(mbi)) == 0
        || mbi.RegionSize < sizeof(Dx11CaptureShared)) {
        return 0;
    }

    const Dx11CaptureShared* hdr = static_cast<const Dx11CaptureShared*>(g_channel.view);
    if (hdr->magic == DX11_SHARED_MAGIC && hdr->version == DX11_SHARED_VERSION) {
        return hdr->sequence;
    }
    return 0;
}

// 单帧最大边长：超过即认为头部被写坏（正常游戏窗口不会到 16K）
constexpr uint32_t kMaxCaptureDimension = 16384;

// 头部自洽性校验，capacity 为映射区实际可读字节数。
// dataSize 必须等于 width*height*4（64 位运算，避免 uint32 溢出绕过校验），
// 且 header + 像素总长不能超过映射区容量 —— 旧实现只比算式，DLL 若写入
// 一个大于实际 section 的 width/height，读取端会跨映射区读，直接 AV。
bool validateSharedHeader(const Dx11CaptureShared* hdr, size_t capacity)
{
    if (!(hdr->magic == DX11_SHARED_MAGIC && hdr->version == DX11_SHARED_VERSION)) {
        qWarning() << "截图共享内存头部无效 (magic/version 不匹配)";
        return false;
    }
    if (hdr->status != 0 || hdr->channels != 4) {
        qWarning() << "截图共享内存头部无效 (status/channels 不匹配)";
        return false;
    }
    const uint64_t width = hdr->width;
    const uint64_t height = hdr->height;
    if (width == 0 || height == 0
        || width > kMaxCaptureDimension || height > kMaxCaptureDimension) {
        qWarning() << "截图共享内存尺寸非法:" << width << "x" << height;
        return false;
    }
    const uint64_t expected = width * height * 4;
    if (expected != static_cast<uint64_t>(hdr->dataSize)) {
        qWarning() << "截图共享内存 dataSize 与尺寸不符: dataSize=" << hdr->dataSize
                   << " 期望=" << expected;
        return false;
    }
    const uint64_t required = sizeof(Dx11CaptureShared) + expected;
    if (required > static_cast<uint64_t>(capacity)) {
        qWarning() << "截图共享内存容量不足: 需要" << required << "字节，实际映射"
                   << static_cast<qulonglong>(capacity) << "字节";
        return false;
    }
    return true;
}

// 把共享内存里的一帧转成 BGR 的 cv::Mat。
// DLL 把后备缓冲区的原始字节直接写入共享内存，不做通道交换；
// onmyoji 的后备缓冲区格式为 DXGI_FORMAT_R8G8B8A8_UNORM（日志中“格式=28”），
// 内存字节序为 R,G,B,A —— 必须按 RGBA 解析，否则红蓝颠倒。
bool convertSharedFrame(const Dx11CaptureShared* hdr, const void* view, cv::Mat& outImg)
{
    const uchar* pixels = static_cast<const uchar*>(view) + sizeof(Dx11CaptureShared);
    const cv::Mat rgba(static_cast<int>(hdr->height), static_cast<int>(hdr->width),
                       CV_8UC4, const_cast<uchar*>(pixels));
    // cvtColor 会分配新内存，outImg 不再引用共享内存
    cv::cvtColor(rgba, outImg, cv::COLOR_RGBA2BGR);
    return !outImg.empty();
}

// 读取一帧。requireNew 为 true 时，序号与 prevSeq 相同即判为旧帧返回 false
// （截图重试失败时不能把上一帧当成新截图交出去）。
// 读取前后各取一次序号：期间序号变化说明 DLL 正在写下一帧，本帧可能撕裂，
// 重读一次；连续撕裂则丢弃。
bool readSharedFrame(DWORD pid, uint32_t prevSeq, bool requireNew, cv::Mat& outImg)
{
    if (!ensureSharedCaptureView(pid)) {
        const DWORD err = GetLastError();
        qWarning() << "无法打开截图共享内存 (PID:" << pid << "错误码:" << err << ")";
        if (err == ERROR_FILE_NOT_FOUND) {
            // 共享内存由 DLL 在渲染线程成功截到第一帧时才创建；出现此错误说明
            // DLL 从未写入过共享内存，通常是注入或截图本身失败，而非读取端问题。
            qWarning() << "  提示: 共享内存尚未创建，说明 DLL 未成功截帧。"
                          "常见原因: 脚本未以管理员身份运行导致注入失败、"
                          "游戏进程/位数不匹配、游戏窗口被最小化或未在渲染、"
                          "或注入的 DLL 与脚本的命名规则不一致。"
                          "请查看上方注入器输出与 dx11_log.txt 确认。";
        } else if (err == ERROR_ACCESS_DENIED) {
            qWarning() << "  提示: 无权访问共享内存，请确认脚本与游戏进程的权限/完整性级别一致。";
        }
        return false;
    }

    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(g_channel.view, &mbi, sizeof(mbi)) == 0
        || mbi.RegionSize < sizeof(Dx11CaptureShared)) {
        qWarning() << "截图共享内存映射区小于协议头，疑似 DLL 版本不匹配";
        return false;
    }
    const size_t capacity = static_cast<size_t>(mbi.RegionSize);

    const Dx11CaptureShared* hdr = static_cast<const Dx11CaptureShared*>(g_channel.view);
    for (int attempt = 0; attempt < 3; ++attempt) {
        const uint32_t seqBefore = hdr->sequence;
        if (requireNew && seqBefore == prevSeq) {
            return false;
        }
        if (!validateSharedHeader(hdr, capacity)) {
            return false;
        }
        if (!convertSharedFrame(hdr, g_channel.view, outImg)) {
            return false;
        }
        if (hdr->sequence == seqBefore) {
            return true;
        }
        // 读取期间 DLL 又写入了一帧：重读，避免返回半帧
    }
    qWarning() << "共享内存画面在读取期间持续变化（撕裂），本帧丢弃";
    return false;
}

// 只在共享内存序号前进时才读取（否则视为没有新帧）。
// 所有截图路径都走这一版：宁可报失败，也不能把上一帧当成本次截图。
bool readDx11SharedCaptureIfNew(DWORD pid, uint32_t prevSeq, cv::Mat& outImg)
{
    return readSharedFrame(pid, prevSeq, true, outImg);
}

// 检查 remote_capture_call.exe 与 hook DLL 是否就绪
bool checkHookToolsExist()
{
    const QString remoteCaptureExe = AppPaths::instance().remoteCaptureExePath();
    const QString dllPath = AppPaths::instance().dx11HookDllPath();

    if (!QFile::exists(remoteCaptureExe)) {
        qWarning() << "remote_capture_call.exe 不存在:" << remoteCaptureExe;
        return false;
    }

    if (!QFile::exists(dllPath)) {
        qWarning() << "DLL 文件不存在:" << dllPath;
        return false;
    }
    return true;
}

// 检查 DLL 的跨进程截图事件是否存在（即 DLL 是否已注入且支持快速路径）
bool isDllEventAvailable(DWORD pid)
{
    HANDLE hEvent = OpenEventW(EVENT_MODIFY_STATE, FALSE,
                               game::captureRequestEventName(pid).c_str());
    if (!hEvent) {
        return false;
    }
    CloseHandle(hEvent);
    return true;
}

// 打开 DLL 的跨进程“新帧就绪”事件（同一 PID 下打开成功后常驻复用）。
// 新版 DLL 在写完共享内存后 SetEvent 该事件，script 端等待即可拿到新帧；
// 返回 null 表示当前 DLL 为旧版本（尚未创建该事件），调用方需回退轮询序号。
// 打开失败不做负缓存：DLL 后续注入/升级后能自动切换到事件驱动模式。
HANDLE ensureFrameReadyEvent(DWORD pid)
{
    resetChannelIfPidChanged(pid);

    if (g_channel.readyEvent) {
        return g_channel.readyEvent;
    }

    // SYNCHRONIZE 权限：本进程只等待该事件，不 SetEvent
    HANDLE h = OpenEventW(SYNCHRONIZE, FALSE, game::captureReadyEventName(pid).c_str());
    if (h) {
        qInfo() << "已打开 DLL 新帧就绪事件，等待模式为事件驱动 PID:" << pid;
        g_channel.readyEvent = h;
    }
    return h;
}

// 快速路径：通过跨进程事件直接触发 DLL 截图，无需启动注入器进程。
// 返回 true 表示确认拿到新帧；false 表示未在超时内收到新帧。
// 调用前应先通过 isDllEventAvailable() 确认事件存在。
bool captureViaEvent(DWORD pid, cv::Mat& winImg)
{
    HANDLE hEvent = OpenEventW(EVENT_MODIFY_STATE, FALSE,
                               game::captureRequestEventName(pid).c_str());
    if (!hEvent) {
        return false;
    }

    const uint32_t prevSeq = readDx11SharedSequence(pid);

    SetEvent(hEvent);
    CloseHandle(hEvent);

    bool gotNewFrame = false;

    // 主路径：DLL 是新版时等待“新帧就绪”事件（单次阻塞系统调用，无轮询）。
    // auto-reset 事件可能残留上一次超时未消费的旧信号，拿到信号后仍按
    // sequence != prevSeq 二次确认，旧信号则继续等剩余时间，不会误判。
    if (HANDLE readyEvent = ensureFrameReadyEvent(pid)) {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < kFastPathFrameWaitMs) {
            const int remaining = kFastPathFrameWaitMs - static_cast<int>(timer.elapsed());
            if (WaitForSingleObject(readyEvent, remaining) != WAIT_OBJECT_0) {
                break; // 超时或异常，按未拿到新帧处理
            }
            if (readDx11SharedSequence(pid) != prevSeq) {
                gotNewFrame = true;
                break;
            }
            // 消费到旧信号，继续等待
        }
    } else {
        // 回退路径：旧版 DLL 没有就绪事件，轮询共享内存序号
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < kFastPathFrameWaitMs) {
            if (readDx11SharedSequence(pid) != prevSeq) {
                gotNewFrame = true;
                break;
            }
            QThread::msleep(kFastPathPollIntervalMs);
        }
    }

    if (!gotNewFrame) {
        return false;
    }

    // 再按序号二次确认：等待期间可能又有新帧，只要不是 prevSeq 就是新画面
    return readDx11SharedCaptureIfNew(pid, prevSeq, winImg);
}

// 检查 DLL 的跨进程点击事件是否存在（即 DLL 是否已注入且支持点击快速路径）
bool isClickEventAvailable(DWORD pid)
{
    HANDLE hEvent = OpenEventW(EVENT_MODIFY_STATE, FALSE,
                               game::clickRequestEventName(pid).c_str());
    if (!hEvent) return false;
    CloseHandle(hEvent);
    return true;
}

// 快速路径通用实现：把一条点击/滑动命令写入共享内存并 SetEvent，
// 轮询 doneSeq 确认 DLL 已投递完成。滑动时 DLL 在整个手势投递完成后才置位
// doneSeq，确认超时按 durationMs 放宽。返回 true 表示 DLL 工作线程已确认完成。
bool submitClickCommand(DWORD pid, int x1, int y1, int x2, int y2,
                        uint32_t trajectory, uint32_t durationMs)
{
    HANDLE mapping = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE,
                                      FALSE, game::clickSharedName(pid).c_str());
    if (!mapping) return false;

    void* view = MapViewOfFile(mapping, FILE_MAP_READ | FILE_MAP_WRITE,
                               0, 0, sizeof(Dx11ClickCommand));
    if (!view) {
        CloseHandle(mapping);
        return false;
    }

    Dx11ClickCommand* cmd = static_cast<Dx11ClickCommand*>(view);
    const uint32_t mySeq = cmd->sequence + 1;
    cmd->magic = DX11_CLICK_MAGIC;
    cmd->version = DX11_CLICK_VERSION;
    cmd->x = x1;
    cmd->y = y1;
    cmd->x2 = x2;
    cmd->y2 = y2;
    cmd->trajectory = trajectory;
    cmd->durationMs = durationMs;
    cmd->sequence = mySeq;
    cmd->doneSeq = 0;

    HANDLE hEvent = OpenEventW(EVENT_MODIFY_STATE, FALSE,
                               game::clickRequestEventName(pid).c_str());
    if (!hEvent) {
        UnmapViewOfFile(view);
        CloseHandle(mapping);
        return false;
    }
    SetEvent(hEvent);
    CloseHandle(hEvent);

    // 轮询确认 DLL 工作线程已投递完成：单击含 ~60ms 延时给 1s；
    // 滑动需等整个手势（durationMs）投递完，再加 3s 余量
    const bool isSwipe = (x2 != x1 || y2 != y1) && durationMs > 0;
    const int waitMs = isSwipe ? static_cast<int>(durationMs) + 3000 : 1000;
    bool done = false;
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < waitMs) {
        if (cmd->doneSeq == mySeq) { done = true; break; }
        QThread::msleep(2);
    }

    UnmapViewOfFile(view);
    CloseHandle(mapping);
    return done;
}

// 快速路径：单击命令
bool clickViaEvent(DWORD pid, int x, int y)
{
    return submitClickCommand(pid, x, y, x, y, 0, 0);
}

// 注入器运行后检测 DLL 注入状态：从未注入变为已注入时记录一条成功日志。
// DLL 已注入时再走注入器路径（如快速路径失败回退）不会重复记录。
void logDllInjectionStateChange(bool wasInjectedBefore, const QString& targetPid, DWORD pid)
{
    if (!wasInjectedBefore && isDllInjected(pid)) {
        Logger::log(QString("DX11 hook DLL 注入成功 (PID: %1)").arg(targetPid));
    }
}

} // namespace

// 只读取共享内存头部的当前画面尺寸（游戏后备缓冲区尺寸），不触发截图也不拷贝像素。
// 高 DPI 缩放下物理客户区可能是该尺寸的整数倍，点击坐标必须按后备缓冲区坐标系换算。
bool getDx11CaptureSize(const QString& targetPid, cv::Size& size)
{
    if (targetPid.isEmpty()) {
        return false;
    }
    const DWORD pid = static_cast<DWORD>(targetPid.toULong());
    if (!ensureSharedCaptureView(pid)) {
        return false;
    }

    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(g_channel.view, &mbi, sizeof(mbi)) == 0
        || mbi.RegionSize < sizeof(Dx11CaptureShared)) {
        return false;
    }

    const Dx11CaptureShared* hdr = static_cast<const Dx11CaptureShared*>(g_channel.view);
    if (hdr->magic != DX11_SHARED_MAGIC || hdr->version != DX11_SHARED_VERSION
        || hdr->status != 0 || hdr->channels != 4) {
        return false;
    }
    const uint64_t width = hdr->width;
    const uint64_t height = hdr->height;
    if (width == 0 || height == 0
        || width > kMaxCaptureDimension || height > kMaxCaptureDimension
        || width * height * 4 != static_cast<uint64_t>(hdr->dataSize)) {
        return false;
    }

    size = cv::Size(static_cast<int>(width), static_cast<int>(height));
    return true;
}

bool captureByDllInjection(const QString& targetPid, cv::Mat& winImg)
{
    // 目标 PID 决定共享内存与事件的名称，后续所有命名对象都依赖它
    if (targetPid.isEmpty()) {
        qWarning() << "无法获取目标进程ID";
        return false;
    }
    const DWORD pid = static_cast<DWORD>(targetPid.toULong());

    // =========================================================================
    // 快速路径：通过跨进程事件直接触发已注入的 DLL 截图，无需启动进程。
    // 此路径延迟极低（通常 <50ms），且不会产生超时问题。
    // =========================================================================
    if (isDllEventAvailable(pid)) {
        for (int attempt = 0; attempt < kFastPathMaxRetries; ++attempt) {
            if (captureViaEvent(pid, winImg) && !winImg.empty()) {
                qDebug() << QString("截图成功(快速路径, 尝试次数：%1)，图像尺寸: %2 x %3  通道数: %4")
                                .arg(attempt + 1).arg(winImg.cols).arg(winImg.rows).arg(winImg.channels());
                return true;
            }
            // 未拿到新帧（游戏可能帧率低），等待后重试
            if (attempt < kFastPathMaxRetries - 1) {
                QThread::msleep(100);
            }
        }
        // 快速路径重试均失败，回退到注入器路径
        qDebug() << "快速路径重试耗尽，回退到注入器路径";
    }

    // =========================================================================
    // 回退路径：DLL 尚未注入，或快速路径失败——启动注入器进程完成注入 + 截图。
    // =========================================================================

    // 传给注入器/远程 LoadLibrary 的路径统一转成 Windows 原生分隔符（反斜杠）。
    // 截图与日志都按 PID 区分：多开时多个 DLL 实例写同一文件会互相覆写。
    QString DX11_CAPTURE_PATH = QDir::toNativeSeparators(AppPaths::instance().dx11CapturePathFor(pid));
    QString DX11_LOG_PATH = QDir::toNativeSeparators(AppPaths::instance().dx11LogPathFor(pid));
    QString DX11_HOOK_DLL_PATH = QDir::toNativeSeparators(AppPaths::instance().dx11HookDllPath());
    QString DX11_HOOK_DLL_NAME = AppPaths::instance().dx11HookDllName();
    QString remoteCaptureExe = AppPaths::instance().remoteCaptureExePath();

    // 确保目录存在
    QDir logDir = QFileInfo(DX11_LOG_PATH).absoluteDir();
    if (!logDir.exists()) {
        logDir.mkpath(".");
    }

    QDir captureDir = QFileInfo(DX11_CAPTURE_PATH).absoluteDir();
    if (!captureDir.exists()) {
        captureDir.mkpath(".");
    }

    if (!checkHookToolsExist()) {
        return false;
    }

    // 是否需要把截图额外持久化为 PNG 文件（开关，默认开）。
    // 关闭时向 DLL 传入哨兵路径，DLL 只写共享内存、不落盘。
    const bool persist = SETTING_CONFIG.getPersistScreenshot();
    const QString capturePathArg = persist ? DX11_CAPTURE_PATH : QStringLiteral("__NO_FILE__");

    // 记录截图前的共享内存序号，用于确认拿到的是本次写入的新帧。
    const uint32_t prevSeq = readDx11SharedSequence(pid);

    // 记录注入器运行前的注入状态，运行后用于检测"注入成功"并记录日志
    const bool wasInjectedBefore = isDllInjected(pid);

    QProcess process;
    // 合并 stdout/stderr，便于在注入或截图失败时看到注入器的完整诊断输出
    // （OpenProcess 失败、需要管理员权限、CaptureFrame 超时等都会打印在这里）。
    process.setProcessChannelMode(QProcess::MergedChannels);
    QStringList arguments;
    arguments << "-capture"
              << targetPid
              << DX11_HOOK_DLL_PATH
              << DX11_HOOK_DLL_NAME
              << capturePathArg;

    process.start(remoteCaptureExe, arguments);
    // 记录启动时刻，用于判断 PNG 回退读到的是本次截图还是上一次残留的文件
    const QDateTime captureStartedAt = QDateTime::currentDateTime();

    // 首次注入需依次等待 LoadLibrary 远程线程、模块出现、CaptureFrame 等待渲染
    // 线程出帧，最坏情况可达 ~13 秒；3 秒过短会在首次注入时误判超时并杀死注入器。
    if (!waitForProcessResponsive(process, 20000)) {
        qWarning() << "截图命令执行超时，注入器已被终止；已有输出:"
                   << process.readAll();
        process.kill();
        waitForProcessResponsive(process, 1000);

        // 注入器虽超时，但 DLL 可能已完成注入，检测并记录注入状态变化
        logDllInjectionStateChange(wasInjectedBefore, targetPid, pid);

        // 即使注入器超时，DLL 可能已成功注入。尝试用快速路径读取。
        if (captureViaEvent(pid, winImg) && !winImg.empty()) {
            Logger::log(QString("注入器超时但快速路径恢复成功，图像尺寸: %1 x %2")
                            .arg(winImg.cols).arg(winImg.rows));
            return true;
        }
        return false;
    }

    // 注入器已运行完毕，检测 DLL 是否由未注入变为已注入并记录
    logDllInjectionStateChange(wasInjectedBefore, targetPid, pid);

    // 无论成功与否都记录注入器退出码与输出，便于定位“共享内存打不开”的真正原因。
    const int exitCode = process.exitCode();
    const QByteArray injectorOutput = process.readAll();
    if (exitCode != 0) {
        qWarning() << "注入器 remote_capture_call.exe 返回非零退出码:" << exitCode;
        qWarning() << "注入器输出:" << injectorOutput;
    } else {
        qDebug() << "注入器输出:" << injectorOutput;
    }

    // 主路径：直接从共享内存读取像素数据，无需 PNG 落盘/解码中转。
    // 若渲染线程刚出新帧但序号尚未刷新，短暂轮询等待。
    for (int i = 0; i < 20; ++i) {
        if (readDx11SharedSequence(pid) != prevSeq) break;
        QThread::msleep(2);
    }

    if (readDx11SharedCaptureIfNew(pid, prevSeq, winImg)) {
        qDebug() << QString("截图成功(共享内存)，图像尺寸: %1 x %2  通道数: %3")
                        .arg(winImg.cols).arg(winImg.rows).arg(winImg.channels());
        return true;
    }
    qWarning() << "共享内存序号未前进，本次没有拿到新帧（拒绝返回上一帧画面）";

    // 注入器报告截图成功(退出码 0)，但共享内存始终打不开——这几乎必然是注入的
    // libdx11_hook.dll 是不含共享内存写入功能的旧版本(共享内存于 dx11-hook 的
    // “增加共享内存直传截图数据”提交后才引入)。旧 DLL 只写 PNG，因此下方 PNG
    // 回退仍能成功，但共享内存直传永远不可用。此时应重新编译并替换 hook DLL。
    if (exitCode == 0) {
        qWarning() << "注入器报告截图成功但共享内存不存在：注入的 libdx11_hook.dll "
                      "很可能是不支持共享内存的旧版本，请用当前 onmyoji-dx11-hook "
                      "源码重新编译并替换" << DX11_HOOK_DLL_PATH;
    }

    // 回退：共享内存不可用时，若开启了持久化则尝试读取 PNG 文件。
    // 必须校验文件时间戳：DLL 未写新帧时，上一次运行留下的同名 PNG 还在，
    // 直接读会把旧画面当成新截图（识别到早已消失的按钮）。
    if (persist && QFile::exists(DX11_CAPTURE_PATH)) {
        const QFileInfo captureFile(DX11_CAPTURE_PATH);
        if (captureFile.lastModified() < captureStartedAt.addSecs(-2)) {
            qWarning() << "截图文件早于本次截图请求，判定为残留旧文件并忽略:"
                       << DX11_CAPTURE_PATH << "mtime=" << captureFile.lastModified();
        } else {
            winImg = vision::imreadQt(DX11_CAPTURE_PATH);
            if (!winImg.empty()) {
                qDebug() << QString("截图成功(文件回退)，图像尺寸: %1 x %2  通道数: %3")
                                .arg(winImg.cols).arg(winImg.rows).arg(winImg.channels());
                return true;
            }
            qWarning() << "无法读取截图文件:" << DX11_CAPTURE_PATH;
        }
    }

    Logger::log(QString("截图失败：共享内存与文件均不可用"));
    return false;
}

bool dllSetLogPath(const QString& targetPid)
{
    if (targetPid.isEmpty()) {
        qWarning() << "无法获取目标进程ID";
        return false;
    }

    const DWORD pid = static_cast<DWORD>(targetPid.toULong());
    QString DX11_LOG_PATH = QDir::toNativeSeparators(AppPaths::instance().dx11LogPathFor(pid));
    QString DX11_HOOK_DLL_PATH = QDir::toNativeSeparators(AppPaths::instance().dx11HookDllPath());
    QString DX11_HOOK_DLL_NAME = AppPaths::instance().dx11HookDllName();
    QString remoteCaptureExe = AppPaths::instance().remoteCaptureExePath();

    QDir logDir = QFileInfo(DX11_LOG_PATH).absoluteDir();
    if (!logDir.exists()) {
        logDir.mkpath(".");
    }

    if (!checkHookToolsExist()) {
        return false;
    }

    QProcess process;
    process.setProcessChannelMode(QProcess::MergedChannels);

    QStringList arguments;
    arguments << "-log"
              << targetPid
              << DX11_HOOK_DLL_PATH
              << DX11_HOOK_DLL_NAME
              << DX11_LOG_PATH;

    qDebug() << "执行修改log地址命令:" << remoteCaptureExe << arguments;

    process.start(remoteCaptureExe, arguments);

    bool finished = false;
    QTimer timeoutTimer;
    timeoutTimer.setSingleShot(true);

    QObject::connect(&process, &QProcess::finished, [&](int, QProcess::ExitStatus) {
        finished = true;
    });

    QObject::connect(&timeoutTimer, &QTimer::timeout, [&]() {
        if (!finished) {
            process.kill();
            process.waitForFinished(1000);
        }
    });

    timeoutTimer.start(5000);

    // 等待进程完成，但允许处理其他事件
    while (!finished && process.state() == QProcess::Running) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 100);
    }

    bool success = false;
    if (process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0) {
        QByteArray output = process.readAll();
        qDebug() << "修改log地址命令输出:" << output;
        success = true;
    } else {
        QByteArray output = process.readAll();
        qWarning() << "修改log地址命令执行失败，退出码:" << process.exitCode();
        qWarning() << "输出:" << output;
    }

    return success;
}

bool isDllInjected(DWORD pid)
{
    // DLL 注入成功即在 DllMain 中创建该命名事件，事件存在 = DLL 在游戏进程内；
    // 游戏退出或尚未注入时事件不存在。仅打开句柄检查存在性，代价为一次系统调用。
    HANDLE hEvent = OpenEventW(SYNCHRONIZE, FALSE,
                               game::captureRequestEventName(pid).c_str());
    if (!hEvent) {
        return false;
    }
    CloseHandle(hEvent);
    return true;
}

bool dllStopHook(const QString& targetPid)
{
    QString DX11_HOOK_DLL_PATH = QDir::toNativeSeparators(AppPaths::instance().dx11HookDllPath());
    QString DX11_HOOK_DLL_NAME = AppPaths::instance().dx11HookDllName();
    QString remoteCaptureExe = AppPaths::instance().remoteCaptureExePath();

    if (targetPid.isEmpty()) {
        qWarning() << "无法获取目标进程ID";
        return false;
    }

    if (!checkHookToolsExist()) {
        return false;
    }

    QProcess process;
    QStringList arguments;
    arguments << "-stop"
              << targetPid
              << DX11_HOOK_DLL_PATH
              << DX11_HOOK_DLL_NAME;

    qDebug() << "执行停止dx11_hook命令:" << remoteCaptureExe << arguments;

    process.start(remoteCaptureExe, arguments);

    // 注入器内部等待 DLL 排空在途线程后卸载，最坏 ~15s，需完整覆盖
    if (!process.waitForFinished(20000)) {
        qWarning() << "停止dx11_hook命令执行超时";
        process.kill();
        return false;
    }

    int exitCode = process.exitCode();
    QByteArray output = process.readAllStandardOutput();
    QByteArray errorOutput = process.readAllStandardError();

    if (exitCode != 0) {
        qWarning() << "停止dx11_hook命令执行失败，退出码:" << exitCode;
        qWarning() << "错误输出:" << errorOutput;
        return false;
    }

    qDebug() << "停止dx11_hook命令输出:" << output;
    return true;
}

bool clickByDllInjection(const QString& targetPid, int x, int y)
{
    if (targetPid.isEmpty()) {
        qWarning() << "点击失败：无法获取目标进程ID";
        return false;
    }
    const DWORD pid = static_cast<DWORD>(targetPid.toULong());

    // =========================================================================
    // 快速路径：DLL 已注入时直接通过跨进程事件触发点击，延迟低、无需启动进程。
    // =========================================================================
    if (isClickEventAvailable(pid) && clickViaEvent(pid, x, y)) {
        qDebug() << QString("点击成功(快速路径) (%1, %2)").arg(x).arg(y);
        return true;
    }

    // =========================================================================
    // 回退路径：启动注入器 -click 完成注入 + 点击。
    // =========================================================================
    const QString remoteCaptureExe = AppPaths::instance().remoteCaptureExePath();
    const QString dllPath = QDir::toNativeSeparators(AppPaths::instance().dx11HookDllPath());
    const QString dllName = AppPaths::instance().dx11HookDllName();

    if (!QFile::exists(remoteCaptureExe) || !QFile::exists(dllPath)) {
        qWarning() << "点击失败：注入器或 DLL 不存在" << remoteCaptureExe << dllPath;
        return false;
    }

    // 记录注入器运行前的注入状态，运行后用于检测"注入成功"并记录日志
    const bool wasInjectedBefore = isDllInjected(pid);

    QProcess process;
    process.setProcessChannelMode(QProcess::MergedChannels);
    QStringList arguments;
    arguments << "-click"
              << targetPid
              << dllPath
              << dllName
              << QString::number(x)
              << QString::number(y);

    process.start(remoteCaptureExe, arguments);

    if (!waitForProcessResponsive(process, 20000)) {
        qWarning() << "点击命令执行超时，注入器已被终止；已有输出:"
                   << process.readAll();
        process.kill();
        waitForProcessResponsive(process, 1000);
        logDllInjectionStateChange(wasInjectedBefore, targetPid, pid);
        return false;
    }

    const int exitCode = process.exitCode();
    const QByteArray output = process.readAll();
    if (exitCode != 0) {
        qWarning() << "注入器 -click 失败，退出码:" << exitCode << "输出:" << output;
        return false;
    }

    logDllInjectionStateChange(wasInjectedBefore, targetPid, pid);
    Logger::log(QString("点击成功(注入器) (%1, %2)").arg(x).arg(y));
    return true;
}

bool swipeByDllInjection(const QString& targetPid, int x1, int y1, int x2, int y2,
                         const int trajectory, const int durationMs)
{
    if (targetPid.isEmpty()) {
        qWarning() << "滑动失败：无法获取目标进程ID";
        return false;
    }
    const DWORD pid = static_cast<DWORD>(targetPid.toULong());

    // =========================================================================
    // 快速路径：DLL 已注入时直接通过跨进程事件触发滑动，无需启动进程。
    // =========================================================================
    if (isClickEventAvailable(pid)
        && submitClickCommand(pid, x1, y1, x2, y2,
                              static_cast<uint32_t>(trajectory),
                              static_cast<uint32_t>(durationMs))) {
        qDebug() << QString("滑动成功(快速路径) (%1, %2)->(%3, %4)").arg(x1).arg(y1).arg(x2).arg(y2);
        return true;
    }

    // =========================================================================
    // 回退路径：启动注入器 -swipe 完成注入 + 滑动。
    // =========================================================================
    const QString remoteCaptureExe = AppPaths::instance().remoteCaptureExePath();
    const QString dllPath = QDir::toNativeSeparators(AppPaths::instance().dx11HookDllPath());
    const QString dllName = AppPaths::instance().dx11HookDllName();

    if (!QFile::exists(remoteCaptureExe) || !QFile::exists(dllPath)) {
        qWarning() << "滑动失败：注入器或 DLL 不存在" << remoteCaptureExe << dllPath;
        return false;
    }

    // 记录注入器运行前的注入状态，运行后用于检测"注入成功"并记录日志
    const bool wasInjectedBefore = isDllInjected(pid);

    QProcess process;
    process.setProcessChannelMode(QProcess::MergedChannels);
    QStringList arguments;
    arguments << "-swipe"
              << targetPid
              << dllPath
              << dllName
              << QString::number(x1)
              << QString::number(y1)
              << QString::number(x2)
              << QString::number(y2)
              << QString::number(trajectory)
              << QString::number(durationMs);

    process.start(remoteCaptureExe, arguments);

    // 手势执行需 durationMs + DLL 确认余量，注入器等待按此放宽
    if (!waitForProcessResponsive(process, 20000 + durationMs)) {
        qWarning() << "滑动命令执行超时，注入器已被终止；已有输出:"
                   << process.readAll();
        process.kill();
        waitForProcessResponsive(process, 1000);
        logDllInjectionStateChange(wasInjectedBefore, targetPid, pid);
        return false;
    }

    const int exitCode = process.exitCode();
    const QByteArray output = process.readAll();
    if (exitCode != 0) {
        // 旧版注入器/DLL 不支持 -swipe / InjectSwipe 导出，提示重新编译部署
        qWarning() << "注入器 -swipe 失败（注入器或 libdx11_hook.dll 可能是"
                      "不支持滑动的旧版本，请重新编译部署），退出码:"
                   << exitCode << "输出:" << output;
        return false;
    }

    logDllInjectionStateChange(wasInjectedBefore, targetPid, pid);
    Logger::log(QString("滑动成功(注入器) (%1, %2)->(%3, %4)").arg(x1).arg(y1).arg(x2).arg(y2));
    return true;
}

} // namespace capture
