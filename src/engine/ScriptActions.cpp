#include "src/engine/ScriptActions.h"

#include <windows.h>
#include <algorithm>
#include <climits>
#include <cmath>
#include <limits>
#include <QDebug>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QJsonObject>
#include <QMutex>
#include <QMutex>
#include <QMutexLocker>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include "src/core/AppPaths.h"
#include "src/core/EventLoopUtils.h"
#include "src/core/Logger.h"
#include "src/core/SettingManager.h"
#include "src/game/GameWindow.h"
#include "src/game/capture/CaptureService.h"
#include "src/vision/ClassNameCache.h"
#include "src/vision/Geometry.h"
#include "src/vision/ImageIo.h"
#include "src/vision/OcrEngine.h"
#include "src/vision/TemplateMatcher.h"
#include "src/vision/TemplateRef.h"

namespace {

struct CachedTemplate {
    qint64 fileSize = 0;
    qint64 modifiedTime = 0;
    cv::Mat image;
};

struct CachedTemplateWithMask {
    qint64 fileSize = 0;
    qint64 modifiedTime = 0;
    cv::Mat gray;
    cv::Mat mask;
};

// 加载模板并提取灰度图 + Alpha 掩码（若模板为 PNG 透明图）。
// 返回的 gray 可直接传给 findTemplate，mask 用于忽略透明区域。
//
// 两个注意点：
// 1) 任何 QFileInfo 调用之前必须先校验路径。超长且含 '/' 的串（旧配置把
//    内联图存成裸 base64）会让 QFileInfo::absoluteFilePath() 在 Qt6Core
//    路径扫描里空指针崩溃（0xC0000005 @ Qt6Core.dll+0x22366d）。
// 2) 缓存被多个会话的 worker 线程共用，QHash 的查找/插入/清零必须串行化，
//    否则并发 clear() 会让另一个线程拿到已释放的桶。
CachedTemplateWithMask loadTemplateWithMask(const QString& templatePath, bool& cacheHit)
{
    static QMutex cacheMutex;
    static QHash<QString, CachedTemplateWithMask> cache;

    cacheHit = false;

    QString invalidReason;
    if (!vision::isValidTemplatePath(templatePath, &invalidReason)) {
        Logger::log(QString("模板路径非法，已跳过加载: %1（%2）")
                        .arg(vision::elideForLog(templatePath), invalidReason));
        return CachedTemplateWithMask{};
    }

    const QFileInfo fileInfo(templatePath);
    const QString canonicalPath = fileInfo.canonicalFilePath();
    const QString cacheKey = canonicalPath.isEmpty() ? fileInfo.absoluteFilePath() : canonicalPath;
    const qint64 fileSize = fileInfo.size();
    const qint64 modifiedTime = fileInfo.lastModified().toMSecsSinceEpoch();

    {
        QMutexLocker locker(&cacheMutex);
        const auto cached = cache.constFind(cacheKey);
        if (cached != cache.cend()
            && cached->fileSize == fileSize
            && cached->modifiedTime == modifiedTime
            && !cached->gray.empty()) {
            cacheHit = true;
            return cached.value();
        }
    }

    cv::Mat src = vision::imreadQt(templatePath, cv::IMREAD_UNCHANGED);
    if (src.empty()) {
        return CachedTemplateWithMask{};
    }

    cv::Mat gray, mask;
    vision::extractTemplateMask(src, gray, mask);
    if (gray.empty()) {
        return CachedTemplateWithMask{};
    }

    CachedTemplateWithMask item{fileSize, modifiedTime, gray, mask};
    {
        QMutexLocker locker(&cacheMutex);
        if (cache.size() >= 64 && !cache.contains(cacheKey)) {
            cache.clear();
        }
        cache.insert(cacheKey, item);
    }
    return item;
}

// 加载彩色模板(BGR)并带缓存，供 HSV 颜色校验使用。
cv::Mat loadTemplateColor(const QString& templatePath, bool& cacheHit)
{
    static QMutex cacheMutex;
    static QHash<QString, CachedTemplate> cache;

    cacheHit = false;

    QString invalidReason;
    if (!vision::isValidTemplatePath(templatePath, &invalidReason)) {
        Logger::log(QString("彩色模板路径非法，已跳过加载: %1（%2）")
                        .arg(vision::elideForLog(templatePath), invalidReason));
        return cv::Mat();
    }

    const QFileInfo fileInfo(templatePath);
    const QString canonicalPath = fileInfo.canonicalFilePath();
    const QString cacheKey = canonicalPath.isEmpty() ? fileInfo.absoluteFilePath() : canonicalPath;
    const qint64 fileSize = fileInfo.size();
    const qint64 modifiedTime = fileInfo.lastModified().toMSecsSinceEpoch();

    {
        QMutexLocker locker(&cacheMutex);
        const auto cached = cache.constFind(cacheKey);
        if (cached != cache.cend()
            && cached->fileSize == fileSize
            && cached->modifiedTime == modifiedTime
            && !cached->image.empty()) {
            cacheHit = true;
            return cached->image;
        }
    }

    cv::Mat image = vision::imreadQt(templatePath, cv::IMREAD_COLOR);
    if (image.empty()) {
        return image;
    }

    CachedTemplate item{fileSize, modifiedTime, image};
    {
        QMutexLocker locker(&cacheMutex);
        if (cache.size() >= 64 && !cache.contains(cacheKey)) {
            cache.clear();
        }
        cache.insert(cacheKey, item);
    }
    return image;
}

// 在结果图上绘制点击标记：白色描边 + 红点 + 十字线
void drawClickMarker(cv::Mat& img, const cv::Point& clickPt)
{
    constexpr int radius = 7;
    cv::circle(img, clickPt, radius + 2, cv::Scalar(255, 255, 255), 2);
    cv::circle(img, clickPt, radius, cv::Scalar(0, 0, 255), -1);
    cv::drawMarker(img, clickPt, cv::Scalar(255, 255, 255),
                   cv::MARKER_CROSS, radius * 2, 1);
}

// 在识别框上方绘制标签文字（分数/类别名）；框贴近顶部导致文字超出画面时，
// 改画到框内顶部，并把文字夹取到图像范围内，保证标签始终可见。
void drawLabelNearBox(cv::Mat& img, const cv::Rect& box, const std::string& text,
                      const double fontScale, const int thickness, const cv::Scalar& color)
{
    int baseline = 0;
    const cv::Size textSize =
        cv::getTextSize(text, cv::FONT_HERSHEY_SIMPLEX, fontScale, thickness, &baseline);

    int x = box.x;
    int y = box.y - 10;
    if (y - textSize.height < 0) {
        // 上方空间不足：画在框内顶部
        y = box.y + textSize.height + 6;
    }

    // 贴边（左右/底部）时同样夹取，避免文字被裁掉
    x = std::clamp(x, 0, std::max(0, img.cols - textSize.width - 1));
    const int minY = textSize.height;
    const int maxY = std::max(minY, img.rows - baseline - 1);
    y = std::clamp(y, minY, maxY);

    cv::putText(img, text, cv::Point(x, y),
                cv::FONT_HERSHEY_SIMPLEX, fontScale, color, thickness);
}

// 按比例生成四边排除条带（left/right/top/bottom），供随机点击避开按钮边框。
// 右侧/下侧条带直接延伸到框边缘，+1 补偿整型截断，避免最右/最下 1px 漏网
std::vector<cv::Rect> buildExcludeAreas(const cv::Rect& rect, const ClickExclude& exclude)
{
    std::vector<cv::Rect> excludeAreas;
    if (exclude.left > 0.0) {
        excludeAreas.push_back(vision::widthExcludeRect(rect, 0.0, exclude.left));
    }
    if (exclude.right > 0.0) {
        const int stripW = static_cast<int>(rect.width * exclude.right) + 1;
        excludeAreas.emplace_back(rect.x + rect.width - stripW, rect.y, stripW, rect.height);
    }
    if (exclude.top > 0.0) {
        excludeAreas.push_back(vision::heightExcludeRect(rect, 0.0, exclude.top));
    }
    if (exclude.bottom > 0.0) {
        const int stripH = static_cast<int>(rect.height * exclude.bottom) + 1;
        excludeAreas.emplace_back(rect.x, rect.y + rect.height - stripH, rect.width, stripH);
    }
    return excludeAreas;
}

// 随机点击点：不排除时全框随机；排除时避开四边条带（达到最大尝试次数时由 vision 侧回退中心点）
cv::Point randomClickPoint(const cv::Rect& rect, const ClickExclude& exclude)
{
    if (exclude.empty()) {
        return vision::randomPointInRect(rect);
    }
    return vision::randomPointInRectExcludeAreas(rect, buildExcludeAreas(rect, exclude));
}

// OCR box（4 角点）→ 全图坐标矩形：先除以 roiScale 还原裁剪图原始像素，再加 roiRect 偏移
cv::Rect ocrBoxToRect(const QJsonArray& box, const cv::Rect& roiRect, const double roiScale)
{
    if (box.size() != 4) {
        return {};
    }

    int minX = INT_MAX;
    int minY = INT_MAX;
    int maxX = INT_MIN;
    int maxY = INT_MIN;
    for (const QJsonValue& pointValue : box) {
        const QJsonArray point = pointValue.toArray();
        if (point.size() < 2) {
            continue;
        }
        const int x = static_cast<int>(point[0].toInt() / roiScale);
        const int y = static_cast<int>(point[1].toInt() / roiScale);
        minX = std::min(minX, x);
        minY = std::min(minY, y);
        maxX = std::max(maxX, x);
        maxY = std::max(maxY, y);
    }
    if (minX > maxX || minY > maxY) {
        return {};
    }
    return {minX + roiRect.x, minY + roiRect.y, maxX - minX, maxY - minY};
}

// RapidOCR 预处理白边宽度：裁剪模式增大以给检测网络更多边缘上下文，整图模式用较小值避免无谓开销
constexpr int OCR_PADDING_ROI = 200;
constexpr int OCR_PADDING_FULL = 50;

// 对裁剪图按开关组合做预处理，提高小字号/暗底文字的识别率。
// 返回处理后的图像；outScale 输出放大倍数（未放大时为 1.0）；
// outApplied 输出实际生效的处理步骤描述，用于日志排查（未开启或条件不满足的项不会记录）。
cv::Mat enhanceOcrRoiImage(const cv::Mat& roiImg, const ocr::Enhance enhance, double& outScale,
                           QStringList& outApplied)
{
    outScale = 1.0;
    outApplied.clear();
    // 深拷贝，避免后续原地处理污染截图原图（roiImg 是全图的视图）
    cv::Mat img = roiImg.clone();

    if (ocr::hasFlag(enhance, ocr::Enhance::Upscale)) {
        // 裁剪图最小边不足时等比放大，保证文字像素落入检测网络友好区间；
        // 放大倍率过大会导致插值失真反而识别不准，故设上限 MAX_OCR_SCALE。
        constexpr double MIN_OCR_SIDE = 320.0;
        constexpr double MAX_OCR_SCALE = 3.0;
        const double bySide = MIN_OCR_SIDE / std::min(img.cols, img.rows);
        const double scale = std::min(std::max(bySide, 1.0), MAX_OCR_SCALE);
        if (scale > 1.0) {
            outScale = scale;
            cv::Mat scaledImg;
            cv::resize(img, scaledImg, cv::Size(), scale, scale, cv::INTER_CUBIC);
            img = scaledImg;
            outApplied << QString("放大x%1(%2x%3)")
                              .arg(scale, 0, 'f', 2).arg(img.cols).arg(img.rows);
            if (scale >= MAX_OCR_SCALE) {
                outApplied << QStringLiteral("已达放大上限");
            }
        } else {
            outApplied << QStringLiteral("放大(尺寸已足够,跳过)");
        }
    }

    const bool toGray = ocr::hasFlag(enhance, ocr::Enhance::Grayscale)
                        || ocr::hasFlag(enhance, ocr::Enhance::Contrast)
                        || ocr::hasFlag(enhance, ocr::Enhance::AutoInvert);
    if (toGray && img.channels() > 1) {
        cv::Mat grayImg;
        cv::cvtColor(img, grayImg, cv::COLOR_BGR2GRAY);
        img = grayImg;
        outApplied << QStringLiteral("灰度");
    }

    if (ocr::hasFlag(enhance, ocr::Enhance::Contrast)) {
        // CLAHE 只支持单通道，上面已确保转灰度
        const cv::Ptr<cv::CLAHE> clahe = cv::createCLAHE(2.0, cv::Size(8, 8));
        cv::Mat equalizedImg;
        clahe->apply(img, equalizedImg);
        img = equalizedImg;
        outApplied << QStringLiteral("CLAHE对比度");
    }

    if (ocr::hasFlag(enhance, ocr::Enhance::Sharpen)) {
        // USM：原图 - 高斯模糊，恢复插值放大后被抹平的笔画边缘
        cv::Mat blurred;
        cv::GaussianBlur(img, blurred, cv::Size(0, 0), 1.2);
        cv::addWeighted(img, 1.5, blurred, -0.5, 0, img);
        outApplied << QStringLiteral("USM锐化");
    }

    if (ocr::hasFlag(enhance, ocr::Enhance::AutoInvert)) {
        // 暗底亮字反色成白底黑字：均值低于中灰即判定为暗底
        const double meanValue = cv::mean(img)[0];
        if (meanValue < 110.0) {
            cv::bitwise_not(img, img);
            outApplied << QString("反色(均值%1)").arg(meanValue, 0, 'f', 1);
        } else {
            outApplied << QString("反色(亮底均值%1,跳过)").arg(meanValue, 0, 'f', 1);
        }
    }

    if (outApplied.isEmpty()) {
        outApplied << QStringLiteral("无");
    }
    return img;
}

// 识别整张图片时按开关做逐像素增强，返回送入 OCR 的图像。
// 未开启任何逐像素项时返回空 Mat，调用方直接用原始截图（不改变旧行为）。
// 整图不做放大：截图本身尺寸足够，放大只会拖慢识别且无收益。
cv::Mat prepareFullImageForOcr(const cv::Mat& winImg, const ocr::Enhance enhance)
{
    const ocr::Enhance pixelEnhance = enhance & ocr::PixelEnhanceMask;
    if (pixelEnhance == ocr::Enhance::None) {
        return cv::Mat();
    }

    double ignoredScale = 1.0;
    QStringList applied;
    const cv::Mat ocrImg = enhanceOcrRoiImage(winImg, pixelEnhance, ignoredScale, applied);

    qDebug() << QString("OCR识别整张图片: 像素(%1x%2) 增强[%3]")
                    .arg(winImg.cols).arg(winImg.rows)
                    .arg(applied.join(" + "));
    return ocrImg;
}

// 按百分比(0~100)计算 OCR 识别区域并生成送入 OCR 的图像（进程内推理，不落盘）。
// 返回换算回全图坐标所需的 roiRect（未裁剪时为整张图，原点为 0）。
// outOcrImg 输出送入 OCR 的图像：裁剪模式下为增强后的裁剪图；
// 整图模式下为增强后的整图；无任何处理时为空 Mat，调用方直接用原始截图。
// outScale 输出裁剪图送入 OCR 前的放大倍数（坐标还原需除以该值）；未裁剪时为 1.0。
// outCropped 输出是否真的裁剪了（决定 padding 与坐标偏移），整图增强时为 false。
// enhance 为预处理开关组合：裁剪模式下全部项生效；识别整图时只应用逐像素项（不放大）。
cv::Rect computeOcrRoi(const cv::Mat& winImg, const QRectF& roiPercent,
                       double& outScale, bool& outCropped, const ocr::Enhance enhance,
                       cv::Mat& outOcrImg)
{
    outOcrImg = cv::Mat();
    outScale = 1.0;
    outCropped = false;

    // 识别底图画幅：跨分辨率排查时用来对比两端「实际识别的是多大、什么比例的图」。
    // 只在尺寸变化时记一条，避免每轮识别都刷屏。
    {
        thread_local cv::Size t_lastOcrBaseSize;
        if (winImg.size() != t_lastOcrBaseSize) {
            t_lastOcrBaseSize = winImg.size();
            const double aspect = winImg.rows > 0
                                      ? static_cast<double>(winImg.cols) / winImg.rows
                                      : 0.0;
            Logger::log(QString("[OCR画幅] 识别底图 %1x%2（比例 %3）")
                            .arg(winImg.cols)
                            .arg(winImg.rows)
                            .arg(QString::number(aspect, 'f', 4)));
        }
    }

    const cv::Rect fullRect(0, 0, winImg.cols, winImg.rows);
    if (roiPercent.width() <= 0.0 || roiPercent.height() <= 0.0) {
        outOcrImg = prepareFullImageForOcr(winImg, enhance);
        return fullRect;
    }

    const int x = static_cast<int>(std::round(winImg.cols * roiPercent.x() / 100.0));
    const int y = static_cast<int>(std::round(winImg.rows * roiPercent.y() / 100.0));
    const int w = static_cast<int>(std::round(winImg.cols * roiPercent.width() / 100.0));
    const int h = static_cast<int>(std::round(winImg.rows * roiPercent.height() / 100.0));
    const cv::Rect roiRect = cv::Rect(x, y, w, h) & fullRect;

    if (roiRect.width <= 0 || roiRect.height <= 0) {
        Logger::log(QString("OCR识别区域无效: (%1%%,%2%%,%3%%,%4%%)，改为识别整张图片")
                        .arg(roiPercent.x()).arg(roiPercent.y())
                        .arg(roiPercent.width()).arg(roiPercent.height()));
        outOcrImg = prepareFullImageForOcr(winImg, enhance);
        return fullRect;
    }
    if (roiRect == fullRect) {
        // 区域即整张图，无需裁剪，但仍按开关做逐像素增强
        outOcrImg = prepareFullImageForOcr(winImg, enhance);
        return fullRect;
    }

    outCropped = true;
    QStringList applied;
    outOcrImg = enhanceOcrRoiImage(winImg(roiRect), enhance, outScale, applied);
    qDebug() << QString("OCR识别区域: 百分比(%1%,%2%,%3%,%4%) -> 像素(%5,%6,%7x%8) 增强[%9]")
                    .arg(roiPercent.x()).arg(roiPercent.y())
                    .arg(roiPercent.width()).arg(roiPercent.height())
                    .arg(roiRect.x).arg(roiRect.y)
                    .arg(roiRect.width).arg(roiRect.height)
                    .arg(applied.join(" + "));
    return roiRect;
}

} // namespace

