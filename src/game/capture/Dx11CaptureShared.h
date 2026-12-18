//
// DX11 截图共享内存协议。
// 该文件的结构体布局必须与注入 DLL (onmyoji-dx11-hook/src/main.cpp) 中的
// Dx11CaptureShared 完全一致，用于 DLL 与本进程之间直接传递原始像素数据，
// 避免 PNG 落盘/解码中转。
//
#ifndef DX11_CAPTURE_SHARED_H
#define DX11_CAPTURE_SHARED_H

#include <cstdint>

// ============================================================================
// 命名对象前缀。
//
// 实际名称 = 前缀 + "_" + 十进制 PID，例如 OnmyojiDx11CaptureShared_12345。
// 多开时多个游戏进程各自注入一份 DLL，若共用固定名会互相覆写像素数据，
// 表现为「A 窗口的截图里出现 B 窗口的画面」。因此两侧都必须按 PID 隔离：
//   - DLL 侧（dx11_hook/src/main.cpp）用 GetCurrentProcessId()
//   - 脚本侧用绑定的目标 PID（见 src/game/GameContext.h）
// 两边规则必须完全一致，否则会「注入成功但永远截不到图」。
// ============================================================================
#define DX11_SHARED_NAME_PREFIX            L"OnmyojiDx11CaptureShared"
#define DX11_CAPTURE_REQUEST_EVENT_PREFIX  L"OnmyojiDx11CaptureRequest"
#define DX11_CAPTURE_READY_EVENT_PREFIX    L"OnmyojiDx11CaptureFrameReady"
#define DX11_CLICK_SHARED_PREFIX           L"OnmyojiDx11ClickShared"
#define DX11_CLICK_REQUEST_EVENT_PREFIX    L"OnmyojiDx11ClickRequest"

static const uint32_t DX11_SHARED_MAGIC = 0x31315844; // 'DX11'
static const uint32_t DX11_SHARED_VERSION = 1;

#pragma pack(push, 4)
struct Dx11CaptureShared {
    uint32_t magic;     // DX11_SHARED_MAGIC
    uint32_t version;   // DX11_SHARED_VERSION
    uint32_t sequence;  // 每次成功写入自增
    uint32_t status;    // 0 = 成功，非 0 = 无有效数据
    uint32_t width;
    uint32_t height;
    uint32_t channels;  // 固定为 4
    uint32_t dataSize;  // = width * height * 4
    // 紧随其后是后备缓冲区的原始像素（DLL 不做通道交换），top-down、每行
    // width*4 字节、无 padding。字节序即后备缓冲区格式：onmyoji 为
    // DXGI_FORMAT_R8G8B8A8_UNORM，故实际为 R,G,B,A，读取端需按 RGBA 处理。
};
#pragma pack(pop)

// ============================================================================
// 坐标点击/滑动（后台输入注入）共享内存协议。
// 该文件的结构体布局必须与注入 DLL (D:/CppProduct/dx11_hook/src/main.cpp) 中的
// Dx11ClickCommand 完全一致。DLL 已注入游戏进程，向 swap chain 输出窗口
// PostMessage 鼠标消息实现后台点击/滑动。script 进程把命令写入共享内存并
// SetEvent 请求事件，轮询 doneSeq 确认 DLL 已投递完成。
// 命名对象同样按 PID 隔离，前缀见上方 DX11_CLICK_*_PREFIX。
// ============================================================================

static const uint32_t DX11_CLICK_MAGIC = 0x314B4C43; // 'CLK1'
static const uint32_t DX11_CLICK_VERSION = 2;

// 滑动轨迹类型常量，取值与 script 侧 MouseSimulator::TrajectoryType 一致
static const uint32_t DX11_SWIPE_TRAJECTORY_LINEAR = 0;
static const uint32_t DX11_SWIPE_TRAJECTORY_BEZIER = 1;
static const uint32_t DX11_SWIPE_TRAJECTORY_S_CURVE = 2;
static const uint32_t DX11_SWIPE_TRAJECTORY_RANDOM_WALK = 3;

