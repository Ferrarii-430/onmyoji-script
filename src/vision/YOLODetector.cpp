#include "src/vision/YOLODetector.h"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <sstream>

#include "src/vision/ClassNameCache.h"

namespace {

constexpr int kInputWidth = 640;
constexpr int kInputHeight = 640;
constexpr int kNumAnchors = 25200;

std::string shapeToString(const std::vector<int64_t>& shape) {
    std::ostringstream oss;
    oss << "[";
    for (size_t i = 0; i < shape.size(); ++i) {
        if (i > 0) oss << ",";
        oss << shape[i];
    }
    oss << "]";
    return oss.str();
}

// NMS 内部保留浮点框，避免提前取整造成 IoU 精度损失
struct RawDetection {
    cv::Rect2f bbox;
    float confidence;
    int class_id;
};

float boxIou(const cv::Rect2f& a, const cv::Rect2f& b) {
    const float x1 = std::max(a.x, b.x);
    const float y1 = std::max(a.y, b.y);
    const float x2 = std::min(a.x + a.width, b.x + b.width);
    const float y2 = std::min(a.y + a.height, b.y + b.height);
    const float inter = std::max(0.0f, x2 - x1) * std::max(0.0f, y2 - y1);
    const float uni = a.width * a.height + b.width * b.height - inter;
    return uni > 0.0f ? inter / uni : 0.0f;
}

// 与 YOLOv5 默认 non_max_suppression 一致：按类别分别做 NMS，置信度相同时保持原始顺序
std::vector<RawDetection> nmsClassAware(const std::vector<RawDetection>& detections, float iou_threshold) {
    std::vector<size_t> indices(detections.size());
    std::iota(indices.begin(), indices.end(), 0);
    std::stable_sort(indices.begin(), indices.end(), [&](size_t i, size_t j) {
        if (detections[i].confidence != detections[j].confidence) {
            return detections[i].confidence > detections[j].confidence;
        }
        return i < j;
    });

    std::vector<bool> suppressed(detections.size(), false);
    std::vector<RawDetection> result;
    for (size_t i = 0; i < indices.size(); ++i) {
        const size_t idx1 = indices[i];
        if (suppressed[idx1]) continue;
        result.push_back(detections[idx1]);

        for (size_t j = i + 1; j < indices.size(); ++j) {
            const size_t idx2 = indices[j];
            if (suppressed[idx2] || detections[idx1].class_id != detections[idx2].class_id) continue;
            if (boxIou(detections[idx1].bbox, detections[idx2].bbox) > iou_threshold) {
                suppressed[idx2] = true;
            }
        }
    }
    return result;
}

} // namespace

bool YOLODetector::initialize(const std::wstring& model_path) {
    if (is_initialized) {
        std::cout << "YOLODetector already initialized!" << std::endl;
        return true;
    }

    try {
        env = std::make_unique<Ort::Env>(ORT_LOGGING_LEVEL_WARNING, "YOLODetector");

        Ort::SessionOptions session_options;
        session_options.SetIntraOpNumThreads(1);
        session_options.SetInterOpNumThreads(1);

        session = std::make_unique<Ort::Session>(*env, model_path.c_str(), session_options);

        Ort::AllocatorWithDefaultOptions allocator;

        auto input_name_ptr = session->GetInputNameAllocated(0, allocator);
        input_name = input_name_ptr.get();
        auto input_type_info = session->GetInputTypeInfo(0);
        auto input_tensor_info = input_type_info.GetTensorTypeAndShapeInfo();
        input_shape = input_tensor_info.GetShape();
        const auto input_element_type = input_tensor_info.GetElementType();

        auto output_name_ptr = session->GetOutputNameAllocated(0, allocator);
        output_name = output_name_ptr.get();
        auto output_type_info = session->GetOutputTypeInfo(0);
        auto output_tensor_info = output_type_info.GetTensorTypeAndShapeInfo();
        output_shape = output_tensor_info.GetShape();
        const auto output_element_type = output_tensor_info.GetElementType();

        // 模型接口校验：detect() 的预处理与输出解析依赖这些固定规格，
        // 不匹配时直接拒绝加载，避免运行期静默返回空检测结果
        const std::vector<int64_t> expected_input_shape = {1, 3, kInputHeight, kInputWidth};
        if (input_element_type != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT ||
            input_shape != expected_input_shape) {
            std::cerr << "YOLO 模型输入规格不匹配: name=" << input_name
                      << " dtype=" << static_cast<int>(input_element_type)
                      << " shape=" << shapeToString(input_shape)
                      << "，期望 float32 [1,3,640,640]" << std::endl;
            return false;
        }

        const bool output_shape_supported =
            output_element_type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT &&
            output_shape.size() == 3 &&
            output_shape[0] == 1 &&
            output_shape[1] == kNumAnchors &&
            output_shape[2] > 5;
        if (!output_shape_supported) {
            std::cerr << "YOLO 模型输出规格不匹配: name=" << output_name
                      << " dtype=" << static_cast<int>(output_element_type)
                      << " shape=" << shapeToString(output_shape)
                      << "，期望 float32 [1,25200,5+类别数]" << std::endl;
            return false;
        }

        const int num_classes = static_cast<int>(output_shape[2] - 5);
        const int class_count = ClassNameCache::getClassCount();
        if (class_count > 0 && class_count != num_classes) {
            std::cerr << "YOLO 模型类别数(" << num_classes << ")与 classes.txt("
                      << class_count << ")不一致" << std::endl;
            return false;
        }

        std::cout << "YOLO 模型接口: 输入 " << input_name << " " << shapeToString(input_shape)
                  << "，输出 " << output_name << " " << shapeToString(output_shape)
                  << "，类别数=" << num_classes << std::endl;

        is_initialized = true;
        return true;

    } catch (const Ort::Exception& e) {
        std::cerr << "ONNX Runtime error in initialization: " << e.what() << std::endl;
        return false;
    } catch (const std::exception& e) {
        std::cerr << "Standard exception in initialization: " << e.what() << std::endl;
        return false;
    }
}