namespace {

// 进程级「最近一张结果图」：worker 线程的实例是线程局部的，
// UI 线程调用 instance() 拿到的是另一个对象，缓存互相看不到。
// 内存回显需要跨线程兜底，这里单独存一份。
QMutex& resultCacheMutex()
{
    static QMutex mutex;
    return mutex;
}

cv::Mat& resultCache()
{
    static cv::Mat image;
    return image;
}

} // namespace

ScriptActions& ScriptActions::instance()
{
    // 每线程一份，且刻意不析构：thread_local 对象在线程结束时销毁，
    // 若线程晚于 QCoreApplication 退出，QObject 析构会打印告警甚至访问已销毁的
    // 元对象系统。任务线程数量有限（一个会话一个），这点常驻开销可以接受。
    thread_local ScriptActions* instance = new ScriptActions();
    return *instance;
}

void ScriptActions::setShowImageCallback(ShowImageCallback callback)
{
    m_showImageCallback = std::move(callback);
}

void ScriptActions::processAndShowImage(const QString& imagePath)
{
    qDebug() << imagePath;

    // 任务线程里没有 UI 连接，走注入的回调；
    // 编辑器里手动测试步骤（UI 线程）没有回调，退回信号槽的直连行为
    if (m_showImageCallback) {
        m_showImageCallback(imagePath, cv::Mat());
        return;
    }
    emit requestShowImage(imagePath, cv::Mat());
}

const QString& ScriptActions::memoryResultKey()
{
    // 内存回显的伪路径标识，磁盘上不会存在同名文件，避免与真实路径冲突
    static const QString key = QStringLiteral("memory://debug_match_result");
    return key;
}

cv::Mat ScriptActions::memoryResultImage() const
{
    if (m_memoryResultImage.empty()) {
        return cv::Mat();
    }
    return m_memoryResultImage.clone();
}

void ScriptActions::releaseMemoryResult()
{
    m_memoryResultImage.release();
}

cv::Mat ScriptActions::lastResultImage()
{
    QMutexLocker locker(&resultCacheMutex());
    return resultCache().empty() ? cv::Mat() : resultCache().clone();
}

QString ScriptActions::saveResultAndShow(const cv::Mat& resultImg)
{
    // 结果图按当前实例区分：多会话并发时，固定文件名会让两个标签页互相覆盖，
    // 界面读到的可能是另一个实例的画面
    const QString savePath =
        AppPaths::instance().matchResultPathFor(GameWindow::instance().currentPid());
    if (SETTING_CONFIG.getPersistScreenshot()) {
        if (vision::imwriteQt(savePath, resultImg)) {
            processAndShowImage(savePath);
            return savePath;
        }
        // 写盘失败（目录无法创建/文件被占用等）时回退内存回显，保证 UI 回显不断
        Logger::log(QString("结果图写入失败: %1，回退为内存回显").arg(savePath));
    }

    if (resultImg.empty()) {
        // 截图失败时上游可能传空图：这时候回显只会得到一条「memory:// 无法加载」，
        // 直接跳过，不打扰界面。
        return QString();
    }

    // 关闭持久化：结果图只存内存，回显走内存 key，省去每次识别的磁盘读写。
    // 图像必须随回调一起送出：worker 线程的实例与 UI 线程的 instance() 不是同一个对象，
    // UI 侧再调 memoryResultImage() 只会拿到空图。
    m_memoryResultImage = resultImg.clone();
    {
        QMutexLocker locker(&resultCacheMutex());
        resultCache() = m_memoryResultImage; // 浅拷贝，与线程局部缓存共享同一块数据
    }
    qDebug() << QString("[回显] 内存回显 结果图=%1x%2 callback=%3")
                    .arg(m_memoryResultImage.cols).arg(m_memoryResultImage.rows)
                    .arg(m_showImageCallback ? 1 : 0);
    if (m_showImageCallback) {
        m_showImageCallback(memoryResultKey(), m_memoryResultImage);
    } else {
        // 同线程场景也必须把图带上：UI 再调 instance() 拿到的是空缓存
        emit requestShowImage(memoryResultKey(), m_memoryResultImage);
    }
    return memoryResultKey();
}