#pragma pack(push, 4)
struct Dx11ClickCommand {
    uint32_t magic;     // DX11_CLICK_MAGIC
    uint32_t version;   // DX11_CLICK_VERSION
    uint32_t sequence;  // 写端每次请求自增
    uint32_t doneSeq;   // DLL 执行投递后置为本次 sequence
    int32_t  x;         // 起点，截图像素坐标（与后备缓冲区一致）
    int32_t  y;
    // ---- v2 新增：滑动扩展字段（单击时 x2==x && y2==y）----
    int32_t  x2;        // 滑动终点（抬起点）；单击时与 x/y 相同
    int32_t  y2;
    uint32_t trajectory; // 滑动轨迹类型，见 DX11_SWIPE_TRAJECTORY_*；单击时忽略
    uint32_t durationMs; // 按下到抬起的总时长；0 视为单击
};
#pragma pack(pop)

// ============================================================================
// 百鬼夜行实体扫描共享内存协议。
// DLL 侧 (dx11_hook/src/main.cpp::EntityScanWorkerThread) 每秒做一次进程内
// 差分：float32 对 (x,y) 且 x 持续递减 = 从右向左行走的实体（式神/道具）。
// 实时实体表写入 OnmyojiDx11EntityShared_{pid}，本进程映射读取。
// 结构布局必须与 DLL 侧 Dx11EntityShared 完全一致。
// 已知限制：heroId 为 DLL 侧 ±512B 邻近 u32 ∈ [200,700] 的参考值
// （0x100=256 等常量会污染归属），精确归属待后续升级。
// ============================================================================
#define DX11_ENTITY_SHARED_PREFIX L"OnmyojiDx11EntityShared"

static const uint32_t DX11_ENTITY_MAGIC = 0x314E5445;   // 'ENT1'
static const uint32_t DX11_ENTITY_VERSION = 1;
static const uint32_t DX11_ENTITY_CAPACITY = 128;

#pragma pack(push, 4)
struct Dx11EntitySample {
    uint64_t addr;      // 最近观测的 x float32 地址（调试/后续精确归属用）
    float    x;         // 游戏坐标 x（追踪值）
    float    y;         // 邻居 +4 的 float（y，噪声较多仅供参考）
    float    vx;        // 速度（单位/秒，负值=向左）
    uint32_t heroId;    // 邻近归属参考值（0=无）
    uint32_t obs;       // 轨迹观测帧数
    char     name[32];  // UTF-8 名称（预留）
};
struct Dx11EntityShared {
    uint32_t magic;        // DX11_ENTITY_MAGIC
    uint32_t version;      // DX11_ENTITY_VERSION
    uint32_t sequence;     // 每轮刷新自增（读端据此判断新帧）
    uint32_t status;       // 0 = 有有效数据
    uint32_t entityCount;  // 本帧有效实体数
    uint32_t trackTotal;   // 名单总数（FairGhostList 长度）
    uint32_t beanNum;      // 豆子数
    uint32_t chooseIndex;  // 押注选择（0 基）
    uint32_t optionCount;  // 3 选 1 候选数
    uint32_t optionIds[4]; // 候选 id
    uint32_t scanMs;       // 本轮扫描耗时（毫秒）
    uint32_t reserved;
    Dx11EntitySample entities[DX11_ENTITY_CAPACITY];
};
#pragma pack(pop)

// ---------------------------------------------------------------------------
// 百鬼夜行实时状态：DLL 侧 Python 每轮写入，主项目直接读内存。
// 走共享内存而不是写文件，是为了去掉每 0.1s 三次 rename 带来的磁盘/杀软开销，
// 同时保证 targets / items / stats 来自同一帧。
// ---------------------------------------------------------------------------
#define GW_LIVE_MAGIC      0x474C4956u   // 'GLIV'
#define GW_LIVE_VERSION    1u
#define GW_LIVE_TARGET_CAP 64
#define GW_LIVE_ITEM_CAP   16
#define GW_LIVE_REWARD_CAP 32
#define GW_LIVE_BYTES      (52 + GW_LIVE_TARGET_CAP * 20 + GW_LIVE_ITEM_CAP * 24 + GW_LIVE_REWARD_CAP * 4)

