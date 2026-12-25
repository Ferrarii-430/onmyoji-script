#ifndef SCRIPTACTIONS_H
#define SCRIPTACTIONS_H

#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QRectF>
#include <QString>
#include <QStringList>
#include <functional>
#include <opencv2/core/mat.hpp>
#include "src/engine/CvMatMeta.h"
#include <vector>

#include "src/vision/YOLODetector.h"

// OpenCV 多目标识别结果（DX11 原始捕获坐标系，可直接用于点击）
struct OpenCvMatch {
    cv::Rect rect;      // 匹配区域矩形
    double score = 0.0; // 匹配分数
    cv::Point center;   // 矩形中心点
};

// 点击位置的边框排除区域：相对匹配矩形的比例（0~1）。
// 例如 left=0.3 表示匹配框左侧 30% 的竖条带内不取点击点。
// 仅在随机点击（randomClick=true）时生效；全部为 0 表示不排除。
struct ClickExclude {
    double left = 0.0;   // 排除左侧 [0, left) 宽度比例的竖条带
    double right = 0.0;  // 排除右侧 (1-right, 1] 宽度比例的竖条带
    double top = 0.0;    // 排除上侧 [0, top) 高度比例的横条带
    double bottom = 0.0; // 排除下侧 (1-bottom, 1] 高度比例的横条带

    bool empty() const { return left <= 0.0 && right <= 0.0 && top <= 0.0 && bottom <= 0.0; }
};

namespace ocr {

// OCR 裁剪图预处理开关，可按位组合，仅在裁剪模式（roiPercent 有效）下生效。
// 小图文字像素少时逐项开启可显著提高识别率，也可只开需要的项避免副作用。
enum class Enhance : unsigned int
{
    None       = 0,
    Upscale    = 1u << 0, // 按目标文字高度等比放大（双三次插值）
    Grayscale  = 1u << 1, // 转灰度，去掉彩色背景干扰
    Contrast   = 1u << 2, // CLAHE 局部对比度增强，提亮暗底文字
    Sharpen    = 1u << 3, // USM 锐化，恢复放大后的笔画边缘
    AutoInvert = 1u << 4, // 暗底亮字自动反色为白底黑字，贴近模型训练分布
    All        = 0x1Fu,
};

constexpr Enhance operator|(const Enhance a, const Enhance b)
{
    return static_cast<Enhance>(static_cast<unsigned int>(a) | static_cast<unsigned int>(b));
}

constexpr Enhance operator&(const Enhance a, const Enhance b)
{
    return static_cast<Enhance>(static_cast<unsigned int>(a) & static_cast<unsigned int>(b));
}

constexpr bool hasFlag(const Enhance value, const Enhance flag)
{
    return (static_cast<unsigned int>(value) & static_cast<unsigned int>(flag)) != 0;
}

// 逐像素处理项（不含 Upscale）。识别整张图片时截图尺寸本就足够，
// 放大只会拖慢识别，故整图模式只保留这些项。
constexpr Enhance PixelEnhanceMask = Enhance::Grayscale | Enhance::Contrast
                                     | Enhance::Sharpen | Enhance::AutoInvert;

} // namespace ocr

// 滑动端点配置：支持固定百分比坐标、百分比矩形（内部随机取点），
// 以及 OCR / OpenCV / YOLO 识别结果 ROI（在同一张截图上识别后随机取点）。
struct SwipeEndpoint {
    enum class Mode { Point, Rect, Ocr, Opencv, Yolo };
    Mode mode = Mode::Point;

    QPointF pointPercent;   // Point：百分比坐标（0~100）
    QRectF rectPercent;     // Rect：百分比矩形（x,y,w,h），内部随机取点

    // OCR 模式
    QString ocrText;
    double ocrScore = 0.55;
    QRectF ocrSearchRoiPercent = QRectF(0.0, 0.0, 100.0, 100.0);
    ocr::Enhance ocrEnhance = ocr::Enhance::Upscale;

    // OpenCV 模式：模板路径、内联图或 data URI
    QString templatePath;
    double opencvScore = 0.55;
    bool colorCheck = false;
    cv::Size templateCaptureSize;

    // YOLO 模式
    QString yoloLabel;
    double yoloScore = 0.55;
};