QString ScriptActions::opencvRecognizesAndClickByBase64(const QString& base64, const double threshold,
                                                        const bool randomClick, const bool colorCheck,
                                                        const cv::Size& captureSize, const ClickExclude& exclude,
                                                        const bool skipCollaborationGuard)
{
    if (base64.isEmpty()) {
        Logger::log(QStringLiteral("内联模板图为空，判为失败"));
        return QString();
    }

    // 落盘成内容哈希命名的真实文件（而非 QTemporaryFile：固定文件名在多线程
    // 并发时会互相覆盖，且作用域结束即删除，模板缓存永远命中不了）
    const QString templatePath =
        vision::materializeInlineImage(base64, AppPaths::instance().screenshotPath());
    if (templatePath.isEmpty()) {
        // 返回空（而非错误字符串）：上层用 isNull() 判定成功与否，
        // 错误串会被当成结果图路径回显
        Logger::log(QStringLiteral("内联模板图解码失败: %1")
                        .arg(vision::elideForLog(base64, 48)));
        return QString();
    }

    // 若提供了模板截取分辨率，写入侧载文件供 findTemplate 使用
    if (captureSize.width > 0 && captureSize.height > 0) {
        vision::saveTemplateCaptureSize(templatePath, captureSize);
    }

    return opencvRecognizesAndClick(templatePath, threshold, randomClick, colorCheck, exclude,
                                    skipCollaborationGuard);
}

QString ScriptActions::opencvRecognizesAndClick(const QString& templPath, const double threshold, const bool randomClick,
                                                const bool colorCheck, const ClickExclude& exclude,
                                                const bool skipCollaborationGuard)
{
    // 旧配置可能把内联图存成裸 base64（无 data: 前缀）。运行期直接走内存解码，
    // 绝不把它当路径交给 QFileInfo —— 那是 0xC0000005 的来源。
    if (vision::looksLikeInlineImage(templPath)) {
        return opencvRecognizesAndClickByBase64(templPath, threshold, randomClick, colorCheck,
                                                cv::Size(), exclude, skipCollaborationGuard);
    }

    QString result = opencvRecognizesAndClickImpl(templPath, threshold, randomClick, colorCheck, exclude);
    if (result.isEmpty() && m_collaborationGuardEnabled && !skipCollaborationGuard && cancelCollaborationPopup())
    {
        // 协作弹窗已取消，重试一次识别点击
        result = opencvRecognizesAndClickImpl(templPath, threshold, randomClick, colorCheck, exclude);
    }
    return result;
}

QString ScriptActions::opencvRecognizesAndClickImpl(const QString& templPath, const double threshold, const bool randomClick,
                                                    const bool colorCheck, const ClickExclude& exclude)
{
    cv::Mat winImg = capture::captureGameWindow();
    if (winImg.empty())
    {
        return nullptr;
    }

    //加载模板文件（同时提取 Alpha 掩码，透明区域不参与匹配）
    QString tempSavePath = resolveTemplatePath(templPath, AppPaths::instance().screenshotPath());
    if (tempSavePath.isEmpty()) {
        // resolveTemplatePath 已在内部记录拒绝原因（非法路径 / 内联图落盘失败）
        return nullptr;
    }
    bool templateCacheHit = false;
    const auto templWithMask = loadTemplateWithMask(tempSavePath, templateCacheHit);
    if (templWithMask.gray.empty()) {
        Logger::log("模板图片加载失败: " + tempSavePath);
        return nullptr;
    }
    if (!templateCacheHit) {
        qDebug() << ("已加载模板图片: " + tempSavePath +
                    (templWithMask.mask.empty() ? "" : " (含透明掩码)"));
    }
    const cv::Mat& templ = templWithMask.gray;
    const cv::Mat& templMask = templWithMask.mask;

    // 读取模板截取时的游戏窗口分辨率（侧载 JSON），若存在则按该分辨率归一化截图
    const cv::Size templCaptureSize = vision::loadTemplateCaptureSize(tempSavePath);
    if (templCaptureSize.width > 0 && templCaptureSize.height > 0) {
        qDebug() << QString("使用模板截取分辨率: %1x%2").arg(templCaptureSize.width).arg(templCaptureSize.height);
    }

    // 加载彩色模板用于 HSV 颜色校验（灰度匹配无法区分同形状不同色的模板）
    // 仅在 colorCheck 开启时加载与校验
    cv::Mat templColor;
    if (colorCheck) {
        bool colorCacheHit = false;
        templColor = loadTemplateColor(tempSavePath, colorCacheHit);
    }

    // 在窗口图像中查找模板（返回基准坐标系下的矩形 + ScaleInfo）
    Logger::log(QString("OpenCV识图 模板: %1  截图: %2x%3  阈值: %4")
                .arg(tempSavePath).arg(winImg.cols).arg(winImg.rows).arg(threshold, 0, 'f', 2));
    double score = 0.0;
    cv::Rect matchRectBase;
    vision::ScaleInfo scaleInfo;
    bool found = vision::findTemplate(winImg, templ, matchRectBase, score, threshold,
                                      &scaleInfo, templMask, templCaptureSize);

    if (!found) {
        Logger::log(QString("未找到匹配区域! score=%1").arg(score));
        return nullptr;
    }

    // 基准坐标 -> DX11 原始捕获坐标，用于绘制结果图、HSV 校验和点击
    cv::Rect matchRect = vision::convertNormalizedRectToCapture(matchRectBase, scaleInfo);

    // HSV 颜色校验：形状匹配高分但颜色不符(同形状不同色模板)则判为未找到
    if (colorCheck && !vision::verifyHsvColorMatch(winImg, templColor, matchRect,
                                                   SETTING_CONFIG.getOpencvColorHueTol(),
                                                   SETTING_CONFIG.getOpencvColorSatTol(),
                                                   SETTING_CONFIG.getOpencvColorValTol())) {
        Logger::log(QString("形状匹配 score=%1 但 HSV 颜色校验不通过，判为未找到").arg(score));
        return nullptr;
    }

    // 随机点击点：按 exclude 比例避开四边边框条带
    const cv::Point clickPt = randomClick
        ? randomClickPoint(matchRect, exclude)
        : cv::Point(matchRect.x + matchRect.width / 2,
                    matchRect.y + matchRect.height / 2);

    // 记录点击点在匹配框内的相对位置（百分比），用于验证边框排除是否生效
    qDebug() << QString("OpenCV点击点相对匹配框: x=%1%% y=%2%%")
                .arg(matchRect.width > 0 ? (clickPt.x - matchRect.x) * 100 / matchRect.width : 0)
                .arg(matchRect.height > 0 ? (clickPt.y - matchRect.y) * 100 / matchRect.height : 0);

    // clickPt 为截图坐标系坐标，由 GameWindow::mapCapturePointToClient 负责
    // 截图坐标 -> 客户区坐标 的换算（基于实际捕获尺寸与客户区尺寸比例），
    // 此处不应再除以 DPI 缩放因子，否则在 4k 等高 DPI 屏幕上会二次缩放，
    // 导致点击点偏移到 ROI 框左上方。

    // 保存带识别框和点击位置的图片
    cv::Mat resultImg = winImg.clone();
    cv::rectangle(resultImg, matchRect, cv::Scalar(0, 255, 0), 2);
    drawClickMarker(resultImg, clickPt);

    GameWindow::instance().clickInWindow(clickPt,
        QString("OpenCV模板 %1 (%2,%3)")
            .arg(QFileInfo(tempSavePath).fileName())
            .arg(clickPt.x).arg(clickPt.y));

    return saveResultAndShow(resultImg);
}

std::vector<OpenCvMatch> ScriptActions::opencvFindAll(const QString& templPath, const double threshold, const bool colorCheck)
{
    std::vector<OpenCvMatch> results;

    cv::Mat winImg = capture::captureGameWindow();
    if (winImg.empty()) {
        Logger::log(QString("opencvFindAll: 截图失败"));
        return results;
    }

    // 加载模板（灰度 + Alpha 掩码）
    QString tempSavePath = resolveTemplatePath(templPath, AppPaths::instance().screenshotPath());
    if (tempSavePath.isEmpty()) {
        Logger::log(QStringLiteral("opencvFindAll: 模板路径非法或内联图落盘失败"));
        saveResultAndShow(winImg);
        return results;
    }
    bool templateCacheHit = false;
    const auto templWithMask = loadTemplateWithMask(tempSavePath, templateCacheHit);
    if (templWithMask.gray.empty()) {
        Logger::log("opencvFindAll: 模板图片加载失败: " + tempSavePath);
        // 没有模板也回显当前画面，保证等待循环里的缩略图仍在更新
        saveResultAndShow(winImg);
        return results;
    }
    if (!templateCacheHit) {
        qDebug() << ("opencvFindAll: 已加载模板图片: " + tempSavePath +
                    (templWithMask.mask.empty() ? "" : " (含透明掩码)"));
    }
    const cv::Mat& templ = templWithMask.gray;
    const cv::Mat& templMask = templWithMask.mask;

    // 模板截取分辨率侧载
    const cv::Size templCaptureSize = vision::loadTemplateCaptureSize(tempSavePath);
    if (templCaptureSize.width > 0 && templCaptureSize.height > 0) {
        qDebug() << QString("opencvFindAll: 使用模板截取分辨率: %1x%2")
                    .arg(templCaptureSize.width).arg(templCaptureSize.height);
    }

    // 多目标匹配
    Logger::log(QString("opencvFindAll 模板: %1  截图: %2x%3  阈值: %4")
                .arg(tempSavePath).arg(winImg.cols).arg(winImg.rows).arg(threshold, 0, 'f', 2));

    std::vector<vision::TemplateMatch> matches;
    vision::ScaleInfo scaleInfo;
    bool found = vision::findTemplateAll(winImg, templ, matches, threshold,
                                         &scaleInfo, templMask, templCaptureSize);

    if (!found || matches.empty()) {
        Logger::log(QString("opencvFindAll: 未找到匹配区域"));
        // 仍然回显截图，让用户看到当前画面
        saveResultAndShow(winImg);
        return results;
    }

    // 加载彩色模板用于 HSV 颜色校验
    cv::Mat templColor;
    if (colorCheck) {
        bool colorCacheHit = false;
        templColor = loadTemplateColor(tempSavePath, colorCacheHit);
    }

    // 基准坐标 -> DX11 原始捕获坐标，并做 HSV 颜色校验
    cv::Mat resultImg = winImg.clone();

    for (const auto& m : matches) {
        cv::Rect matchRect = vision::convertNormalizedRectToCapture(m.rect, scaleInfo);

        // HSV 颜色校验：不通过则跳过该匹配
        if (colorCheck && !vision::verifyHsvColorMatch(winImg, templColor, matchRect,
                                                       SETTING_CONFIG.getOpencvColorHueTol(),
                                                       SETTING_CONFIG.getOpencvColorSatTol(),
                                                       SETTING_CONFIG.getOpencvColorValTol())) {
            qDebug() << QString("opencvFindAll: score=%1 但 HSV 颜色校验不通过，跳过").arg(m.score, 0, 'f', 2);
            continue;
        }

        cv::Point center(matchRect.x + matchRect.width / 2,
                         matchRect.y + matchRect.height / 2);
        results.push_back(OpenCvMatch{matchRect, m.score, center});

        // 在结果图上绘制 ROI 框 + 分数标签
        cv::rectangle(resultImg, matchRect, cv::Scalar(0, 255, 0), 2);
        drawLabelNearBox(resultImg, matchRect,
                         QString::number(m.score, 'f', 2).toStdString(),
                         0.6, 2, cv::Scalar(0, 255, 0));
    }

    Logger::log(QString("opencvFindAll: 共识别到 %1 个目标").arg(results.size()));

    // 保存并回显结果图（不点击）
    saveResultAndShow(resultImg);

    return results;
}

