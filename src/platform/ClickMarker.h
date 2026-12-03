#pragma once

// 点击目标指示器：在屏幕上画一个红色圆环 + 十字准星，用于在自动投豆时
// 直观标出「即将点击的式神」。窗口为置顶、无边框、透明、鼠标穿透、
// 不接受焦点，因此不会干扰游戏输入，也不会抢走前台。

#include <QApplication>
#include <QPainter>
#include <QPen>
#include <QPoint>
#include <QTimer>
#include <QWidget>

class ClickMarker : public QWidget
{
public:
    static ClickMarker& instance()
    {
        static ClickMarker* marker = nullptr;
        if (!marker) {
            marker = new ClickMarker();
            // 不能做成函数内静态对象：它会在 main 之后才析构，那时 QApplication
            // 已销毁，QWidget 析构访问 GUI 栈会引发堆损坏（0xC0000374）。
            // qAddPostRoutine 在 QApplication 析构前执行，是官方推荐的清理时机。
            qAddPostRoutine([]() { delete marker; marker = nullptr; });
        }
        return *marker;
    }

    // 在屏幕坐标处闪烁标记 ms 毫秒
    void flashAt(const QPoint& screenPt, int ms = 900)
    {
        setGeometry(screenPt.x() - kRadius, screenPt.y() - kRadius,
                    kRadius * 2, kRadius * 2);
        show();
        raise();
        update();
        QTimer::singleShot(ms, this, [this]() { hide(); });
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        // 圆环
        p.setPen(QPen(QColor(255, 40, 40, 235), 3));
        p.setBrush(Qt::NoBrush);
        p.drawEllipse(rect().adjusted(3, 3, -3, -3));
        // 十字准星（中心留空，避免遮住式神本体）
        p.setPen(QPen(QColor(255, 40, 40, 235), 2));
        p.drawLine(kRadius, 0, kRadius, kRadius - 8);
        p.drawLine(kRadius, kRadius + 8, kRadius, kRadius * 2);
        p.drawLine(0, kRadius, kRadius - 8, kRadius);
        p.drawLine(kRadius + 8, kRadius, kRadius * 2, kRadius);
    }

private:
    explicit ClickMarker(QWidget* parent = nullptr) : QWidget(parent)
    {
        setWindowFlags(Qt::Tool
                       | Qt::FramelessWindowHint
                       | Qt::WindowStaysOnTopHint
                       | Qt::WindowTransparentForInput
                       | Qt::WindowDoesNotAcceptFocus);
        setAttribute(Qt::WA_TranslucentBackground, true);
        setAttribute(Qt::WA_TransparentForMouseEvents, true);
        setAttribute(Qt::WA_ShowWithoutActivating, true);
        resize(kRadius * 2, kRadius * 2);
    }

    static constexpr int kRadius = 34;
};
