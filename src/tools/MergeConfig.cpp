// 配置合并（C++ 版，替代原 tools/merge_config.py）
//
// 以源码 config.json 为模板合并进用户配置：新增/删除的配置项自动同步，
// 用户已有的值一律保留。
//   - 字典：按 key 递归，模板有而用户没有的补上；用户独有且模板没有的丢弃
//   - 数组：元素带 key/type/id 时按该字段对齐，否则整段用用户的
//
// 对齐键带「同值出现序号」，重复 id 的条目不会被折叠成一条。
// 内容没有变化时不写盘；有变化时先把旧文件留成 config.json.merge.bak 再写
// （不用 .bak：那是程序「导入配置」自己的备份名，避免互相覆盖）。
//
// 用法：merge-config.exe <模板> <用户配置>   （覆盖写回用户配置）
#include <QByteArray>
#include <QFile>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QMap>
#include <QSet>
#include <QString>
#include <QStringList>

#include <cstdio>

namespace {

const char* const kAlignCandidates[] = {"id", "stepsId", "key", "type"};

QString packValue(const QJsonValue& value)
{
    return QString::fromUtf8(QJsonDocument(QJsonArray{value}).toJson(QJsonDocument::Compact));
}

// 选对齐字段：优先用模板里「每个元素都有、且取值互不相同」的字段。
//
// 不能简单按 id/key/type 的固定优先级取第一个存在的字段：本项目的配置项普遍带
// type（"system"/"custom"），若按 type 对齐，所有系统方案会被挤到同一组按顺序配对，
// 方案名和步骤就会互相串（历史 bug：合并后 9 个方案名字一样、步骤却是别人的）。
QString chooseAlignField(const QJsonArray& array)
{
    if (array.isEmpty()) return QString();

    for (const char* field : kAlignCandidates) {
        bool usable = true;
        QSet<QString> seen;
        for (const auto& item : array) {
            if (!item.isObject()) {
                usable = false;
                break;
            }
            const QJsonObject obj = item.toObject();
            if (!obj.contains(QLatin1String(field))) {
                usable = false;
                break;
            }
            const QString packed = packValue(obj.value(QLatin1String(field)));
            if (seen.contains(packed)) {
                usable = false;
                break;
            }
            seen.insert(packed);
        }
        if (usable) return QLatin1String(field);
    }
    return QString();
}

// 对齐键：字段值 + 同值出现序号（同值不会被折叠成一条）
QStringList alignKeys(const QJsonArray& array, const QString& field)
{
    QHash<QString, int> seen;
    QStringList keys;
    keys.reserve(array.size());
    for (const auto& item : array) {
        const QJsonValue value = item.toObject().value(field);
        const QString base = field + QLatin1Char('=') + packValue(value);
        const int index = seen.value(base, 0);
        seen.insert(base, index + 1);
        keys.append(QStringLiteral("%1#%2").arg(base).arg(index));
    }
    return keys;
}

QJsonValue mergeValue(const QJsonValue& tmpl, const QJsonValue& user)
{
    if (tmpl.isObject() && user.isObject()) {
        const QJsonObject t = tmpl.toObject();
        const QJsonObject u = user.toObject();
        QJsonObject out;
        for (auto it = t.begin(); it != t.end(); ++it) {
            out.insert(it.key(), u.contains(it.key()) ? mergeValue(it.value(), u.value(it.key()))
                                                      : it.value());
        }
        return out;
    }

    if (tmpl.isArray() && user.isArray()) {
        const QJsonArray ta = tmpl.toArray();
        const QJsonArray ua = user.toArray();

        const QString field = chooseAlignField(ta);
        if (!field.isEmpty()) {
            const QStringList tkeys = alignKeys(ta, field);
            const QStringList ukeys = alignKeys(ua, field);

            QMap<QString, QJsonValue> umap;
            for (int i = 0; i < ua.size(); ++i) {
                if (!ua.at(i).isObject() || !ua.at(i).toObject().contains(field)) continue;
                umap.insert(ukeys.at(i), ua.at(i));
            }

            QJsonArray out;
            for (int i = 0; i < ta.size(); ++i) {
                const QString key = tkeys.at(i);
                const QJsonValue t = ta.at(i);
                out.append(umap.contains(key) ? mergeValue(t, umap.value(key)) : t);
            }
            return out;
        }

        // 元素没有可对齐字段：整段用用户的，用户为空则用模板
        return ua.isEmpty() ? QJsonValue(ta) : QJsonValue(ua);
    }

    // 标量：用户有值就用用户的，没有则用模板
    return (user.isNull() || user.isUndefined()) ? tmpl : user;
}

bool readJson(const QString& path, QJsonDocument& doc)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return false;
    QJsonParseError error {};
    doc = QJsonDocument::fromJson(file.readAll(), &error);
    return error.error == QJsonParseError::NoError && !doc.isNull();
}