bool ScriptActions::opencvContains(const QString& templPath, const double threshold, const bool colorCheck)
{
    return !opencvFindAll(templPath, threshold, colorCheck).empty();
}

QJsonArray ScriptActions::ocrRecognizes(const QRectF& roiPercent, const ocr::Enhance enhance,
                                        const double minScore)
{
    cv::Mat winImg = capture::captureGameWindow();

    if (winImg.empty())
    {
        return QJsonArray();
    }

    cv::Mat ocrImg;
    double roiScale = 1.0;
    bool cropped = false;
    const cv::Rect roiRect = computeOcrRoi(winImg, roiPercent, roiScale, cropped, enhance, ocrImg);
    if (ocrImg.empty()) {
        ocrImg = winImg; // 无裁剪无增强：直接识别原始截图
    }

    // 裁剪模式增大 padding，给检测网络更多边缘上下文
    QJsonObject result = vision::runRapidOCR(ocrImg, cropped ? OCR_PADDING_ROI : OCR_PADDING_FULL);
    QJsonArray dataArray = result["data"].toArray();

    if (cropped) {
        for (int i = 0; i < dataArray.size(); ++i) {
            QJsonObject item = dataArray[i].toObject();
            QJsonArray box = item["box"].toArray();
            if (box.size() != 4) {
                continue;
            }

            QJsonArray adjustedBox;
            for (const QJsonValue& pointValue : box) {
                QJsonArray point = pointValue.toArray();
                if (point.size() < 2) {
                    adjustedBox.append(pointValue);
                    continue;
                }

                QJsonArray adjustedPoint;
                // OCR 坐标基于放大后的裁剪图，先除以 roiScale 还原裁剪图原始像素，再加 roiRect 偏移
                adjustedPoint.append(static_cast<int>(point[0].toInt() / roiScale) + roiRect.x);
                adjustedPoint.append(static_cast<int>(point[1].toInt() / roiScale) + roiRect.y);
                for (int j = 2; j < point.size(); ++j) {
                    adjustedPoint.append(point[j]);
                }
                adjustedBox.append(adjustedPoint);
            }

            item["box"] = adjustedBox;
            dataArray[i] = item;
        }
    }

    // 置信度过滤：低于阈值的整条结果丢弃。
    // 必须在坐标映射之后做——映射是对下标就地改写，先过滤会让映射错位。
    // minScore <= 0 表示不填阈值，返回全部结果（保持原有行为）。
    if (minScore > 0.0) {
        QJsonArray filtered;
        for (const QJsonValue& value : dataArray) {
            const QJsonObject item = value.toObject();
            if (item["score"].toDouble() >= minScore) {
                filtered.append(item);
            }
        }

        if (filtered.size() != dataArray.size()) {
            qDebug() << QStringLiteral("[OCR] 按阈值 %1 过滤掉 %2 条低分结果")
                            .arg(minScore)
                            .arg(dataArray.size() - filtered.size());
        }
        dataArray = filtered;
    }

    return dataArray;
}

QString ScriptActions::ocrClickMatchedItem(const cv::Mat& winImg, const QJsonObject& item, const cv::Rect& roiRect,
                                           const bool useRoi, const double roiScale,
                                           const bool randomClick, const ClickExclude& exclude)
{
    const cv::Rect matchRect = ocrBoxToRect(item["box"].toArray(), roiRect, roiScale);
    if (matchRect.width <= 0 || matchRect.height <= 0) {
        qWarning() << "OCR box 数据无效，跳过点击:" << item;
        return QString();
    }

    // 随机点击点：按 exclude 比例避开文字边框，避免点到描边/高光等无效区域
    const cv::Point clickPt = randomClick
        ? randomClickPoint(matchRect, exclude)
        : cv::Point(matchRect.x + matchRect.width / 2,
                    matchRect.y + matchRect.height / 2);

    // 保存带识别框和点击位置的图片
    cv::Mat resultImg = winImg.clone();
    if (useRoi) {
        cv::rectangle(resultImg, roiRect, cv::Scalar(255, 128, 0), 2);
    }
    cv::rectangle(resultImg, matchRect, cv::Scalar(0, 255, 0), 2);
    drawClickMarker(resultImg, clickPt);

    GameWindow::instance().clickInWindow(clickPt,
        QString("OCR文字 %1 (%2,%3)")
            .arg(item["text"].toString())
            .arg(clickPt.x).arg(clickPt.y));
    return saveResultAndShow(resultImg);
}

QString ScriptActions::ocrRecognizesAndClick(const QString& ocrText, const double threshold, const bool randomClick,
                                             const QRectF& roiPercent, const ocr::Enhance enhance,
                                             const bool skipCollaborationGuard)
{
    QString result = ocrRecognizesAndClickImpl(ocrText, threshold, randomClick, roiPercent, enhance);
    if (result.isEmpty() && m_collaborationGuardEnabled && !skipCollaborationGuard && cancelCollaborationPopup())
    {
        // 协作弹窗已取消，重试一次识别点击
        result = ocrRecognizesAndClickImpl(ocrText, threshold, randomClick, roiPercent, enhance);
    }
    return result;
}

QString ScriptActions::ocrRecognizesAndClickImpl(const QString& ocrText, const double threshold, const bool randomClick,
                                                 const QRectF& roiPercent, const ocr::Enhance enhance)
{
    cv::Mat winImg = capture::captureGameWindow();
    bool hasOcrText = false;

    if (winImg.empty())
    {
        return nullptr;
    }

    cv::Mat ocrImg;
    double roiScale = 1.0;
    bool cropped = false;
    const cv::Rect roiRect = computeOcrRoi(winImg, roiPercent, roiScale, cropped, enhance, ocrImg);
    if (ocrImg.empty()) {
        ocrImg = winImg; // 无裁剪无增强：直接识别原始截图
    }

    // 裁剪模式增大 padding，给检测网络更多边缘上下文
    QJsonObject result = vision::runRapidOCR(ocrImg, cropped ? OCR_PADDING_ROI : OCR_PADDING_FULL);
    QString savePath;

    if (!result.isEmpty()) {
        QJsonArray dataArray = result["data"].toArray();

        for (int i = 0; i < dataArray.size(); ++i) {
            QJsonObject item = dataArray[i].toObject();
            QString text = item["text"].toString();
            double score = item["score"].toDouble();

            if (comparesEqual(text,ocrText))
            {
                hasOcrText = true;
                if (score >= threshold)
                {
                    savePath = ocrClickMatchedItem(winImg, item, roiRect, cropped, roiScale, randomClick);
                    if (!savePath.isEmpty()) {
                        break;
                    }
                }else
                {
                    qDebug() << QString("[OCR] 已识别到:" + text + " 但分数过低");
                }
            }
        }

        if (!hasOcrText)
        {
            Logger::log(QString("[OCR] 未识别到文字：" + ocrText));
            qDebug() << result;
        }
    }

    return savePath;
}

QString ScriptActions::ocrRecognizesAndClickContains(const QString& ocrText, const double threshold, const bool randomClick,
                                                     const QRectF& roiPercent, const ocr::Enhance enhance,
                                                     const bool skipCollaborationGuard)
{
    QString result = ocrRecognizesAndClickContainsImpl(ocrText, threshold, randomClick, roiPercent, enhance);
    if (result.isEmpty() && m_collaborationGuardEnabled && !skipCollaborationGuard && cancelCollaborationPopup())
    {
        // 协作弹窗已取消，重试一次识别点击
        result = ocrRecognizesAndClickContainsImpl(ocrText, threshold, randomClick, roiPercent, enhance);
    }
    return result;
}

QString ScriptActions::ocrRecognizesAndClickContainsImpl(const QString& ocrText, const double threshold, const bool randomClick,
                                                         const QRectF& roiPercent, const ocr::Enhance enhance)
{
    const QString keyword = ocrText.trimmed();
    if (keyword.isEmpty())
    {
        // 空关键字会命中任意文字，直接判为未识别，避免误点第一个识别结果
        return QString();
    }

    cv::Mat winImg = capture::captureGameWindow();
    bool hasOcrText = false;

    if (winImg.empty())
    {
        return QString();
    }

    cv::Mat ocrImg;
    double roiScale = 1.0;
    bool cropped = false;
    const cv::Rect roiRect = computeOcrRoi(winImg, roiPercent, roiScale, cropped, enhance, ocrImg);
    if (ocrImg.empty()) {
        ocrImg = winImg; // 无裁剪无增强：直接识别原始截图
    }

    // 裁剪模式增大 padding，给检测网络更多边缘上下文
    QJsonObject result = vision::runRapidOCR(ocrImg, cropped ? OCR_PADDING_ROI : OCR_PADDING_FULL);
    QString savePath;

    if (!result.isEmpty()) {
        QJsonArray dataArray = result["data"].toArray();

        for (int i = 0; i < dataArray.size(); ++i) {
            QJsonObject item = dataArray[i].toObject();
            QString text = item["text"].toString();
            double score = item["score"].toDouble();

            // 子串匹配：识别文字包含关键字即命中，不要求完全相等
            if (text.trimmed().contains(keyword, Qt::CaseInsensitive))
            {
                hasOcrText = true;
                if (score >= threshold)
                {
                    savePath = ocrClickMatchedItem(winImg, item, roiRect, cropped, roiScale, randomClick);
                    if (!savePath.isEmpty()) {
                        break;
                    }
                }else
                {
                    qDebug() << QString("[OCR] 已识别到:" + text + " 但分数过低");
                }
            }
        }

        if (!hasOcrText)
        {
            Logger::log(QString("[OCR] 未识别到文字：" + ocrText));
            qDebug() << result;
        }
    }

    return savePath;
}