// 脚本动作层：对外提供"识别 + 点击"的高层原子动作，
// 由 TaskRunner / 场景逻辑调用。
// 截图、窗口、输入、识别等实现分别位于 game/、vision/ 模块。
class ScriptActions : public QObject
{
    Q_OBJECT

public:
    // 每个线程一份实例。
    // 多会话并发后，任务执行在各自的 worker 线程，实例里的状态
    // （协作弹窗守卫开关、最近一次结果图）必须按线程隔离，
    // 否则 A 会话开的守卫会作用到 B 会话的识别流程上。
    // 所有既有调用点（ScriptActions::instance()）无需修改即可作用于当前线程。
    static ScriptActions& instance();

    ScriptActions(const ScriptActions&) = delete;
    ScriptActions& operator=(const ScriptActions&) = delete;

    // 结果图回显回调：识别出结果后由本类主动调用。
    // 任务跑在 worker 线程、UI 在主线线程，Qt 信号无法在「UI 线程 connect 的对象」
    // 与「worker 线程的实例」之间建立连接，因此改由 TaskRunner 注入回调，
    // 在回调里 emit 自己的信号完成跨线程投递。
    // path 为磁盘路径或 memoryResultKey()；img 仅在内存回显模式下非空。
    using ShowImageCallback = std::function<void(const QString& path, const cv::Mat& img)>;
    void setShowImageCallback(ShowImageCallback callback);

    // OpenCV 模板匹配识别并点击，成功返回结果图路径，失败返回空
    // colorCheck 为是否做 HSV 颜色校验（用于区分同形状不同色的模板）
    // exclude 为随机点击时排除的边框区域比例，仅在 randomClick=true 时生效
    QString opencvRecognizesAndClick(const QString& templPath, double threshold, bool randomClick,
                                     bool colorCheck = false, const ClickExclude& exclude = ClickExclude{},
                                     bool skipCollaborationGuard = false);
    QString opencvRecognizesAndClickByBase64(const QString& base64, double threshold, bool randomClick,
                                             bool colorCheck = false, const cv::Size& captureSize = cv::Size(),
                                             const ClickExclude& exclude = ClickExclude{},
                                             bool skipCollaborationGuard = false);

    // OpenCV 多目标识别：找出截图中所有匹配模板的区域，回显带 ROI 框的结果图，不点击。
    // 返回所有匹配结果（DX11 原始捕获坐标系），按分数降序排列，供调用方做下一步判断。
    std::vector<OpenCvMatch> opencvFindAll(const QString& templPath, double threshold, bool colorCheck = false);

    // 判断截图中是否包含模板图片（纯检测，不点击）：
    // 命中任一满足阈值的匹配返回 true，截图失败或模板加载失败返回 false。
    // colorCheck 为是否做 HSV 颜色校验（用于区分同形状不同色的模板）
    bool opencvContains(const QString& templPath, double threshold, bool colorCheck = false);

    // OCR 识别；roiPercent 为识别区域（左/上/宽/高，单位为图片尺寸的百分比 0~100）；
    // 宽或高 <= 0 时表示识别整张图
    // enhance 默认 Upscale：小裁剪图自动放大是本就存在的行为，保持不变；
    // 其余增强项（灰度/对比度/锐化/反色）默认关闭，需显式开启。
    // 裁剪模式下全部项生效；识别整张图片时只应用逐像素项，不做放大。
    // minScore 为置信度阈值：分数低于该值的结果直接丢弃；不填（默认 0）表示不过滤。
    QJsonArray ocrRecognizes(const QRectF& roiPercent = QRectF(),
                             ocr::Enhance enhance = ocr::Enhance::Upscale,
                             double minScore = 0.0);
    QString ocrRecognizesAndClick(const QString& ocrText, double threshold, bool randomClick,
                                  const QRectF& roiPercent = QRectF(),
                                  ocr::Enhance enhance = ocr::Enhance::Upscale,
                                  bool skipCollaborationGuard = false);
    // 与 ocrRecognizesAndClick 完全一致，唯一区别在文字匹配方式：
    // 不要求识别结果与 ocrText 完全相等，只要识别文字「包含」ocrText 即视为命中（忽略大小写与首尾空白），
    // 用于识别结果带前缀/后缀（如「今日已获得裂变之眼：xxx」）时按子串定位点击。
    QString ocrRecognizesAndClickContains(const QString& ocrText, double threshold, bool randomClick,
                                          const QRectF& roiPercent = QRectF(),
                                          ocr::Enhance enhance = ocr::Enhance::Upscale,
                                          bool skipCollaborationGuard = false);
    // 单次 OCR 识别，多个文字按填入顺序作为优先级，命中首个即点击并返回命中的文字，
    // 全部未命中返回空。用于「只识别一次、多关键字择一点击」的场景。
    QString ocrRecognizesAndClickAny(const QStringList& ocrTexts, double threshold, bool randomClick,
                                     const QRectF& roiPercent = QRectF(),
                                     ocr::Enhance enhance = ocr::Enhance::Upscale,
                                     bool skipCollaborationGuard = false);
    // 单次 OCR 识别，点击与锚点文字水平中心最接近的候选文字，成功返回结果图路径。
    // 用于「同类按钮多处出现（如多张卡片的「选择」），需按卡片标题就近选择」的场景：
    // 先按 anchorText 定位水平中心，再在 ocrText 候选中取中心 x 偏差最小的一项点击。
    // exclude 为随机点击时排除的边框区域比例，仅在 randomClick=true 时生效
    QString ocrRecognizesAndClickNearestX(const QString& ocrText, const QString& anchorText,
                                          double threshold, bool randomClick,
                                          const QRectF& roiPercent = QRectF(),
                                          ocr::Enhance enhance = ocr::Enhance::Upscale,
                                          const ClickExclude& exclude = ClickExclude{},
                                          bool skipCollaborationGuard = false);

