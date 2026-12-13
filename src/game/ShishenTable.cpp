#include "ShishenTable.h"

#include <QCoreApplication>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

namespace shishen {

int rarityFromLevel(const QString& level)
{
    const QString v = level.trimmed().toUpper();
    if (v == QLatin1String("N"))   return 2;
    if (v == QLatin1String("R"))   return 3;
    if (v == QLatin1String("SR"))  return 4;
    if (v == QLatin1String("SSR")) return 5;
    if (v == QLatin1String("SP"))  return 6;
    if (v == QLatin1String("UR"))  return 7;
    return 0;
}

namespace {

QString resolvePath()
{
    const QString dir = QCoreApplication::applicationDirPath()
                        + QStringLiteral("/src/resource/");
    const QStringList candidates = { QStringLiteral("shishenV36.json"),
                                     QStringLiteral("shishen.json") };
    for (const QString& f : candidates) {
        if (QFile::exists(dir + f)) return dir + f;
    }
    return QString();
}

QVector<Entry> loadTable()
{
    QVector<Entry> out;
    const QString path = resolvePath();
    if (path.isEmpty()) return out;

    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return out;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
    if (doc.isNull()) return out;

    if (doc.isArray()) {
        // 新结构：[{ id:"613", name:"...", level:"SSR" }]
        for (const QJsonValue& v : doc.array()) {
            const QJsonObject o = v.toObject();
            Entry e;
            e.id = o.value(QStringLiteral("id")).toString().toUInt();
            if (!e.id) e.id = static_cast<uint32_t>(o.value(QStringLiteral("id")).toInt());
            e.name = o.value(QStringLiteral("name")).toString();
            e.rarity = rarityFromLevel(o.value(QStringLiteral("level")).toString());
            if (!e.id) continue;
            out.push_back(e);
        }
    } else if (doc.isObject()) {
        // 旧结构：{ "200": { id, name, rarity } }
        const QJsonObject root = doc.object();
        for (auto it = root.constBegin(); it != root.constEnd(); ++it) {
            const QJsonObject o = it.value().toObject();
            Entry e;
            e.id = static_cast<uint32_t>(o.value(QStringLiteral("id")).toInt());
            if (!e.id) e.id = it.key().toUInt();
            e.name = o.value(QStringLiteral("name")).toString();
            e.rarity = o.value(QStringLiteral("rarity")).toInt();
            if (!e.rarity)
                e.rarity = rarityFromLevel(o.value(QStringLiteral("level")).toString());
            if (!e.id) continue;
            out.push_back(e);
        }
    }
    return out;
}

} // namespace

const QVector<Entry>& all()
{
    static const QVector<Entry> table = loadTable();
    return table;
}

const QHash<uint32_t, QString>& names()
{
    static const QHash<uint32_t, QString> m = []() {
        QHash<uint32_t, QString> out;
        for (const Entry& e : all()) out.insert(e.id, e.name);
        return out;
    }();
    return m;
}

const QHash<uint32_t, int>& rarities()
{
    static const QHash<uint32_t, int> m = []() {
        QHash<uint32_t, int> out;
        for (const Entry& e : all()) out.insert(e.id, e.rarity);
        return out;
    }();
    return m;
}

} // namespace shishen