// 按根节点类型序列化。注意不能统一包一层 QJsonArray：根是数组时会被再套一层 [[...]]。
QByteArray serialize(const QJsonValue& value)
{
    if (value.isArray()) return QJsonDocument(value.toArray()).toJson(QJsonDocument::Indented);
    if (value.isObject()) return QJsonDocument(value.toObject()).toJson(QJsonDocument::Indented);
    return QJsonDocument(QJsonArray{value}).toJson(QJsonDocument::Indented);
}

enum class WriteResult { Failed, Unchanged, Written };

// 内容不变则不写；有变化时把旧文件留一份 .merge.bak，避免合并写坏后无法回滚
WriteResult writeIfChanged(const QString& path, const QJsonValue& value)
{
    const QByteArray payload = serialize(value);
    QFile existing(path);
    if (existing.exists() && existing.open(QIODevice::ReadOnly)) {
        if (existing.readAll() == payload) {
            existing.close();
            return WriteResult::Unchanged; // 已是最新，不触碰文件时间戳
        }
        existing.close();
        const QString backup = path + QStringLiteral(".merge.bak");
        QFile::remove(backup);
        QFile::copy(path, backup);
    }

    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) return WriteResult::Failed;
    if (file.write(payload) != payload.size()) return WriteResult::Failed;
    return WriteResult::Written;
}

QJsonValue rootValue(const QJsonDocument& doc)
{
    return doc.isArray() ? QJsonValue(doc.array()) : QJsonValue(doc.object());
}

} // namespace

int main(int argc, char** argv)
{
    if (argc != 3) {
        std::fprintf(stderr, "usage: merge-config.exe <template> <user>\n");
        return 2;
    }
    const QString tmplPath = QString::fromLocal8Bit(argv[1]);
    const QString userPath = QString::fromLocal8Bit(argv[2]);

    QJsonDocument tmplDoc;
    if (!readJson(tmplPath, tmplDoc)) {
        std::fprintf(stderr, "读模板失败: %s\n", argv[1]);
        return 1;
    }

    QJsonDocument userDoc;
    if (!readJson(userPath, userDoc)) {
        if (writeIfChanged(userPath, rootValue(tmplDoc)) == WriteResult::Failed) {
            std::fprintf(stderr, "写配置失败: %s\n", argv[2]);
            return 1;
        }
        std::printf("配置不存在或损坏，已按模板初始化\n");
        return 0;
    }

    const QJsonValue merged = mergeValue(rootValue(tmplDoc), rootValue(userDoc));
    switch (writeIfChanged(userPath, merged)) {
    case WriteResult::Failed:
        std::fprintf(stderr, "写配置失败: %s\n", argv[2]);
        return 1;
    case WriteResult::Unchanged:
        std::printf("配置已是最新：%s\n", argv[2]);
        return 0;
    case WriteResult::Written:
        break;
    }
    std::printf("配置已合并：%s\n", argv[2]);
    return 0;
}
