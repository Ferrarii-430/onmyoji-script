#include "src/vision/TemplateRef.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QSaveFile>

namespace vision {

namespace {

// 纯 base64 字符集判定（不含空白，空白在解码前统一剔除）
bool isBase64Alphabet(const QString& s)
{
    for (const QChar c : s) {
        const ushort u = c.unicode();
        const bool ok = (u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z')
                        || (u >= '0' && u <= '9') || u == '+' || u == '/' || u == '=';
        if (!ok) {
            return false;
        }
    }
    return true;
}

QString stripWhitespace(const QString& s)
{
    QString out;
    out.reserve(s.size());
    for (const QChar c : s) {
        if (!c.isSpace()) {
            out.append(c);
        }
    }
    return out;
}

QString extensionForMime(const QString& mime)
{
    if (mime == QLatin1String("image/jpeg")) return QStringLiteral("jpg");
    if (mime == QLatin1String("image/gif")) return QStringLiteral("gif");
    if (mime == QLatin1String("image/bmp")) return QStringLiteral("bmp");
    if (mime == QLatin1String("image/webp")) return QStringLiteral("webp");
    return QStringLiteral("png");
}

} // namespace

QString imageMimeType(const QByteArray& bytes)
{
    if (bytes.size() >= 8
        && static_cast<unsigned char>(bytes[0]) == 0x89 && bytes[1] == 'P'
        && bytes[2] == 'N' && bytes[3] == 'G') {
        return QStringLiteral("image/png");
    }
    if (bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xFF
        && static_cast<unsigned char>(bytes[1]) == 0xD8
        && static_cast<unsigned char>(bytes[2]) == 0xFF) {
        return QStringLiteral("image/jpeg");
    }
    if (bytes.size() >= 6 && bytes.startsWith("GIF8")) {
        return QStringLiteral("image/gif");
    }
    if (bytes.size() >= 2 && bytes[0] == 'B' && bytes[1] == 'M') {
        return QStringLiteral("image/bmp");
    }
    if (bytes.size() >= 12 && bytes.startsWith("RIFF") && bytes.mid(8, 4) == "WEBP") {
        return QStringLiteral("image/webp");
    }
    return QString();
}

bool looksLikeInlineImage(const QString& ref)
{
    if (ref.isEmpty() || ref.size() > kMaxInlineImageChars) {
        return false;
    }

    if (ref.startsWith(QLatin1String("data:"), Qt::CaseInsensitive)) {
        return ref.contains(QLatin1String("base64"), Qt::CaseInsensitive);
    }

    // 太短的串不可能是图片，直接否掉，避免把短文件名当 base64 试解码
    if (ref.size() < 128) {
        return false;
    }
    if (!isBase64Alphabet(ref)) {
        return false;
    }

    // 纯 base64 字符集只说明「像」，还要解码头部确认是图片魔数
    return !imageMimeType(decodeInlineImage(ref.left(1024))).isEmpty();
}

QByteArray decodeInlineImage(const QString& ref)
{
    if (ref.isEmpty()) {
        return QByteArray();
    }

    QString payload = ref;
    if (payload.startsWith(QLatin1String("data:"), Qt::CaseInsensitive)) {
        const int comma = payload.indexOf(QLatin1Char(','));
        if (comma < 0) {
            return QByteArray();
        }
        const QString header = payload.left(comma);
        if (!header.contains(QLatin1String("base64"), Qt::CaseInsensitive)) {
            return QByteArray();
        }
        payload = payload.mid(comma + 1);
    }

    payload = stripWhitespace(payload);
    if (payload.isEmpty() || !isBase64Alphabet(payload)) {
        return QByteArray();
    }

    const QByteArray bytes = QByteArray::fromBase64(payload.toLatin1());
    if (bytes.isEmpty()) {
        return QByteArray();
    }
    // 只接受能识别的图片格式：避免把任意二进制当作模板
    return imageMimeType(bytes).isEmpty() ? QByteArray() : bytes;
}

bool isValidTemplatePath(const QString& path, QString* reason)
{
    const auto fail = [reason](const QString& why) {
        if (reason) {
            *reason = why;
        }
        return false;
    };

    if (path.isEmpty()) {
        return fail(QStringLiteral("空路径"));
    }
    if (path.size() > kMaxTemplatePathLength) {
        return fail(QStringLiteral("路径过长（%1 字符，上限 %2）")
                        .arg(path.size())
                        .arg(kMaxTemplatePathLength));
    }
    for (const QChar c : path) {
        const ushort u = c.unicode();
        if (u == 0) {
            return fail(QStringLiteral("包含 NUL 字符"));
        }
        if (u < 0x20) {
            return fail(QStringLiteral("包含控制字符 0x%1").arg(u, 0, 16));
        }
        switch (u) {
            case '"': case '<': case '>': case '|': case '?': case '*':
                return fail(QStringLiteral("包含非法字符 '%1'").arg(c));
            default:
                break;
        }
    }
    if (looksLikeInlineImage(path)) {
        return fail(QStringLiteral("是内联图片 base64，不是文件路径"));
    }
    return true;
}

QString normalizeImageRef(const QString& ref)
{
    if (!looksLikeInlineImage(ref)) {
        return ref;
    }
    if (ref.startsWith(QLatin1String("data:"), Qt::CaseInsensitive)) {
        return ref;
    }
    const QString mime = imageMimeType(decodeInlineImage(ref));
    return QStringLiteral("data:%1;base64,")
               .arg(mime.isEmpty() ? QStringLiteral("image/png") : mime)
           + ref;
}

QString materializeInlineImage(const QString& ref, const QString& cacheDir)
{
    const QByteArray bytes = decodeInlineImage(ref);
    if (bytes.isEmpty()) {
        return QString();
    }

    const QString mime = imageMimeType(bytes);
    const QByteArray digest =
        QCryptographicHash::hash(bytes, QCryptographicHash::Sha1).toHex().left(20);
    const QString fileName =
        QStringLiteral("_inline_%1.%2").arg(QString::fromLatin1(digest), extensionForMime(mime));

    QString dir = cacheDir;
    if (dir.isEmpty()) {
        dir = QDir::tempPath();
    }
    if (!dir.endsWith(QLatin1Char('/')) && !dir.endsWith(QLatin1Char('\\'))) {
        dir += QLatin1Char('/');
    }
    const QString filePath = dir + fileName;

    // 内容哈希命名：同一张图重复执行只会落盘一次，模板缓存也能按路径命中
    const QFileInfo existing(filePath);
    if (existing.exists() && existing.size() == bytes.size()) {
        return filePath;
    }

    if (!QDir().mkpath(dir)) {
        return QString();
    }

    QSaveFile file(filePath);
    if (!file.open(QIODevice::WriteOnly)) {
        return QString();
    }
    if (file.write(bytes) != bytes.size()) {
        file.cancelWriting();
        return QString();
    }
    if (!file.commit()) {
        return QString();
    }
    return filePath;
}

QString elideForLog(const QString& value, int maxLen)
{
    if (maxLen <= 0 || value.size() <= maxLen) {
        return value;
    }
    return value.left(maxLen) + QStringLiteral("…(共 %1 字符)").arg(value.size());
}

} // namespace vision