    // 判断区域内是否出现目标文字（纯检测，不点击）：
    // 识别结果与 ocrText 完全相等（== 全等匹配，非子串）且分数 >= threshold 时返回 true；
    // 未命中、命中但分数不足或截图失败返回 false。命名参考 yoloContainsLabels。
    // 与 opencvContains / yoloContainsLabels 一致，调用后会把本次截图回显到界面。
    bool ocrContainsText(const QString& ocrText, double threshold,
                         const QRectF& roiPercent = QRectF(),
                         ocr::Enhance enhance = ocr::Enhance::Upscale);

    // 与 ocrContainsText 完全一致，唯一区别在文字匹配方式：
    // 不要求识别结果与 ocrText 完全相等，只要识别文字「包含」ocrText（子串）即视为命中（忽略大小写与首尾空白），
    // 用于识别结果带前缀/后缀（如「今日已获得裂变之眼：xxx」「挑战 3/5」）时判断目标是否出现。
    bool ocrContainsSubText(const QString& ocrText, double threshold,
                            const QRectF& roiPercent = QRectF(),
                            ocr::Enhance enhance = ocr::Enhance::Upscale);

    // 按百分比区域直接点击（无任何识别）：roiPercent 为点击区域（左/上/宽/高，单位为图片尺寸的百分比 0~100），
    // randomClick 为 true 时在矩形内随机取点，否则点击矩形中心。
    // 成功返回带区域框和点击标记的结果图路径，截图失败或区域无效返回空。
    // 开启协作弹窗守卫时，点击前会先扫协作弹窗并取消（无识别无法以失败信号发现遮挡，故改为事前清理）
    QString clickInRoi(const QRectF& roiPercent, bool randomClick = true,
                       bool skipCollaborationGuard = false);

