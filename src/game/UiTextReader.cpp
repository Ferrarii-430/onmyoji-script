#include "src/game/UiTextReader.h"

#include <QDateTime>
#include <QRegularExpression>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace {

constexpr const char* kFontSign = "font/uifont";
constexpr SIZE_T kHeadLen = 0x40; // 含 +0x30 处 16 字节内联文本缓冲
constexpr uint32_t kTextOffset = 0x30;
constexpr uint64_t kMaxRegionSize = 0x400000; // 单区域上限，超出多为纹理/映射，跳过
constexpr uint32_t kMaxTextChars = 96;
constexpr qint64 kRescanIntervalMs = 5000;

// UI 文本里会出现的字符：ASCII、CJK 汉字、中文标点、全角字符，
// 以及少量符号。堆里的随机数据几乎不可能凑出连续合法字符，这条校验足以过滤误报。
bool validChar(ushort ch)
{
    if (ch >= 0x20 && ch <= 0x7E) return true;
    if (ch >= 0x4E00 && ch <= 0x9FFF) return true; // CJK 统一表意
    if (ch >= 0x3000 && ch <= 0x303F) return true; // CJK 标点
    if (ch >= 0xFF01 && ch <= 0xFF60) return true; // 全角
    if (ch >= 0x2010 && ch <= 0x2027) return true; // 破折号/省略号
    if (ch >= 0x2160 && ch <= 0x217F) return true; // 罗马数字
    switch (ch) {
    case 0x00B7: case 0x00B0: case 0x00D7:
    case 0x2103: case 0x2109:
    case 0x2190: case 0x2191: case 0x2192: case 0x2193:
    case 0x25A0: case 0x25A1: case 0x25CF:
    case 0x2605: case 0x2606:
    case 0x2660: case 0x2663: case 0x2665: case 0x2666:
        return true;
    default:
        return false;
    }
}

qint64 nowMs()
{
    return QDateTime::currentMSecsSinceEpoch();
}

} // namespace

UiTextReader& UiTextReader::instance()
{
    static UiTextReader inst;
    return inst;
}

void UiTextReader::close()
{
    memory_.close();
    records_.clear();
    lastScanMs_ = 0;
}

bool UiTextReader::bind(DWORD pid)
{
    if (pid == 0) {
        close();
        return false;
    }
    if (memory_.isOpen() && memory_.pid() == pid) return true;

    close();
    return memory_.open(pid);
}

bool UiTextReader::readItem(uint64_t recordAddr, Item& out)
{
    unsigned char head[kHeadLen] = {0};
    size_t got = 0;
    if (!memory_.read(recordAddr, head, kHeadLen, &got) || got < kHeadLen) return false;

    // 字体路径：18 字节内必须以 NUL 结尾，且形如 "font/xxx.ttf"
    int nul = -1;
    for (int i = 0; i < 18; ++i) {
        if (head[i] == 0) { nul = i; break; }
    }
    if (nul < 0) return false;
    if (std::memcmp(head, kFontSign, std::strlen(kFontSign)) != 0) return false;
    if (nul < 4 || std::memcmp(head + nul - 4, ".ttf", 4) != 0) return false;

    // 字号 / 行高做范围校验，排除堆里偶然撞上签名的数据
    int64_t size1 = 0, size2 = 0;
    std::memcpy(&size1, head + 0x10, 8);
    std::memcpy(&size2, head + 0x18, 8);
    if (size1 < 6 || size1 > 64 || size2 < 6 || size2 > 64) return false;
    float lineHeight = 0.f;
    std::memcpy(&lineHeight, head + 0x20, 4);
    if (!(lineHeight >= 1.0f && lineHeight <= 200.0f)) return false;

    // +0x30 是 union：
    //   长文本（>7 字）存 wchar_t* 指针；
    //   ≤7 字的短文本直接内联 UTF-16（SSO，16 字节缓冲，+0x40 处是长度）。
    // 六道之门的「回合后迎战月读」「4」都是内联短文本，只按指针读会整条漏掉。
    uint64_t textPtr = 0;
    std::memcpy(&textPtr, head + kTextOffset, 8);

    ushort wbuf[kMaxTextChars + 1] = {0};
    int len = 0;
    bool fromPointer = false;

    auto parseText = [](const ushort* src, int maxChars) {
        int n = 0;
        for (; n < maxChars; ++n) {
            if (src[n] == 0) break;
            if (!validChar(src[n])) return -1;
        }
        return n;
    };

    if (textPtr >= 0x10000 && textPtr <= 0x7FFFFFFFFFFFULL) {
        if (memory_.read(textPtr, wbuf, kMaxTextChars * sizeof(ushort))) {
            len = parseText(wbuf, static_cast<int>(kMaxTextChars));
            fromPointer = len > 0;
        }
    }
    if (!fromPointer) {
        // 内联文本：16 字节 = 最多 8 个 wchar（7 字 + NUL）
        ushort inlineBuf[8] = {0};
        std::memcpy(inlineBuf, head + kTextOffset, sizeof(inlineBuf));
        len = parseText(inlineBuf, 8);
        if (len <= 0) return false;
        std::memcpy(wbuf, inlineBuf, sizeof(inlineBuf));
    }

    out.recordAddr = recordAddr;
    out.textAddr = fromPointer ? textPtr : recordAddr + kTextOffset;
    out.font = QString::fromLatin1(reinterpret_cast<const char*>(head), nul);
    out.text = QString::fromUtf16(reinterpret_cast<const char16_t*>(wbuf), len);
    return true;
}

