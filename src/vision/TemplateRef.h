//
// 模板引用（imagePath）形态归一化。
//
// 背景：OPENCV 步骤的 imagePath 既可能是「<stepsId>.png」这样的相对文件名，
// 也可能是绝对路径，还可能（旧配置 / 保存失败时）是一段内联图片 base64。
// 把 11 万字符的裸 base64 直接交给 QFileInfo 会让 Qt 6.9.2 在路径归一化里
// 空指针崩溃：
//   Qt6Core.dll!RVA 0x22366d
//   0f b7 08              movzx ecx, word [rax]     ; rax = 0
//   66 83 f9 2f           cmp   cx, '/'
//   → 0xC0000005 (读取地址 0x0)
// 触发点是 QFileInfo::absoluteFilePath() / absoluteDir()，不是
// canonicalFilePath()（后者对超长串直接返回空）。因此校验必须发生在
// 任何 QFileInfo 构造/调用之前。
//
#ifndef VISION_TEMPLATEREF_H
#define VISION_TEMPLATEREF_H

#include <QByteArray>
#include <QString>

namespace vision {

// 合法模板路径的长度上限。真实模板名是 "<uuid>.png"（约 40 字符），
// 加上截图目录也远小于此；超过即视为异常数据（内联 base64 / 脏配置）。
constexpr int kMaxTemplatePathLength = 512;

// 内联图上限（base64 字符数），约等于 24MB 原始图片
constexpr int kMaxInlineImageChars = 32 * 1024 * 1024;

// 内联图判定：data:image/...;base64, 前缀，或「纯 base64 字符集 + 解码后是
// 已知图片魔数」的裸串。普通路径含 ':' '.' '\' 等非 base64 字符，不会误判。
bool looksLikeInlineImage(const QString& ref);

// 内联图解码（data URI 或裸 base64）。失败返回空。
QByteArray decodeInlineImage(const QString& ref);

// 按魔数判断图片 MIME（image/png、image/jpeg…），未知返回空。
QString imageMimeType(const QByteArray& bytes);

// 模板路径合法性校验；不合法时 reason 给出原因。
// 任何要走 QFileInfo 的路径都必须先过这一关。
bool isValidTemplatePath(const QString& path, QString* reason = nullptr);

// 内联图规范化为 "data:image/png;base64,..."；普通路径原样返回。
QString normalizeImageRef(const QString& ref);

// 把内联图落盘成真实文件（内容哈希命名，重复调用复用同一文件），
// 返回可安全交给 QFileInfo 的绝对路径；失败返回空。
QString materializeInlineImage(const QString& ref, const QString& cacheDir);

// 日志安全截断：超长值只留头部，避免把 11 万字符写进日志。
QString elideForLog(const QString& value, int maxLen = 96);

} // namespace vision

#endif // VISION_TEMPLATEREF_H
