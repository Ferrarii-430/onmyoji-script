#pragma once

// 式神基础数据（id / 名称 / 稀有度）。
// 兼容两种 JSON 结构：
//   旧：{ "200": { "id":200, "name":"桃花妖", "rarity":4 } }
//   新：[{ "id":"613", "name":"刻世命", "level":"SSR" }]
// 文件优先取 shishenV36.json，不存在时回退 shishen.json。

#include <QHash>
#include <QString>
#include <QVector>

namespace shishen {

struct Entry {
    uint32_t id = 0;
    QString  name;
    int      rarity = 0;   // N=2 R=3 SR=4 SSR=5 SP=6 UR=7
};

// 稀有度字符串 → 数字；无法识别返回 0
int rarityFromLevel(const QString& level);

// 加载全表（进程内只读一次）
const QVector<Entry>& all();
// id → 名称
const QHash<uint32_t, QString>& names();
// id → 稀有度
const QHash<uint32_t, int>& rarities();

} // namespace shishen