// 检测方法
std::vector<Detection> YOLODetector::detect(const cv::Mat& image, double confidence_threshold, double nms_threshold) {
    std::vector<Detection> final_detections;

    if (!is_initialized) {
        std::cerr << "YOLODetector not initialized! Call initialize() first." << std::endl;
        return final_detections;
    }

    std::lock_guard<std::mutex> lock(detect_mutex);  // 确保线程安全

    try {
        if (image.empty()) {
            std::cout << "Input image is empty!" << std::endl;
            return final_detections;
        }
        if (image.type() != CV_8UC3) {
            std::cerr << "YOLODetector expects CV_8UC3 BGR image, got type=" << image.type() << std::endl;
            return final_detections;
        }

        // 图像预处理参数
        const int input_width = kInputWidth;
        const int input_height = kInputHeight;

        cv::Mat resized_image, rgb_image, float_image;

        // 保持宽高比的 letterbox，与 YOLOv5 训练预处理保持一致：
        // 缩放尺寸四舍五入，填充色为灰 114，两侧按 round(d - 0.1) / round(d + 0.1) 分配
        const double scale = std::min(static_cast<double>(input_width) / image.cols,
                                      static_cast<double>(input_height) / image.rows);
        const int new_width = static_cast<int>(std::lround(image.cols * scale));
        const int new_height = static_cast<int>(std::lround(image.rows * scale));
        cv::resize(image, resized_image, cv::Size(new_width, new_height));

        const double dw = (input_width - new_width) / 2.0;
        const double dh = (input_height - new_height) / 2.0;
        const int left = static_cast<int>(std::lround(dw - 0.1));
        const int top = static_cast<int>(std::lround(dh - 0.1));
        const int right = input_width - new_width - left;
        const int bottom = input_height - new_height - top;

        cv::Mat padded_image;
        cv::copyMakeBorder(resized_image, padded_image, top, bottom, left, right,
                           cv::BORDER_CONSTANT, cv::Scalar(114, 114, 114));

        // 8 位阶段先完成 BGR->RGB，再统一归一化到 float，避免在 32F 图上原地换通道
        cv::cvtColor(padded_image, rgb_image, cv::COLOR_BGR2RGB);
        rgb_image.convertTo(float_image, CV_32F, 1.0 / 255.0);

        // HWC -> CHW
        std::vector<float> input_tensor_values(input_width * input_height * 3);
        std::vector<cv::Mat> channels(3);
        cv::split(float_image, channels);
        size_t channel_size = input_width * input_height;
        for (int i = 0; i < 3; ++i) {
            memcpy(input_tensor_values.data() + i * channel_size,
                   channels[i].data, channel_size * sizeof(float));
        }

        // 准备输入张量
        std::vector<int64_t> input_shape_vec = {1, 3, input_height, input_width};
        auto memory_info = Ort::MemoryInfo::CreateCpu(OrtDeviceAllocator, OrtMemTypeCPU);
        Ort::Value input_tensor = Ort::Value::CreateTensor<float>(
            memory_info,
            input_tensor_values.data(),
            input_tensor_values.size(),
            input_shape_vec.data(),
            input_shape_vec.size()
        );

        // 准备输入输出名称
        std::vector<const char*> input_names = {input_name.c_str()};
        std::vector<const char*> output_names = {output_name.c_str()};

        // 运行推理
        auto output_tensors = session->Run(
            Ort::RunOptions{nullptr},
            input_names.data(),
            &input_tensor,
            1,
            output_names.data(),
            1
        );

        // 解析输出
        float* output_data = output_tensors[0].GetTensorMutableData<float>();
        auto output_shape_info = output_tensors[0].GetTensorTypeAndShapeInfo();
        auto output_shape_vec = output_shape_info.GetShape();

        std::vector<RawDetection> raw_detections;
        if (output_shape_vec.size() == 3 && output_shape_vec[1] == kNumAnchors) {
            int num_detections = output_shape_vec[1];
            int num_features = output_shape_vec[2];
            int num_classes = num_features - 5;

            for (int i = 0; i < num_detections; ++i) {
                float* detection = output_data + i * num_features;
                float objectness = detection[4];
                if (objectness > confidence_threshold) {
                    int class_id = std::max_element(detection + 5, detection + 5 + num_classes) - (detection + 5);
                    float class_confidence = detection[5 + class_id];
                    float total_confidence = objectness * class_confidence;
                    if (total_confidence > confidence_threshold) {
                        // 转换坐标到原始图像空间
                        float center_x = detection[0];
                        float center_y = detection[1];
                        float width = detection[2];
                        float height = detection[3];

                        float x1 = static_cast<float>((center_x - width / 2 - left) / scale);
                        float y1 = static_cast<float>((center_y - height / 2 - top) / scale);
                        float x2 = static_cast<float>((center_x + width / 2 - left) / scale);
                        float y2 = static_cast<float>((center_y + height / 2 - top) / scale);

                        x1 = std::max(0.0f, std::min(x1, static_cast<float>(image.cols)));
                        y1 = std::max(0.0f, std::min(y1, static_cast<float>(image.rows)));
                        x2 = std::max(0.0f, std::min(x2, static_cast<float>(image.cols)));
                        y2 = std::max(0.0f, std::min(y2, static_cast<float>(image.rows)));

                        RawDetection det;
                        det.bbox = cv::Rect2f(x1, y1, x2 - x1, y2 - y1);
                        det.confidence = total_confidence;
                        det.class_id = class_id;
                        raw_detections.push_back(det);
                    }
                }
            }
        }

        // 应用非极大值抑制，NMS 后再转换回整型像素坐标
        const std::vector<RawDetection> kept =
            nmsClassAware(raw_detections, static_cast<float>(nms_threshold));
        final_detections.reserve(kept.size());
        for (const auto& raw : kept) {
            Detection det;
            det.bbox = cv::Rect(
                static_cast<int>(raw.bbox.x),
                static_cast<int>(raw.bbox.y),
                static_cast<int>(raw.bbox.width),
                static_cast<int>(raw.bbox.height)
            );
            det.confidence = raw.confidence;
            det.class_id = raw.class_id;
            final_detections.push_back(det);
        }

    } catch (const Ort::Exception& e) {
        std::cerr << "ONNX Runtime error in detect: " << e.what() << std::endl;
    } catch (const std::exception& e) {
        std::cerr << "Standard exception in detect: " << e.what() << std::endl;
    }

    return final_detections;
}