#pragma pack(push, 4)
struct GwLiveTarget {
    uint32_t heroId;
    float    prog;
    float    age;
    float    mul;
    float    rx;      // 真实世界 x（FairModelPosDict），0 = 无
};
struct GwLiveItem {
    float    x;
    float    y;
    char     type[16];
};
struct GwLiveShared {
    uint32_t magic;
    uint32_t version;
    uint32_t sequence;      // 写完数据后自增（seqlock，读端前后各读一次比对）
    uint32_t targetCount;
    uint32_t itemCount;
    uint32_t walk;
    uint32_t born;
    uint32_t alive;
    uint32_t hit;
    uint32_t throwN;
    uint32_t bean;
    uint32_t rewardCount;
    uint32_t reserved;
    GwLiveTarget targets[GW_LIVE_TARGET_CAP];
    GwLiveItem   items[GW_LIVE_ITEM_CAP];
    uint32_t     rewardIds[GW_LIVE_REWARD_CAP];
};
#pragma pack(pop)

// ============================================================================
// 六道之门浮岛（按需扫描，非实时）
// 布局必须与 dx11_hook/src/main.cpp 的 LiudaoShared 逐字节一致。
// qtTest 写 requestId 请求一次扫描；DLL 侧 Python 扫完后写回 islands 并抬 servedId。
// ============================================================================
#define LD_SHARED_MAGIC    0x4C444953u   // 'LDIS'
#define LD_SHARED_VERSION  1u
#define LD_MAX_ISLANDS     8

#pragma pack(push, 4)
struct LiudaoIsland {
    float    x;
    float    y;
    float    z;         // 预留（3D 坐标 z，当前 0）
    uint32_t gid;       // 节点 gid（调试用）
    char     type[64];  // 图片名（UTF-8，如 ui_new/.../pic_liudao_yuedu_zhandou.png）
};
struct LiudaoShared {
    uint32_t magic;      // LD_SHARED_MAGIC
    uint32_t version;
    uint32_t requestId;  // qtTest 写：请求序号（每次读取 +1）
    uint32_t servedId;   // DLL 写：已完成的请求序号
    uint32_t sequence;   // 每次结果自增（seqlock 用）
    uint32_t count;      // 浮岛数量
    uint32_t status;     // 0=ok
    uint32_t reserved;
    LiudaoIsland islands[LD_MAX_ISLANDS];
};
#pragma pack(pop)

// ============================================================================
// 六道之门技能等级（按需扫描，非实时）
// 布局必须与 dx11_hook/src/main.cpp 的 LiudaoSkillShared 逐字节一致。
// qtTest 写 requestId 请求一次扫描；DLL 侧 Python 扫当前可见技能面板后写回 skills 并抬 servedId。
// ============================================================================
#define LS_SHARED_MAGIC    0x4C44534Bu   // 'LDSK'
#define LS_SHARED_VERSION  1u
#define LS_MAX_SKILLS      16

#pragma pack(push, 4)
struct LiudaoSkillEntry {
    uint32_t skillId;    // 技能 id（icon/skill/<id>.png）
    uint32_t level;      // 当前等级（img_level 下的 Text 文本）
};
struct LiudaoSkillShared {
    uint32_t magic;      // LS_SHARED_MAGIC
    uint32_t version;
    uint32_t requestId;  // qtTest 写：请求序号（每次读取 +1）
    uint32_t servedId;   // DLL 写：已完成的请求序号
    uint32_t sequence;   // 每次结果自增（seqlock 用）
    uint32_t count;      // 技能数量
    uint32_t status;     // 0=ok
    uint32_t reserved;
    LiudaoSkillEntry skills[LS_MAX_SKILLS];
};
#pragma pack(pop)

#endif // DX11_CAPTURE_SHARED_H
