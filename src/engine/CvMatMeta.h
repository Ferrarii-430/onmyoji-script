#pragma once

// cv::Mat 作为信号参数跨线程传递需要 metatype 声明。
// 放在独立头里，避免 ScriptActions.h / TaskRunner.h 各自声明导致重复定义。

#include <QMetaType>
#include <opencv2/core/mat.hpp>

Q_DECLARE_METATYPE(cv::Mat)