bool UiTextReader::scanRecords()
{
    if (!memory_.isOpen()) return false;

    records_.clear();

    std::vector<platform::NtdllMemory::Region> regions;
    if (!memory_.regions(regions, 0x1000, kMaxRegionSize)) {
        lastScanMs_ = nowMs();
        return false;
    }

    // 多线程扫描：区域之间互不相干，N 线程能把首轮的全量扫描从 ~5s 压到 ~1s。
    // 只有记录收集处需要加锁，NtReadVirtualMemory 同句柄并发调用是安全的。
    const size_t signLen = std::strlen(kFontSign);
    std::vector<QPair<uint64_t, uint32_t>> found;
    std::mutex foundMutex;
    std::atomic<size_t> cursor{0};

    unsigned threadCount = std::thread::hardware_concurrency();
    threadCount = std::max(2u, std::min(threadCount ? threadCount : 4u, 12u));

    auto worker = [&]() {
        std::vector<unsigned char> buf;
        std::vector<QPair<uint64_t, uint32_t>> local;
        for (;;) {
            const size_t index = cursor.fetch_add(1);
            if (index >= regions.size()) break;

            const auto& region = regions[index];
            // 绘制项只在私有堆里；镜像/映射区不参与
            if (region.type != MEM_PRIVATE) continue;

            const size_t size = static_cast<size_t>(region.size);
            buf.resize(size);
            size_t got = 0;
            if (!memory_.read(region.base, buf.data(), size, &got)) continue;
            if (got < signLen) continue;

            local.clear();
            for (size_t off = 0; off + kHeadLen <= got; ++off) {
                if (buf[off] != 'f') continue;
                if (std::memcmp(buf.data() + off, kFontSign, signLen) != 0) continue;

                Item item;
                if (readItem(region.base + off, item)) {
                    local.push_back({region.base, static_cast<uint32_t>(off)});
                }
            }
            if (!local.empty()) {
                std::lock_guard<std::mutex> lock(foundMutex);
                found.insert(found.end(), local.begin(), local.end());
            }
        }
    };

    std::vector<std::thread> threads;
    threads.reserve(threadCount);
    for (unsigned i = 0; i < threadCount; ++i) threads.emplace_back(worker);
    for (auto& thread : threads) thread.join();

    // 结果按地址排序，保证输出稳定（多线程收集顺序不确定）
    std::sort(found.begin(), found.end());
    records_.reserve(static_cast<qsizetype>(found.size()));
    for (const auto& rec : found) records_.push_back(rec);

    lastScanMs_ = nowMs();
    return !records_.isEmpty();
}

bool UiTextReader::ensureScanned()
{
    if (!memory_.isOpen()) return false;
    if (!records_.isEmpty()) return true;
    return scanRecords();
}

bool UiTextReader::refresh()
{
    if (!memory_.isOpen()) return false;
    return scanRecords();
}

bool UiTextReader::readAll(QVector<Item>& out)
{
    out.clear();
    if (!ensureScanned()) return false;

    int alive = 0;
    for (const auto& rec : records_) {
        Item item;
        if (readItem(rec.first + rec.second, item)) {
            item.regionBase = rec.first;
            ++alive;
            out.push_back(item);
        }
    }

    // 记录大量失效说明切了面板或界面重建，重扫一次（限频，避免卡住任务循环）
    if (!records_.isEmpty() && alive < records_.size() / 2
        && nowMs() - lastScanMs_ > kRescanIntervalMs) {
        if (scanRecords()) {
            out.clear();
            for (const auto& rec : records_) {
                Item item;
                if (readItem(rec.first + rec.second, item)) {
                    item.regionBase = rec.first;
                    out.push_back(item);
                }
            }
        }
    }

    return !out.isEmpty();
}

bool UiTextReader::readFraction(int expectedMax, int* current, int* maxValue, QString* raw)
{
    QVector<Item> items;
    if (!readAll(items)) return false;

    static const QRegularExpression re(QStringLiteral("^\\s*(\\d+)\\s*/\\s*(\\d+)\\s*$"));
    for (const Item& item : items) {
        const auto m = re.match(item.text);
        if (!m.hasMatch()) continue;
        const int cur = m.captured(1).toInt();
        const int cap = m.captured(2).toInt();
        if (expectedMax > 0 && cap != expectedMax) continue;
        if (current) *current = cur;
        if (maxValue) *maxValue = cap;
        if (raw) *raw = item.text;
        return true;
    }
    return false;
}

bool UiTextReader::readFractionOnce(int expectedMax, int* current, int* maxValue, QString* raw)
{
    if (!memory_.isOpen()) return false;

    // 快路径：记录缓存还有效，直接取（毫秒级）
    const qint64 before = lastScanMs_;
    if (readFraction(expectedMax, current, maxValue, raw)) return true;

    // 刚扫过还取不到，说明界面本来就没有这条数值，再扫也没意义
    if (nowMs() - before < 1000) return false;

    // 慢路径：强制重扫一次再读，只做一次，不轮询
    if (!scanRecords()) return false;
    return readFraction(expectedMax, current, maxValue, raw);
}