QString ScriptActions::ocrRecognizesAndClickAny(const QStringList& ocrTexts, const double threshold,
                                                const bool randomClick, const QRectF& roiPercent,
                                                const ocr::Enhance enhance, const bool skipCollaborationGuard)
{
    QString result = ocrRecognizesAndClickAnyImpl(ocrTexts, threshold, randomClick, roiPercent, enhance);
    if (result.isEmpty() && m_collaborationGuardEnabled && !skipCollaborationGuard && cancelCollaborationPopup())
    {
        // 协作弹窗已取消，重试一次识别点击
        result = ocrRecognizesAndClickAnyImpl(ocrTexts, threshold, randomClick, roiPercent, enhance);
    }
    return result;
}

QString ScriptActions::ocrRecognizesAndClickAnyImpl(const QStringList& ocrTexts, const double threshold,
                                                    const bool randomClick, const QRectF& roiPercent,
                                                    const ocr::Enhance enhance)
{
    cv::Mat winImg = capture::captureGameWindow();

    if (winImg.empty())
    {
        return QString();
    }

    cv::Mat ocrImg;
    double roiScale = 1.0;
    bool cropped = false;
    const cv::Rect roiRect = computeOcrRoi(winImg, roiPercent, roiScale, cropped, enhance, ocrImg);
    if (ocrImg.empty()) {
        ocrImg = winImg; // 无裁剪无增强：直接识别原始截图
    }

    // 只做一次 OCR，多个文字按填入顺序作为优先级，命中首个即点击并返回命中的文字
    // 裁剪模式增大 padding，给检测网络更多边缘上下文
    QJsonObject result = vision::runRapidOCR(ocrImg, cropped ? OCR_PADDING_ROI : OCR_PADDING_FULL);
    if (result.isEmpty()) {
        return QString();
    }

    QJsonArray dataArray = result["data"].toArray();

    for (const QString& ocrText : ocrTexts) {
        for (int i = 0; i < dataArray.size(); ++i) {
            QJsonObject item = dataArray[i].toObject();
            if (!comparesEqual(item["text"].toString(), ocrText)) {
                continue;
            }
            if (item["score"].toDouble() < threshold) {
                qDebug() << QString("[OCR] 已识别到:" + item["text"].toString() + " 但分数过低");
                continue;
            }
            if (!ocrClickMatchedItem(winImg, item, roiRect, cropped, roiScale, randomClick).isEmpty()) {
                return ocrText;
            }
        }
    }

    Logger::log(QString("[OCR] 未识别到文字：" + ocrTexts.join("/")));
    qDebug() << result;
    return QString();
}

QString ScriptActions::ocrRecognizesAndClickNearestX(const QString& ocrText, const QString& anchorText,
                                                     const double threshold, const bool randomClick,
                                                     const QRectF& roiPercent, const ocr::Enhance enhance,
                                                     const ClickExclude& exclude,
                                                     const bool skipCollaborationGuard)
{
    QString result = ocrRecognizesAndClickNearestXImpl(ocrText, anchorText, threshold, randomClick,
                                                       roiPercent, enhance, exclude);
    if (result.isEmpty() && m_collaborationGuardEnabled && !skipCollaborationGuard && cancelCollaborationPopup())
    {
        // 协作弹窗已取消，重试一次识别点击
        result = ocrRecognizesAndClickNearestXImpl(ocrText, anchorText, threshold, randomClick,
                                                   roiPercent, enhance, exclude);
    }
    return result;
}

QString ScriptActions::ocrRecognizesAndClickNearestXImpl(const QString& ocrText, const QString& anchorText,
                                                         const double threshold, const bool randomClick,
                                                         const QRectF& roiPercent, const ocr::Enhance enhance,
                                                         const ClickExclude& exclude)
{
    cv::Mat winImg = capture::captureGameWindow();
    if (winImg.empty())
    {
        return QString();
    }

    cv::Mat ocrImg;
    double roiScale = 1.0;
    bool cropped = false;
    const cv::Rect roiRect = computeOcrRoi(winImg, roiPercent, roiScale, cropped, enhance, ocrImg);
    if (ocrImg.empty()) {
        ocrImg = winImg; // 无裁剪无增强：直接识别原始截图
    }

    // 只做一次 OCR：先定位锚点文字（如卡片标题），再挑水平最近的候选文字点击
    // 裁剪模式增大 padding，给检测网络更多边缘上下文
    const QJsonObject result = vision::runRapidOCR(ocrImg, cropped ? OCR_PADDING_ROI : OCR_PADDING_FULL);
    if (result.isEmpty()) {
        Logger::log(QString("[OCR] 未识别到文字：") + anchorText + "/" + ocrText);
        return QString();
    }

    const QJsonArray dataArray = result["data"].toArray();

    // 1. 定位锚点文字的水平中心
    bool hasAnchor = false;
    double anchorCenterX = 0.0;
    for (const QJsonValue& val : dataArray) {
        const QJsonObject item = val.toObject();
        if (!comparesEqual(item["text"].toString(), anchorText) || item["score"].toDouble() < threshold) {
            continue;
        }
        const cv::Rect rect = ocrBoxToRect(item["box"].toArray(), roiRect, roiScale);
        if (rect.width <= 0 || rect.height <= 0) {
            continue;
        }
        anchorCenterX = rect.x + rect.width / 2.0;
        hasAnchor = true;
        break;
    }
    if (!hasAnchor) {
        Logger::log(QString("[OCR] 未识别到锚点文字：") + anchorText);
        qDebug() << result;
        return QString();
    }

    // 2. 在候选文字中取水平中心与锚点偏差最小的一项
    QJsonObject bestItem;
    double bestCenterX = 0.0;
    double minDx = std::numeric_limits<double>::max();
    for (const QJsonValue& val : dataArray) {
        const QJsonObject item = val.toObject();
        if (!comparesEqual(item["text"].toString(), ocrText) || item["score"].toDouble() < threshold) {
            continue;
        }
        const cv::Rect rect = ocrBoxToRect(item["box"].toArray(), roiRect, roiScale);
        if (rect.width <= 0 || rect.height <= 0) {
            continue;
        }
        const double centerX = rect.x + rect.width / 2.0;
        const double dx = std::abs(centerX - anchorCenterX);
        if (dx < minDx) {
            minDx = dx;
            bestCenterX = centerX;
            bestItem = item;
        }
    }
    if (bestItem.isEmpty()) {
        Logger::log(QString("[OCR] 未识别到候选文字：") + ocrText);
        qDebug() << result;
        return QString();
    }

    Logger::log(QString("[OCR] 就近点击 %1：锚点%2 中心x=%3，候选中心x=%4，偏差=%5")
                .arg(ocrText, anchorText)
                .arg(anchorCenterX, 0, 'f', 1)
                .arg(bestCenterX, 0, 'f', 1)
                .arg(minDx, 0, 'f', 1));
    return ocrClickMatchedItem(winImg, bestItem, roiRect, cropped, roiScale, randomClick, exclude);
}

bool ScriptActions::ocrContainsText(const QString& ocrText, const double threshold,
                                    const QRectF& roiPercent, const ocr::Enhance enhance)
{
    // 完全匹配下空目标串只会命中 OCR 识别出的空文本，无意义，直接判为未命中
    if (ocrText.isEmpty()) {
        Logger::log(QString("[OCR] 目标文字为空，直接判为未命中"));
        return false;
    }

    cv::Mat winImg = capture::captureGameWindow();
    if (winImg.empty())
    {
        return false;
    }

    // 与其他 Contains 检测保持一致：纯检测也回显本次截图，
    // 避免等待循环里界面缩略图长时间停在旧画面
    saveResultAndShow(winImg);

    cv::Mat ocrImg;
    double ignoredScale = 1.0;
    bool cropped = false;
    // 纯检测不点击，无需坐标还原，roiRect/roiScale 仅占位传参
    const cv::Rect ignoredRoi = computeOcrRoi(winImg, roiPercent, ignoredScale, cropped, enhance, ocrImg);
    Q_UNUSED(ignoredRoi)
    Q_UNUSED(ignoredScale)
    if (ocrImg.empty()) {
        ocrImg = winImg; // 无裁剪无增强：直接识别原始截图
    }

    // 只做一次 OCR，存在「与目标文字完全相等(==)且分数达标」的条目即返回 true
    const QJsonObject result = vision::runRapidOCR(ocrImg, cropped ? OCR_PADDING_ROI : OCR_PADDING_FULL);
    if (result.isEmpty()) {
        return false;
    }

    const QJsonArray dataArray = result["data"].toArray();
    for (int i = 0; i < dataArray.size(); ++i) {
        const QJsonObject item = dataArray[i].toObject();
        if (item["text"].toString() != ocrText) {
            continue;
        }
        if (item["score"].toDouble() < threshold) {
            Logger::log(QString("[OCR] 已识别到:" + ocrText + " 但分数过低"));
            return false;
        }
        return true;
    }

    Logger::log(QString("[OCR] 未识别到文字：" + ocrText));
    return false;
}

bool ScriptActions::ocrContainsSubText(const QString& ocrText, const double threshold,
                                       const QRectF& roiPercent, const ocr::Enhance enhance)
{
    // 子串匹配下空目标串会命中任意文字，无意义，直接判为未命中
    const QString keyword = ocrText.trimmed();
    if (keyword.isEmpty()) {
        Logger::log(QString("[OCR] 目标文字为空，直接判为未命中"));
        return false;
    }

    cv::Mat winImg = capture::captureGameWindow();
    if (winImg.empty())
    {
        return false;
    }

    // 与其他 Contains 检测保持一致：纯检测也回显本次截图，
    // 避免等待循环里界面缩略图长时间停在旧画面
    saveResultAndShow(winImg);

    cv::Mat ocrImg;
    double ignoredScale = 1.0;
    bool cropped = false;
    // 纯检测不点击，无需坐标还原，roiRect/roiScale 仅占位传参
    const cv::Rect ignoredRoi = computeOcrRoi(winImg, roiPercent, ignoredScale, cropped, enhance, ocrImg);
    Q_UNUSED(ignoredRoi)
    Q_UNUSED(ignoredScale)
    if (ocrImg.empty()) {
        ocrImg = winImg; // 无裁剪无增强：直接识别原始截图
    }

    // 只做一次 OCR，存在「包含目标文字（子串匹配）且分数达标」的条目即返回 true
    const QJsonObject result = vision::runRapidOCR(ocrImg, cropped ? OCR_PADDING_ROI : OCR_PADDING_FULL);
    if (result.isEmpty()) {
        return false;
    }

    const QJsonArray dataArray = result["data"].toArray();
    for (int i = 0; i < dataArray.size(); ++i) {
        const QJsonObject item = dataArray[i].toObject();
        const QString text = item["text"].toString();
        // 子串匹配：识别文字包含关键字即命中，不要求完全相等
        if (!text.trimmed().contains(keyword, Qt::CaseInsensitive)) {
            continue;
        }
        if (item["score"].toDouble() < threshold) {
            Logger::log(QString("[OCR] 已识别到:" + text + " 但分数过低"));
            return false;
        }
        return true;
    }

    Logger::log(QString("[OCR] 未识别到文字：" + ocrText));
    return false;
}