    // 两点滑动（无识别）：fromPercent 为按下点、toPercent 为抬起点，
    // 坐标单位为图片尺寸的百分比 0~100。trajectoryType 为滑动轨迹类型字符串
    // （LINEAR 直线 / BEZIER 贝塞尔曲线 / S_CURVE S形曲线 / RANDOM_WALK 随机漫步），
    // durationMs 为按下到抬起的总时长（毫秒）。
    // 成功返回带起止点与滑动方向标记的结果图路径，截图失败返回空。
    // 开启协作弹窗守卫时，滑动前会先扫协作弹窗并取消（与 clickInRoi 同理）
    QString swipeBetweenPoints(const QPointF& fromPercent, const QPointF& toPercent,
                               const QString& trajectoryType = QStringLiteral("BEZIER"),
                               int durationMs = 500,
                               bool skipCollaborationGuard = false);
    // 新增重载：起止点可传 QRectF（百分比区域），在区域内随机取点；
    // 支持 QPointF -> QRectF、QRectF -> QPointF、QRectF -> QRectF。
    QString swipeBetweenPoints(const QRectF& fromRoiPercent, const QPointF& toPercent,
                               const QString& trajectoryType = QStringLiteral("BEZIER"),
                               int durationMs = 500,
                               bool skipCollaborationGuard = false);
    QString swipeBetweenPoints(const QPointF& fromPercent, const QRectF& toRoiPercent,
                               const QString& trajectoryType = QStringLiteral("BEZIER"),
                               int durationMs = 500,
                               bool skipCollaborationGuard = false);
    QString swipeBetweenPoints(const QRectF& fromRoiPercent, const QRectF& toRoiPercent,
                               const QString& trajectoryType = QStringLiteral("BEZIER"),
                               int durationMs = 500,
                               bool skipCollaborationGuard = false);
    // 端点可各自使用固定坐标/区域或 OCR / OpenCV / YOLO 识别 ROI 后执行拖拽
    // recognition 模式全部在同一张截图内解析，避免多次截图导致起点终点画面对不上
    QString swipeBetweenEndpoints(const SwipeEndpoint& from, const SwipeEndpoint& to,
                                  const QString& trajectoryType = QStringLiteral("BEZIER"),
                                  int durationMs = 500,
                                  bool skipCollaborationGuard = false);
    // 从步骤配置解析滑动端点（prefix 为 swipeFrom / swipeTo）
    static SwipeEndpoint swipeEndpointFromConfig(const QJsonObject& step, const QString& prefix);

    // YOLO 识别（纯识别，不点击）。返回所有检测结果，由调用方决定如何处理
    std::vector<Detection> yoloRecognizes(double threshold);
    // YOLO 是否包含指定标签；matchAll 为 false 时任一标签命中即返回 true
    bool yoloContainsLabels(double threshold, const QStringList& targetLabels, bool matchAll = false);
    QString yoloRecognizesAndClick(double threshold, bool randomClick, const QString& targetLabelName,
                                   const ClickExclude& exclude = ClickExclude{},
                                   bool skipCollaborationGuard = false);

    // 在 YOLO 识别结果中点击指定标签，成功返回 true
    // exclude 为随机点击时排除的边框区域比例，仅在 randomClick=true 时生效
    bool clickDetectionByLabel(const QString& targetLabel, double threshold,
                               bool randomClick = true,
                               const ClickExclude& exclude = ClickExclude{},
                               bool skipCollaborationGuard = false);
    // 单次 YOLO 识别，多个标签按填入顺序作为优先级，命中首个即点击并返回命中的标签，
    // 全部未命中返回空。用于「只识别一次、多标签择一点击」的场景。
    QString clickFirstDetectionByLabels(const QStringList& targetLabels, double threshold,
                                        bool randomClick = true,
                                        const ClickExclude& exclude = ClickExclude{},
                                        bool skipCollaborationGuard = false);
    static bool hasDetectionWithLabel(const std::vector<Detection>& detections, const QString& targetLabel);

    // 协作弹窗守卫开关（默认关闭）：开启后各「识别+点击」方法在识别失败时自动做
    // 「扫协作弹窗 → 取消 → 重试一次」；clickInRoi 无识别、无失败信号，改为点击前先扫协作弹窗。
    // 需要处理协作邀请的场景/任务显式开启，用完关闭，避免影响其他场景与编辑器步骤测试。
    // 单次调用想跳过守卫时，调用各点击方法时末尾传 skipCollaborationGuard=true，不影响全局开关
    void setCollaborationGuardEnabled(bool enabled);
    bool isCollaborationGuardEnabled() const;

    // 协作弹窗检查（显式调用，不受守卫开关影响，供场景在流程节点前清场、等待超时后兜底扫描）：
    // 命中协作弹窗则点击取消并等待 1s，返回 true；未命中等待 500ms 后返回 false
    bool hasCollaboration();

    // 发射信号让 UI 显示识别结果图
    void processAndShowImage(const QString& imagePath);

    // persistScreenshot 关闭时的内存回显：结果图不落盘，只存内存，
    // 信号/返回值中用该 key 标识缓存图像，UI 侧据此从内存取图显示
    static const QString& memoryResultKey();
    // 取最近一次缓存的结果图（无缓存返回空 Mat）；返回深拷贝，调用方可安全使用
    cv::Mat memoryResultImage() const;