// 非极大值抑制 (NMS)
std::vector<Detection> YOLODetector::nonMaximumSuppression(const std::vector<Detection>& detections, double iou_threshold) {
    std::vector<Detection> result;
    std::vector<bool> suppressed(detections.size(), false);

    // 按置信度降序排序，相等时保持原始顺序
    std::vector<size_t> indices(detections.size());
    std::iota(indices.begin(), indices.end(), 0);
    std::stable_sort(indices.begin(), indices.end(), [&](size_t i, size_t j) {
        if (detections[i].confidence != detections[j].confidence) {
            return detections[i].confidence > detections[j].confidence;
        }
        return i < j;
    });

    for (size_t i = 0; i < indices.size(); ++i) {
        const size_t idx1 = indices[i];
        if (suppressed[idx1]) continue;

        result.push_back(detections[idx1]);

        for (size_t j = i + 1; j < indices.size(); ++j) {
            const size_t idx2 = indices[j];
            if (suppressed[idx2]) continue;

            const Detection& det1 = detections[idx1];
            const Detection& det2 = detections[idx2];
            // 与 YOLOv5 默认行为一致：不同类别之间不互相抑制
            if (det1.class_id != det2.class_id) continue;

            // 计算IoU
            cv::Rect intersection = det1.bbox & det2.bbox;
            float intersection_area = static_cast<float>(intersection.area());
            float union_area = static_cast<float>(det1.bbox.area() + det2.bbox.area()) - intersection_area;
            if (union_area <= 0.0f) continue;

            float iou = intersection_area / union_area;

            if (iou > iou_threshold) {
                suppressed[idx2] = true;
            }
        }
    }

    return result;
}