QString ScriptActions::clickInRoi(const QRectF& roiPercent, const bool randomClick, const bool skipCollaborationGuard)
{
    // 协作弹窗守卫：ROI 点击无识别，被弹窗遮挡不会表现为识别失败，
    // 开关开启时改为点击前先扫协作弹窗（命中则点击取消并等待 1s，避免盲点落到弹窗上）；
    // skipCollaborationGuard=true 时本次点击跳过扫描
    if (m_collaborationGuardEnabled && !skipCollaborationGuard)
    {
        cancelCollaborationPopup();
    }

    cv::Mat winImg = capture::captureGameWindow();
    if (winImg.empty())
    {
        Logger::log(QString("clickInRoi: 截图失败"));
        return QString();
    }

    // 百分比 -> 像素，与 OCR 识别区域相同的换算方式，并裁剪到图片范围内
    const cv::Rect fullRect(0, 0, winImg.cols, winImg.rows);
    const int x = static_cast<int>(std::round(winImg.cols * roiPercent.x() / 100.0));
    const int y = static_cast<int>(std::round(winImg.rows * roiPercent.y() / 100.0));
    const int w = static_cast<int>(std::round(winImg.cols * roiPercent.width() / 100.0));
    const int h = static_cast<int>(std::round(winImg.rows * roiPercent.height() / 100.0));
    const cv::Rect roiRect = cv::Rect(x, y, w, h) & fullRect;

    if (roiRect.width <= 0 || roiRect.height <= 0) {
        Logger::log(QString("clickInRoi: 点击区域无效: 百分比(%1%%,%2%%,%3%%,%4%%)")
                        .arg(roiPercent.x()).arg(roiPercent.y())
                        .arg(roiPercent.width()).arg(roiPercent.height()));
        return QString();
    }

    cv::Point clickPt;
    if (randomClick) {
        clickPt = vision::randomPointInRect(roiRect);
    } else {
        clickPt = cv::Point(roiRect.x + roiRect.width / 2,
                            roiRect.y + roiRect.height / 2);
    }

    // 保存带区域框和点击标记的结果图
    cv::Mat resultImg = winImg.clone();
    cv::rectangle(resultImg, roiRect, cv::Scalar(0, 255, 0), 2);
    drawClickMarker(resultImg, clickPt);

    GameWindow::instance().clickInWindow(clickPt,
        QString("ROI区域(%1,%2,%3,%4)% 点击(%5,%6)")
            .arg(roiPercent.x()).arg(roiPercent.y())
            .arg(roiPercent.width()).arg(roiPercent.height())
            .arg(clickPt.x).arg(clickPt.y));
    return saveResultAndShow(resultImg);
}

QString ScriptActions::swipeBetweenPoints(const QPointF& fromPercent, const QPointF& toPercent,
                                          const QString& trajectoryType, const int durationMs,
                                          const bool skipCollaborationGuard)
{
    SwipeEndpoint from;
    from.mode = SwipeEndpoint::Mode::Point;
    from.pointPercent = fromPercent;
    SwipeEndpoint to;
    to.mode = SwipeEndpoint::Mode::Point;
    to.pointPercent = toPercent;
    return swipeBetweenEndpoints(from, to, trajectoryType, durationMs, skipCollaborationGuard);
}

QString ScriptActions::swipeBetweenPoints(const QRectF& fromRoiPercent, const QPointF& toPercent,
                                          const QString& trajectoryType, const int durationMs,
                                          const bool skipCollaborationGuard)
{
    SwipeEndpoint from;
    from.mode = SwipeEndpoint::Mode::Rect;
    from.rectPercent = fromRoiPercent;
    SwipeEndpoint to;
    to.mode = SwipeEndpoint::Mode::Point;
    to.pointPercent = toPercent;
    return swipeBetweenEndpoints(from, to, trajectoryType, durationMs, skipCollaborationGuard);
}

QString ScriptActions::swipeBetweenPoints(const QPointF& fromPercent, const QRectF& toRoiPercent,
                                          const QString& trajectoryType, const int durationMs,
                                          const bool skipCollaborationGuard)
{
    SwipeEndpoint from;
    from.mode = SwipeEndpoint::Mode::Point;
    from.pointPercent = fromPercent;
    SwipeEndpoint to;
    to.mode = SwipeEndpoint::Mode::Rect;
    to.rectPercent = toRoiPercent;
    return swipeBetweenEndpoints(from, to, trajectoryType, durationMs, skipCollaborationGuard);
}

QString ScriptActions::swipeBetweenPoints(const QRectF& fromRoiPercent, const QRectF& toRoiPercent,
                                          const QString& trajectoryType, const int durationMs,
                                          const bool skipCollaborationGuard)
{
    SwipeEndpoint from;
    from.mode = SwipeEndpoint::Mode::Rect;
    from.rectPercent = fromRoiPercent;
    SwipeEndpoint to;
    to.mode = SwipeEndpoint::Mode::Rect;
    to.rectPercent = toRoiPercent;
    return swipeBetweenEndpoints(from, to, trajectoryType, durationMs, skipCollaborationGuard);
}

SwipeEndpoint ScriptActions::swipeEndpointFromConfig(const QJsonObject& step, const QString& prefix)
{
    SwipeEndpoint ep;

    const QString mode = step.value(prefix + QStringLiteral("Mode")).toString().trimmed().toUpper();
    if (mode == QStringLiteral("RECT")) {
        ep.mode = SwipeEndpoint::Mode::Rect;
    } else if (mode == QStringLiteral("OCR")) {
        ep.mode = SwipeEndpoint::Mode::Ocr;
    } else if (mode == QStringLiteral("OPENCV")) {
        ep.mode = SwipeEndpoint::Mode::Opencv;
    } else if (mode == QStringLiteral("YOLO")) {
        ep.mode = SwipeEndpoint::Mode::Yolo;
    } else {
        // 旧配置没有 *Mode 字段，默认仍按坐标点执行
        ep.mode = SwipeEndpoint::Mode::Point;
    }

    const bool isTo = (prefix == QStringLiteral("swipeTo"));
    const double defaultPoint = isTo ? 100.0 : 0.0;
    ep.pointPercent = QPointF(step.value(prefix + QStringLiteral("X")).toDouble(defaultPoint),
                              step.value(prefix + QStringLiteral("Y")).toDouble(defaultPoint));
    ep.rectPercent = QRectF(step.value(prefix + QStringLiteral("RectX")).toDouble(0.0),
                            step.value(prefix + QStringLiteral("RectY")).toDouble(0.0),
                            step.value(prefix + QStringLiteral("RectW")).toDouble(10.0),
                            step.value(prefix + QStringLiteral("RectH")).toDouble(10.0));

    ep.ocrText = step.value(prefix + QStringLiteral("OcrText")).toString();
    ep.ocrScore = step.value(prefix + QStringLiteral("OcrScore")).toDouble(0.55);
    ep.ocrSearchRoiPercent = QRectF(
        step.value(prefix + QStringLiteral("OcrRoiX")).toDouble(0.0),
        step.value(prefix + QStringLiteral("OcrRoiY")).toDouble(0.0),
        step.value(prefix + QStringLiteral("OcrRoiW")).toDouble(100.0),
        step.value(prefix + QStringLiteral("OcrRoiH")).toDouble(100.0));
    ep.ocrEnhance = static_cast<ocr::Enhance>(
        step.value(prefix + QStringLiteral("OcrEnhance"))
            .toInt(static_cast<int>(ocr::Enhance::Upscale)));

    ep.templatePath = step.value(prefix + QStringLiteral("Image")).toString();
    ep.opencvScore = step.value(prefix + QStringLiteral("OcvScore")).toDouble(0.55);
    ep.colorCheck = step.value(prefix + QStringLiteral("ColorCheck")).toBool(false);
    ep.templateCaptureSize = cv::Size(
        step.value(prefix + QStringLiteral("CaptureWidth")).toInt(0),
        step.value(prefix + QStringLiteral("CaptureHeight")).toInt(0));

    ep.yoloLabel = step.value(prefix + QStringLiteral("YoloLabel")).toString();
    ep.yoloScore = step.value(prefix + QStringLiteral("YoloScore")).toDouble(0.55);

    return ep;
}

