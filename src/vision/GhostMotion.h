#pragma once

// 百鬼夜行「行走式神」运动检测。
//
// 行走阶段相机静止、背景静止，只有式神在水平移动，因此相隔 ~1.2 秒的两帧
// 相减，移动物体必然留下痕迹，静止背景相互抵消。这条路径不依赖任何内存
// 语义、不依赖式神 id/皮肤，也不需要在场数量与内存计数一致。
//
// 式神沿固定车道行走，所以只在车道带内做检测，天然排除顶部 UI 与底部玩家。

#include <opencv2/opencv.hpp>

#include <algorithm>
#include <vector>

namespace vision {

struct GhostTarget {
    cv::Point point;    // 点击点（帧坐标，已补偿运动滞后）
    cv::Rect  box;      // 检测框
};

// a/b: 同一相机、相隔约 1.2 秒的两帧 BGR 图
// laneY0/laneY1: 车道带在图像中的纵向范围（像素）
inline std::vector<GhostTarget> detectMovingGhosts(const cv::Mat& a, const cv::Mat& b,
                                                   int laneY0, int laneY1,
                                                   int minW = 28, int maxW = 160,
                                                   int minH = 50, int maxH = 180)
{
    std::vector<GhostTarget> out;
    if (a.empty() || b.empty() || a.size() != b.size() || a.type() != b.type()) {
        return out;
    }

    const int W = a.cols;
    const int H = a.rows;
    laneY0 = std::max(0, std::min(laneY0, H - 1));
    laneY1 = std::max(laneY0 + 1, std::min(laneY1, H));
    const cv::Rect roi(0, laneY0, W, laneY1 - laneY0);

    cv::Mat ga, gb, diff;
    cv::cvtColor(a(roi), ga, cv::COLOR_BGR2GRAY);
    cv::cvtColor(b(roi), gb, cv::COLOR_BGR2GRAY);
    cv::absdiff(ga, gb, diff);

    // 阈值取 30：低于此值多是光照/花瓣的轻微抖动
    cv::threshold(diff, diff, 30, 255, cv::THRESH_BINARY);

    const cv::Mat kClose = cv::getStructuringElement(cv::MORPH_ELLIPSE, {11, 11});
    const cv::Mat kOpen  = cv::getStructuringElement(cv::MORPH_ELLIPSE, {3, 3});
    cv::morphologyEx(diff, diff, cv::MORPH_CLOSE, kClose);
    cv::morphologyEx(diff, diff, cv::MORPH_OPEN, kOpen);

    std::vector<std::vector<cv::Point>> contours;
    cv::findContours(diff, contours, cv::RETR_EXTERNAL, cv::CHAIN_APPROX_SIMPLE);

    for (const auto& c : contours) {
        const cv::Rect r = cv::boundingRect(c);
        if (r.width < minW || r.width > maxW) continue;
        if (r.height < minH || r.height > maxH) continue;
        if (cv::contourArea(c) < 600.0) continue;
        // 栏杆/地面条纹是又宽又扁的，角色是窄高的：宽高比 > 2.2 直接排除
        if (r.width > r.height * 22 / 10) continue;

        // 贴边的大概率是被裁掉一半的角色或 UI，跳过
        if (r.x < 25 || r.x + r.width > W - 25) continue;
        if (r.width * r.height < 2600) continue;

        // 两帧位移会把「旧位置 + 新位置」并成一个宽框，真实位置在框中心偏左
        // 约半个位移处；按统计值补偿 0.5×位移。
        GhostTarget t;
        t.box = cv::Rect(r.x, r.y + roi.y, r.width, r.height);
        t.point.x = r.x + r.width / 2 - 10;
        t.point.y = r.y + roi.y + r.height / 2;   // 取框中心，避免落到脚下地面
        t.point.x = std::max(1, std::min(t.point.x, W - 2));
        t.point.y = std::max(1, std::min(t.point.y, H - 2));
        out.push_back(t);
    }

    // 按面积从大到小：面积最大的最可能是完整角色（小碎块多为花瓣/特效）
    std::sort(out.begin(), out.end(), [](const GhostTarget& x, const GhostTarget& y) {
        return x.box.area() > y.box.area();
    });
    return out;
}

// 是否为「大块浅色弹窗」遮挡：取画面中部区域，若又亮又均匀就判定为弹窗。
// 这类遮挡下点击会打在弹窗按钮上，必须先跳过。
inline bool looksLikeModalOverlay(const cv::Mat& img)
{
    if (img.empty() || img.cols < 100 || img.rows < 100) return false;
    const cv::Rect r(img.cols * 3 / 10, img.rows * 28 / 100,
                     img.cols * 4 / 10, img.rows * 30 / 100);
    cv::Mat g;
    cv::cvtColor(img(r), g, cv::COLOR_BGR2GRAY);
    cv::Scalar mean, dev;
    cv::meanStdDev(g, mean, dev);
    return mean[0] > 165.0 && dev[0] < 30.0;
}

} // namespace vision