    // 进程级最近一张结果图（线程安全）。
    // 内存回显的图存在「当前线程」的实例里，而 UI 在线程外取不到；
    // 界面兜底显示时用这个，避免出现「memory:// 无法加载」。
    static cv::Mat lastResultImage();

    // 释放内存回显缓存。任务结束时调用：线程局部实例常驻到线程退出，
    // 不主动释放会让一张整屏大小的结果图跟着线程一直占着内存
    void releaseMemoryResult();

signals:
    void requestShowImage(const QString& imagePath, const cv::Mat& image);

private:
    ScriptActions() = default;

    // 协作弹窗取消核心：YOLO 识别并点击 common-btn-red_x_transparent（阈值 0.50），
    // 命中则记录日志并等待 1s，返回 true；未命中返回 false 且不额外等待。
    // 供扫描点击守卫与 hasCollaboration 使用；直调 yoloRecognizesAndClickImpl 防止递归
    bool cancelCollaborationPopup();

    // 「识别+点击」的原始实现（无弹窗守卫）。公有方法统一包装为
    // （仅当 m_collaborationGuardEnabled 开启时生效）：
    // 失败 → cancelCollaborationPopup() 命中（弹窗已取消）→ 原始实现重试一次
    QString yoloRecognizesAndClickImpl(double threshold, bool randomClick, const QString& targetLabelName,
                                       const ClickExclude& exclude);
    QString opencvRecognizesAndClickImpl(const QString& templPath, double threshold, bool randomClick,
                                         bool colorCheck, const ClickExclude& exclude);
    QString ocrRecognizesAndClickImpl(const QString& ocrText, double threshold, bool randomClick,
                                      const QRectF& roiPercent, ocr::Enhance enhance);
    QString ocrRecognizesAndClickContainsImpl(const QString& ocrText, double threshold, bool randomClick,
                                              const QRectF& roiPercent, ocr::Enhance enhance);
    QString ocrRecognizesAndClickAnyImpl(const QStringList& ocrTexts, double threshold, bool randomClick,
                                         const QRectF& roiPercent, ocr::Enhance enhance);
    QString ocrRecognizesAndClickNearestXImpl(const QString& ocrText, const QString& anchorText,
                                              double threshold, bool randomClick,
                                              const QRectF& roiPercent, ocr::Enhance enhance,
                                              const ClickExclude& exclude);
    QString clickFirstDetectionByLabelsImpl(const QStringList& targetLabels, double threshold,
                                            bool randomClick, const ClickExclude& exclude);

    static QString resolveTemplatePath(const QString& templatePath, const QString& basePath);

    // 命中某个 YOLO 检测框后：画框、保存调试图、回显并点击
    // exclude 为随机点击时排除的边框区域比例，仅在 randomClick=true 时生效
    void clickDetection(const Detection& det, bool randomClick = true,
                        const ClickExclude& exclude = ClickExclude{});
    // 命中某条 OCR 文字后：换算坐标、画框、保存调试图、回显并点击，返回结果图路径
    // roiScale 为裁剪图送入 OCR 前的放大倍数，用于把 OCR 坐标还原回裁剪图原始像素
    // exclude 为随机点击时排除的边框区域比例，仅在 randomClick=true 时生效
    QString ocrClickMatchedItem(const cv::Mat& winImg, const QJsonObject& item, const cv::Rect& roiRect,
                                bool useRoi, double roiScale, bool randomClick,
                                const ClickExclude& exclude = ClickExclude{});

    // 统一处理识别结果图：persistScreenshot 开启时写盘并回显文件路径，
    // 关闭时只存内存并回显内存 key，替代每次识别的磁盘 IO。
    // 返回值：文件模式为结果图路径，内存模式为 memoryResultKey()；非空均表示成功
    QString saveResultAndShow(const cv::Mat& resultImg);

    // 协作弹窗守卫开关：默认关闭，开启后扫描点击方法识别失败时自动扫协作弹窗并重试一次
    bool m_collaborationGuardEnabled = false;

    // 结果图回显回调；为空时退回到 requestShowImage 信号（UI 线程内的单线程场景）
    ShowImageCallback m_showImageCallback;

    // persistScreenshot 关闭时缓存最近一次的结果图，供 UI 内存回显
    cv::Mat m_memoryResultImage;
};

#endif // SCRIPTACTIONS_H