QString ScriptActions::swipeBetweenEndpoints(const SwipeEndpoint& from, const SwipeEndpoint& to,
                                             const QString& trajectoryType, const int durationMs,
                                             const bool skipCollaborationGuard)
{
    // 协作弹窗守卫：滑动无识别，被弹窗遮挡不会表现为失败，
    // 与 clickInRoi 同理改为滑动前先扫协作弹窗（命中则点击取消并等待 1s）
    if (m_collaborationGuardEnabled && !skipCollaborationGuard)
    {
        cancelCollaborationPopup();
    }

    cv::Mat winImg = capture::captureGameWindow();
    if (winImg.empty())
    {
        Logger::log(QString("swipeBetweenPoints: 截图失败"));
        return QString();
    }

    const cv::Rect fullRect(0, 0, winImg.cols, winImg.rows);

    auto percentPointToPixel = [&winImg](const QPointF& percent) {
        const int px = cvRound(winImg.cols * percent.x() / 100.0);
        const int py = cvRound(winImg.rows * percent.y() / 100.0);
        return cv::Point(std::clamp(px, 0, std::max(0, winImg.cols - 1)),
                         std::clamp(py, 0, std::max(0, winImg.rows - 1)));
    };

    auto percentRectToPixel = [&](const QRectF& percent) {
        const QRectF r = percent.normalized();
        const int px = static_cast<int>(std::lround(winImg.cols * r.x() / 100.0));
        const int py = static_cast<int>(std::lround(winImg.rows * r.y() / 100.0));
        const int pw = static_cast<int>(std::lround(winImg.cols * r.width() / 100.0));
        const int ph = static_cast<int>(std::lround(winImg.rows * r.height() / 100.0));
        return cv::Rect(px, py, pw, ph) & fullRect;
    };

    auto resolvedPercentText = [&winImg](const cv::Point& pt) {
        return QString("%1,%2")
            .arg(static_cast<double>(pt.x) * 100.0 / winImg.cols, 0, 'f', 2)
            .arg(static_cast<double>(pt.y) * 100.0 / winImg.rows, 0, 'f', 2);
    };

    auto resolveEndpoint = [&](const SwipeEndpoint& ep, const QString& role,
                               cv::Point& outPoint, cv::Rect& outRoi,
                               QString& outDesc) -> bool
    {
        outRoi = cv::Rect();

        auto fail = [&](const QString& reason) {
            Logger::log(QString("滑动%1解析失败: %2").arg(role, reason));
            return false;
        };

        switch (ep.mode)
        {
            case SwipeEndpoint::Mode::Point:
                outPoint = percentPointToPixel(ep.pointPercent);
                outDesc = QString("%1,%2").arg(ep.pointPercent.x()).arg(ep.pointPercent.y());
                return true;

            case SwipeEndpoint::Mode::Rect:
            {
                const QRectF r = ep.rectPercent.normalized();
                if (r.width() <= 0.0 || r.height() <= 0.0) {
                    return fail(QString("矩形区域无效(%1,%2,%3,%4)")
                                    .arg(r.x()).arg(r.y()).arg(r.width()).arg(r.height()));
                }
                outRoi = percentRectToPixel(r);
                if (outRoi.width <= 0 || outRoi.height <= 0) {
                    return fail(QString("矩形区域换算像素后为空(%1,%2,%3,%4)")
                                    .arg(r.x()).arg(r.y()).arg(r.width()).arg(r.height()));
                }
                outPoint = vision::randomPointInRect(outRoi);
                outDesc = resolvedPercentText(outPoint);
                Logger::log(QString("滑动%1 区域(%2,%3,%4,%5)%% 随机取点(%6,%7)")
                                .arg(role)
                                .arg(r.x()).arg(r.y()).arg(r.width()).arg(r.height())
                                .arg(outPoint.x).arg(outPoint.y));
                return true;
            }

            case SwipeEndpoint::Mode::Ocr:
            {
                if (ep.ocrText.trimmed().isEmpty()) {
                    return fail(QStringLiteral("OCR文本为空"));
                }
                cv::Mat ocrImg;
                double roiScale = 1.0;
                bool cropped = false;
                const cv::Rect roiRect = computeOcrRoi(winImg, ep.ocrSearchRoiPercent,
                                                       roiScale, cropped, ep.ocrEnhance, ocrImg);
                if (ocrImg.empty()) {
                    ocrImg = winImg;
                }
                const QJsonObject result = vision::runRapidOCR(
                    ocrImg, cropped ? OCR_PADDING_ROI : OCR_PADDING_FULL);
                const QJsonArray dataArray = result["data"].toArray();
                for (const QJsonValue& value : dataArray) {
                    const QJsonObject item = value.toObject();
                    const QString text = item["text"].toString();
                    if (!comparesEqual(text, ep.ocrText)) {
                        continue;
                    }
                    const double score = item["score"].toDouble();
                    if (score < ep.ocrScore) {
                        continue;
                    }
                    outRoi = ocrBoxToRect(item["box"].toArray(), roiRect, roiScale);
                    if (outRoi.width <= 0 || outRoi.height <= 0) {
                        continue;
                    }
                    outPoint = vision::randomPointInRect(outRoi);
                    outDesc = resolvedPercentText(outPoint);
                    Logger::log(QString("滑动%1 OCR命中[%2] ROI=(%3,%4,%5x%6) 分数=%7")
                                    .arg(role, text)
                                    .arg(outRoi.x).arg(outRoi.y)
                                    .arg(outRoi.width).arg(outRoi.height)
                                    .arg(score, 0, 'f', 4));
                    return true;
                }
                return fail(QString("OCR未识别到文字[%1]（阈值=%2）")
                                .arg(ep.ocrText).arg(ep.ocrScore, 0, 'f', 2));
            }

            case SwipeEndpoint::Mode::Opencv:
            {
                if (ep.templatePath.trimmed().isEmpty()) {
                    return fail(QStringLiteral("OpenCV模板为空"));
                }
                const bool isInline = vision::looksLikeInlineImage(ep.templatePath);
                const QString tempSavePath = resolveTemplatePath(
                    ep.templatePath, AppPaths::instance().screenshotPath());
                if (tempSavePath.isEmpty()) {
                    return fail(QStringLiteral("OpenCV模板路径非法或加载失败"));
                }
                if (isInline && ep.templateCaptureSize.width > 0 && ep.templateCaptureSize.height > 0) {
                    vision::saveTemplateCaptureSize(tempSavePath, ep.templateCaptureSize);
                }
                bool templateCacheHit = false;
                const auto templWithMask = loadTemplateWithMask(tempSavePath, templateCacheHit);
                if (templWithMask.gray.empty()) {
                    return fail(QStringLiteral("OpenCV模板图片加载失败: ") + tempSavePath);
                }
                const cv::Size templCaptureSize = vision::loadTemplateCaptureSize(tempSavePath);
                cv::Mat templColor;
                if (ep.colorCheck) {
                    bool colorCacheHit = false;
                    templColor = loadTemplateColor(tempSavePath, colorCacheHit);
                }
                cv::Rect matchRectBase;
                double score = 0.0;
                vision::ScaleInfo scaleInfo;
                const bool found = vision::findTemplate(
                    winImg, templWithMask.gray, matchRectBase, score, ep.opencvScore,
                    &scaleInfo, templWithMask.mask, templCaptureSize);
                if (!found) {
                    return fail(QString("OpenCV未找到匹配区域（阈值=%1）")
                                    .arg(ep.opencvScore, 0, 'f', 2));
                }
                outRoi = vision::convertNormalizedRectToCapture(matchRectBase, scaleInfo);
                if (ep.colorCheck && !vision::verifyHsvColorMatch(winImg, templColor, outRoi,
                                                                  SETTING_CONFIG.getOpencvColorHueTol(),
                                                                  SETTING_CONFIG.getOpencvColorSatTol(),
                                                                  SETTING_CONFIG.getOpencvColorValTol())) {
                    return fail(QString("OpenCV颜色校验未通过"));
                }
                if (outRoi.width <= 0 || outRoi.height <= 0) {
                    return fail(QStringLiteral("OpenCV识别框无效"));
                }
                outPoint = vision::randomPointInRect(outRoi);
                outDesc = resolvedPercentText(outPoint);
                Logger::log(QString("滑动%1 OpenCV命中 ROI=(%2,%3,%4x%5) 分数=%6")
                                .arg(role)
                                .arg(outRoi.x).arg(outRoi.y)
                                .arg(outRoi.width).arg(outRoi.height)
                                .arg(score, 0, 'f', 4));
                return true;
            }

            case SwipeEndpoint::Mode::Yolo:
            {
                if (ep.yoloLabel.trimmed().isEmpty()) {
                    return fail(QStringLiteral("YOLO标签为空"));
                }
                const auto detections = YOLODetector::getInstance().detect(winImg, ep.yoloScore,
                                                                           SETTING_CONFIG.getYoloNmsThreshold());
                for (const auto& det : detections) {
                    const QString label = ClassNameCache::getClassName(det.class_id);
                    if (!comparesEqual(label, ep.yoloLabel)) {
                        continue;
                    }
                    outRoi = det.bbox;
                    if (outRoi.width <= 0 || outRoi.height <= 0) {
                        continue;
                    }
                    outPoint = vision::randomPointInRect(outRoi);
                    outDesc = resolvedPercentText(outPoint);
                    Logger::log(QString("滑动%1 YOLO命中[%2] ROI=(%3,%4,%5x%6) 置信度=%7")
                                    .arg(role, label)
                                    .arg(outRoi.x).arg(outRoi.y)
                                    .arg(outRoi.width).arg(outRoi.height)
                                    .arg(det.confidence, 0, 'f', 4));
                    return true;
                }
                return fail(QString("YOLO未识别到标签[%1]（阈值=%2）")
                                .arg(ep.yoloLabel).arg(ep.yoloScore, 0, 'f', 2));
            }
        }
        return fail(QStringLiteral("未知取点模式"));
    };

    cv::Point fromPt, toPt;
    cv::Rect fromRoi, toRoi;
    QString fromDesc = QString("%1,%2").arg(from.pointPercent.x()).arg(from.pointPercent.y());
    QString toDesc = QString("%1,%2").arg(to.pointPercent.x()).arg(to.pointPercent.y());
    if (!resolveEndpoint(from, QStringLiteral("起点A"), fromPt, fromRoi, fromDesc)
        || !resolveEndpoint(to, QStringLiteral("终点B"), toPt, toRoi, toDesc))
    {
        return QString();
    }

    const cv::Point clampFrom(std::clamp(fromPt.x, 0, std::max(0, winImg.cols - 1)),
                              std::clamp(fromPt.y, 0, std::max(0, winImg.rows - 1)));
    const cv::Point clampTo(std::clamp(toPt.x, 0, std::max(0, winImg.cols - 1)),
                            std::clamp(toPt.y, 0, std::max(0, winImg.rows - 1)));

    // 轨迹类型字符串 -> MouseSimulator 枚举；未知值回退为贝塞尔曲线
    TrajectoryType trajectory = TrajectoryType::BEZIER;
    if (trajectoryType.compare(QStringLiteral("LINEAR"), Qt::CaseInsensitive) == 0) {
        trajectory = TrajectoryType::LINEAR;
    } else if (trajectoryType.compare(QStringLiteral("S_CURVE"), Qt::CaseInsensitive) == 0) {
        trajectory = TrajectoryType::S_CURVE;
    } else if (trajectoryType.compare(QStringLiteral("RANDOM_WALK"), Qt::CaseInsensitive) == 0) {
        trajectory = TrajectoryType::RANDOM_WALK;
    }

    // 保存带起止点、滑动方向标记的结果图
    cv::Mat resultImg = winImg.clone();
    if (fromRoi.width > 0 && fromRoi.height > 0) {
        cv::rectangle(resultImg, fromRoi, cv::Scalar(255, 128, 0), 2, cv::LINE_AA);
    }
    if (toRoi.width > 0 && toRoi.height > 0) {
        cv::rectangle(resultImg, toRoi, cv::Scalar(0, 128, 255), 2, cv::LINE_AA);
    }
    cv::arrowedLine(resultImg, clampFrom, clampTo, cv::Scalar(0, 255, 0), 2, cv::LINE_AA);
    cv::circle(resultImg, clampFrom, 6, cv::Scalar(0, 97, 255), 2, cv::LINE_AA);   // 起点橙红
    cv::circle(resultImg, clampTo, 6, cv::Scalar(255, 144, 30), 2, cv::LINE_AA);   // 终点蓝橙

    GameWindow::instance().swipeInWindow(clampFrom, clampTo, trajectory, durationMs,
        QString("滑动(%1)%% -> (%2)%% 轨迹:%3 时长:%4ms")
            .arg(fromDesc)
            .arg(toDesc)
            .arg(trajectoryType, QString::number(durationMs)));
    return saveResultAndShow(resultImg);
}

/**
 *
 * @param threshold 得分
 * @param randomClick 是否随机点击
 * @param targetLabelName 需要识别的标签名称 名称列表参考 :resource/classes.txt，可以看缩略图
 * @param exclude 随机点击时排除的边框区域比例，全部为 0 表示不排除
 */
QString ScriptActions::yoloRecognizesAndClick(const double threshold, const bool randomClick, const QString& targetLabelName,
                                              const ClickExclude& exclude, const bool skipCollaborationGuard)
{
    QString result = yoloRecognizesAndClickImpl(threshold, randomClick, targetLabelName, exclude);
    if (result.isEmpty() && m_collaborationGuardEnabled && !skipCollaborationGuard && cancelCollaborationPopup())
    {
        // 协作弹窗已取消，重试一次识别点击
        result = yoloRecognizesAndClickImpl(threshold, randomClick, targetLabelName, exclude);
    }
    return result;
}

QString ScriptActions::yoloRecognizesAndClickImpl(const double threshold, const bool randomClick, const QString& targetLabelName,
                                                  const ClickExclude& exclude)
{
    cv::Mat winImg = capture::captureGameWindow();

    if (winImg.empty())
    {
        return nullptr;
    }

    cv::Mat captureImg = winImg.clone();

    cv::Point clickPt;
    cv::Rect matchRect;
    float matchConfidence = 0.0f;
    auto final_detections = YOLODetector::getInstance().detect(captureImg, threshold,
                                                               SETTING_CONFIG.getYoloNmsThreshold());

    // 在图像上绘制检测结果
    for (const auto& det : final_detections) {
        QString labelName = ClassNameCache::getClassName(det.class_id);
        // Logger::log(labelName);
        // qDebug() << det.confidence << ", id:" << det.class_id;
        cv::rectangle(captureImg, det.bbox, cv::Scalar(0, 255, 0), 2);
        std::string label = labelName.toStdString();
        drawLabelNearBox(captureImg, det.bbox, label, 0.5, 1, cv::Scalar(0, 255, 0));

        if (comparesEqual(targetLabelName, labelName))
        {
            //找到需要的目标标签
            matchRect = det.bbox;
            matchConfidence = det.confidence;
            //此处写法默认最后一个 也可视作随机
        }
    }

    if (!matchRect.empty())
    {
        // 命中目标的识别分数：日志里带出置信度与阈值，便于排查误识别/漏识别
        Logger::log(QString("YOLO命中目标 %1 置信度=%2（阈值=%3）")
                    .arg(targetLabelName)
                    .arg(matchConfidence, 0, 'f', 4)
                    .arg(threshold, 0, 'f', 2));

        // 随机点击点：按 exclude 比例避开四边边框条带
        clickPt = randomClick
            ? randomClickPoint(matchRect, exclude)
            : cv::Point(matchRect.x + matchRect.width / 2, matchRect.y + matchRect.height / 2);

        // 记录点击点在匹配框内的相对位置（百分比），用于验证边框排除是否生效
        Logger::log(QString("YOLO点击点相对匹配框: x=%1%% y=%2%%")
                    .arg(matchRect.width > 0 ? (clickPt.x - matchRect.x) * 100 / matchRect.width : 0)
                    .arg(matchRect.height > 0 ? (clickPt.y - matchRect.y) * 100 / matchRect.height : 0));

        // 在图像上标记点击点
        drawClickMarker(captureImg, clickPt);

        GameWindow::instance().clickInWindow(clickPt,
            QString("YOLO标签 %1 置信度=%2 (%3,%4)")
                .arg(targetLabelName).arg(matchConfidence, 0, 'f', 4)
                .arg(clickPt.x).arg(clickPt.y));
    }else
    {
        Logger::log(QString("未识别到指定目标"));
    }

    QString savePath = saveResultAndShow(captureImg);

    if (matchRect.empty())
    {
        return {};
    }
    return savePath;
}

/**
 * 返回识别数据
 * @param threshold 得分
 */
std::vector<Detection> ScriptActions::yoloRecognizes(const double threshold)
{
    cv::Mat winImg = capture::captureGameWindow();

    if (winImg.empty())
    {
        Logger::log(QString("游戏画面获取失败，请查看日志！"));
        return {};
    }

    cv::Mat captureImg = winImg.clone();

    auto final_detections = YOLODetector::getInstance().detect(captureImg, threshold,
                                                               SETTING_CONFIG.getYoloNmsThreshold());

    // 在图像上绘制检测结果
    for (auto& det : final_detections) {
        QString labelName = ClassNameCache::getClassName(det.class_id);
        cv::rectangle(captureImg, det.bbox, cv::Scalar(0, 255, 0), 2);
        std::string label = labelName.toStdString();
        drawLabelNearBox(captureImg, det.bbox, label, 0.5, 1, cv::Scalar(0, 255, 0));
        det.className = labelName;
    }

    // 输出识别结果日志（置信度阈值=threshold，低于该分数的已在检测阶段过滤）
    Logger::log(QString("YOLO 识别完成：共 %1 个目标（置信度阈值=%2）")
                  .arg(final_detections.size())
                  .arg(threshold, 0, 'f', 2));
    for (const auto& det : final_detections) {
        Logger::log(QString("  - %1  置信度=%2  位置=[%3,%4,%5x%6]")
                        .arg(det.className)
                        .arg(det.confidence, 0, 'f', 4)
                        .arg(det.bbox.x).arg(det.bbox.y)
                        .arg(det.bbox.width).arg(det.bbox.height));
    }

    saveResultAndShow(captureImg);

    return final_detections;
}

void ScriptActions::setCollaborationGuardEnabled(const bool enabled)
{
    m_collaborationGuardEnabled = enabled;
}

bool ScriptActions::isCollaborationGuardEnabled() const
{
    return m_collaborationGuardEnabled;
}

bool ScriptActions::cancelCollaborationPopup()
{
    // 直调 Impl 绕过守卫，防止扫描点击守卫/hasCollaboration 递归
    const QString savePath = yoloRecognizesAndClickImpl(0.50, false, QStringLiteral("common-btn-red_x_transparent"),
                                                        ClickExclude{});
    if (savePath.isEmpty())
    {
        return false;
    }
    Logger::log(QString("点击取消协作"));
    core::waitWithEventProcessing(1000);
    return true;
}

bool ScriptActions::hasCollaboration()
{
    if (cancelCollaborationPopup())
    {
        return true;
    }
    core::waitWithEventProcessing(500);
    return false;
}

/**
 * @param threshold 得分
 * @param targetLabels 需要包含的标签列表
 * @param matchAll 是否需要全部标签都命中
 */
bool ScriptActions::yoloContainsLabels(const double threshold, const QStringList& targetLabels, const bool matchAll)
{
    if (targetLabels.isEmpty()) {
        Logger::log(QString("YOLO标签为空"));
        return false;
    }

    const auto detections = yoloRecognizes(threshold);
    const auto matchesLabel = [&detections](const QString& label) {
        return hasDetectionWithLabel(detections, label);
    };

    const bool matched = matchAll
        ? std::all_of(targetLabels.cbegin(), targetLabels.cend(), matchesLabel)
        : std::any_of(targetLabels.cbegin(), targetLabels.cend(), matchesLabel);

    // Logger::log(QString("YOLO标签%1: %2")
    //                 .arg(matched ? "命中" : "未命中")
    //                 .arg(targetLabels.join(", ")));
    return matched;
}

bool ScriptActions::hasDetectionWithLabel(const std::vector<Detection>& detections, const QString& targetLabel)
{
    return std::any_of(detections.begin(), detections.end(),
        [&](const Detection& det) {
            return comparesEqual(det.className, targetLabel);
        });
}

void ScriptActions::clickDetection(const Detection& det, bool randomClick, const ClickExclude& exclude)
{
    // 随机点击点：按 exclude 比例避开四边边框条带
    const cv::Point physicalClickPt = randomClick
        ? randomClickPoint(det.bbox, exclude)
        : cv::Point(det.bbox.x + det.bbox.width / 2, det.bbox.y + det.bbox.height / 2);

    QString capturePath = AppPaths::instance().dx11CapturePathFor(
        GameWindow::instance().currentPid());
    cv::Mat captureImg = vision::imreadQt(capturePath);
    QString labelName = ClassNameCache::getClassName(det.class_id);
    if (!captureImg.empty()) {
        cv::rectangle(captureImg, det.bbox, cv::Scalar(0, 255, 0), 2);
        std::string label = labelName.toStdString();
        drawLabelNearBox(captureImg, det.bbox, label, 0.5, 1, cv::Scalar(0, 255, 0));
        drawClickMarker(captureImg, physicalClickPt);
        saveResultAndShow(captureImg);
    } else {
        Logger::log(QString("共享内存截图缺失，跳过调试图保存"));
    }

    GameWindow::instance().clickInWindow(physicalClickPt,
        QString("YOLO标签 %1 置信度=%2 (%3,%4)")
            .arg(labelName).arg(det.confidence, 0, 'f', 4)
            .arg(physicalClickPt.x).arg(physicalClickPt.y));
}

QString ScriptActions::clickFirstDetectionByLabels(const QStringList& targetLabels, double threshold,
                                                   bool randomClick, const ClickExclude& exclude,
                                                   const bool skipCollaborationGuard)
{
    QString result = clickFirstDetectionByLabelsImpl(targetLabels, threshold, randomClick, exclude);
    if (result.isEmpty() && m_collaborationGuardEnabled && !skipCollaborationGuard && cancelCollaborationPopup())
    {
        // 协作弹窗已取消，重试一次识别点击
        result = clickFirstDetectionByLabelsImpl(targetLabels, threshold, randomClick, exclude);
    }
    return result;
}

QString ScriptActions::clickFirstDetectionByLabelsImpl(const QStringList& targetLabels, double threshold,
                                                       bool randomClick, const ClickExclude& exclude)
{
    // 只截图/识别一次，按 targetLabels 的填入顺序作为优先级，命中哪个就点哪个（只点一次）
    const auto detections = yoloRecognizes(threshold);

    for (const QString& targetLabel : targetLabels) {
        for (const auto& det : detections) {
            if (comparesEqual(det.className, targetLabel)) {
                clickDetection(det, randomClick, exclude);
                return targetLabel;
            }
        }
    }

    return QString();
}

bool ScriptActions::clickDetectionByLabel(const QString& targetLabel, double threshold,
                                          bool randomClick, const ClickExclude& exclude,
                                          const bool skipCollaborationGuard)
{
    return !clickFirstDetectionByLabels(QStringList{targetLabel}, threshold, randomClick, exclude,
                                        skipCollaborationGuard).isEmpty();
}

// 智能路径处理：绝对路径直接使用，相对路径拼接基础路径。
// 内联图先落盘，非法路径直接返回空（调用方按「模板不可用」处理）。
QString ScriptActions::resolveTemplatePath(const QString& templatePath, const QString& basePath)
{
    if (templatePath.isEmpty()) {
        Logger::log(QStringLiteral("模板路径为空，无法加载模板"));
        return QString();
    }

    if (vision::looksLikeInlineImage(templatePath)) {
        const QString materialized =
            vision::materializeInlineImage(templatePath, AppPaths::instance().screenshotPath());
        if (materialized.isEmpty()) {
            Logger::log(QString("内联模板图落盘失败: %1")
                            .arg(vision::elideForLog(templatePath, 48)));
        }
        return materialized;
    }

    // 校验必须在 QFileInfo 之前：超长/含非法字符的串会在 Qt 的路径归一化里崩
    QString invalidReason;
    if (!vision::isValidTemplatePath(templatePath, &invalidReason)) {
        Logger::log(QString("模板路径非法，已拒绝加载: %1（%2）")
                        .arg(vision::elideForLog(templatePath, 160), invalidReason));
        return QString();
    }

    QFileInfo fileInfo(templatePath);
    if (fileInfo.isAbsolute()) {
        return templatePath;
    }
    return basePath + templatePath;
}
