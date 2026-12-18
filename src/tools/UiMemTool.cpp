// 开发用内存查看工具（C++ 版，替代原 tools/*.py）
//
// 子命令：
//   list                      列出当前界面可解析的全部 UI 文本
//   ratio  [--max N]         只列 a/b 形式数值；--max 4 000 可锁定荣誉值
//   watch  [--max N] [--interval ms]   轮询，只打印变化
//   scan   --value N [--str 文本]      通用值/字符串扫描（i32/i64/f32/f64/ascii/utf16）
//   dump   --addr 0x.. [--len N]       十六进制 + ASCII 十六进制视图
//   strings --addr 0x.. [--len N]      导出区域内 ASCII / UTF-16 字符串
//
// 所有读取都走 platform::NtdllMemory（Nt* 系列），不使用 ReadProcessMemory。
#include "src/game/UiTextReader.h"
#include "src/platform/NtdllMemory.h"

#include <QByteArray>
#include <QRegularExpression>
#include <QString>
#include <QVector>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace {

struct Options {
    std::string cmd;
    DWORD pid = 0;
    long long value = 0;
    bool hasValue = false;
    int maxCap = 0;
    std::vector<QString> extraStrings;
    uint64_t addr = 0;
    size_t len = 0x1000;
    size_t limit = 20;
    int intervalMs = 1000;
    int repeat = 1;
    bool cjkOnly = false;
};

void print(const QString& text)
{
    const QByteArray utf8 = text.toUtf8();
    std::fwrite(utf8.constData(), 1, static_cast<size_t>(utf8.size()), stdout);
    std::fputc('\n', stdout);
}

void print(const char* text)
{
    std::fputs(text, stdout);
    std::fputc('\n', stdout);
}

bool parseU64(const char* s, uint64_t& out)
{
    if (!s || !*s) return false;
    char* end = nullptr;
    const unsigned long long v = std::strtoull(s, &end, 0);
    if (!end || *end) return false;
    out = static_cast<uint64_t>(v);
    return true;
}

bool parseOptions(int argc, char** argv, Options& opt)
{
    if (argc < 2) return false;
    opt.cmd = argv[1];

    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&](const char*& out) -> bool {
            if (i + 1 >= argc) return false;
            out = argv[++i];
            return true;
        };

        if (a == "--pid") {
            const char* v = nullptr;
            if (!next(v)) return false;
            uint64_t pid = 0;
            if (!parseU64(v, pid)) return false;
            opt.pid = static_cast<DWORD>(pid);
        } else if (a == "--value") {
            const char* v = nullptr;
            if (!next(v)) return false;
            opt.value = std::strtoll(v, nullptr, 0);
            opt.hasValue = true;
        } else if (a == "--max") {
            const char* v = nullptr;
            if (!next(v)) return false;
            opt.maxCap = std::atoi(v);
        } else if (a == "--str") {
            const char* v = nullptr;
            if (!next(v)) return false;
            // Windows 下 argv 是 ANSI(GBK)，不能按 UTF-8 解，否则中文搜索永远 0 命中
            opt.extraStrings.emplace_back(QString::fromLocal8Bit(v));
        } else if (a == "--addr") {
            const char* v = nullptr;
            if (!next(v)) return false;
            if (!parseU64(v, opt.addr)) return false;
        } else if (a == "--len") {
            const char* v = nullptr;
            if (!next(v)) return false;
            opt.len = static_cast<size_t>(std::strtoull(v, nullptr, 0));
        } else if (a == "--limit") {
            const char* v = nullptr;
            if (!next(v)) return false;
            opt.limit = static_cast<size_t>(std::strtoull(v, nullptr, 0));
        } else if (a == "--interval") {
            const char* v = nullptr;
            if (!next(v)) return false;
            opt.intervalMs = std::atoi(v);
        } else if (a == "--repeat") {
            const char* v = nullptr;
            if (!next(v)) return false;
            opt.repeat = std::atoi(v);
        } else if (a == "--cjk") {
            opt.cjkOnly = true;
        } else {
            std::fprintf(stderr, "未知参数: %s\n", a.c_str());
            return false;
        }
    }
    return true;
}

QString stamp()
{
    char buf[32] = {0};
    const std::time_t now = std::time(nullptr);
    std::tm tm {};
#ifdef _WIN32
    localtime_s(&tm, &now);
#else
    localtime_r(&now, &tm);
#endif
    std::strftime(buf, sizeof(buf), "%H:%M:%S", &tm);
    return QString::fromLatin1(buf);
}

int cmdList(const Options& opt, bool ratioOnly)
{
    UiTextReader& reader = UiTextReader::instance();
    if (!reader.bind(opt.pid)) {
        std::fprintf(stderr, "NtOpenProcess(%lu) 失败：进程不存在或权限不足（需管理员）\n",
                     static_cast<unsigned long>(opt.pid));
        return 2;
    }

    QVector<UiTextReader::Item> items;
    if (!reader.readAll(items)) {
        print("[!] 没有解析到任何 UI 文本（不在游戏界面 / 面板未加载）");
        return 1;
    }

    static const QRegularExpression re(QStringLiteral("^\\s*(\\d+)\\s*/\\s*(\\d+)\\s*$"));
    int shown = 0;
    for (const auto& item : items) {
        if (ratioOnly || opt.maxCap > 0) {
            const auto m = re.match(item.text);
            if (!m.hasMatch()) continue;
            if (opt.maxCap > 0 && m.captured(2).toInt() != opt.maxCap) continue;
        }
        print(QStringLiteral("  rec=0x%1 text=0x%2 %3 %4")
                  .arg(item.recordAddr, 12, 16, QLatin1Char('0'))
                  .arg(item.textAddr, 12, 16, QLatin1Char('0'))
                  .arg(item.font, -16)
                  .arg(QStringLiteral("'%1'").arg(item.text)));
        ++shown;
    }
    print(QStringLiteral("[*] 共 %1 条记录，输出 %2 条").arg(items.size()).arg(shown));
    return 0;
}

int cmdHonor(const Options& opt)
{
    UiTextReader& reader = UiTextReader::instance();
    if (!reader.bind(opt.pid)) {
        std::fprintf(stderr, "NtOpenProcess(%lu) 失败：进程不存在或权限不足（需管理员）\n",
                     static_cast<unsigned long>(opt.pid));
        return 2;
    }

    const int expectedMax = opt.maxCap > 0 ? opt.maxCap : 4000;
    int cur = 0;
    int cap = 0;
    QString raw;

    bool ok = false;
    for (int i = 0; i < std::max(1, opt.repeat); ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        ok = reader.readFractionOnce(expectedMax, &cur, &cap, &raw);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t0).count();
        if (opt.repeat > 1) {
            print(QStringLiteral("  第 %1 次：%2  %3 ms")
                      .arg(i + 1).arg(ok ? raw : QStringLiteral("未取到")).arg(ms));
        }
        if (!ok) break;
    }

    if (!ok) {
        print(QStringLiteral("[!] 未读取到分母为 %1 的数值（当前界面可能不在斗技面板）")
                  .arg(expectedMax));
        return 1;
    }
    print(QStringLiteral("荣誉值：%1  (原文 %2)").arg(cur).arg(raw));
    return 0;
}

int cmdWatch(const Options& opt)
{
    UiTextReader& reader = UiTextReader::instance();
    if (!reader.bind(opt.pid)) {
        std::fprintf(stderr, "NtOpenProcess(%lu) 失败：进程不存在或权限不足（需管理员）\n",
                     static_cast<unsigned long>(opt.pid));
        return 2;
    }

    static const QRegularExpression re(QStringLiteral("^\\s*(\\d+)\\s*/\\s*(\\d+)\\s*$"));
    std::map<uint64_t, QString> last;

    for (;;) {
        QVector<UiTextReader::Item> items;
        reader.readAll(items);

        std::map<uint64_t, QString> cur;
        for (const auto& item : items) {
            if (opt.maxCap > 0) {
                const auto m = re.match(item.text);
                if (!m.hasMatch() || m.captured(2).toInt() != opt.maxCap) continue;
            }
            cur[item.recordAddr] = item.text;
        }

        for (const auto& [rec, text] : cur) {
            const auto it = last.find(rec);
            if (it == last.end()) {
                print(QStringLiteral("[+] %1 0x%2 '%3'")
                          .arg(stamp())
                          .arg(rec, 12, 16, QLatin1Char('0'))
                          .arg(text));
            } else if (it->second != text) {
                print(QStringLiteral("[~] %1 0x%2 '%3' -> '%4'")
                          .arg(stamp())
                          .arg(rec, 12, 16, QLatin1Char('0'))
                          .arg(it->second)
                          .arg(text));
            }
        }
        for (const auto& [rec, text] : last) {
            if (cur.find(rec) == cur.end()) {
                print(QStringLiteral("[-] %1 0x%2 消失 ('%3')")
                          .arg(stamp())
                          .arg(rec, 12, 16, QLatin1Char('0'))
                          .arg(text));
            }
        }
        last.swap(cur);

        std::this_thread::sleep_for(std::chrono::milliseconds(opt.intervalMs));
    }
}

bool contains(const unsigned char* hay, size_t n, const QByteArray& needle)
{
    if (needle.isEmpty() || n < static_cast<size_t>(needle.size())) return false;
    return std::search(hay, hay + n, needle.constData(),
                       needle.constData() + needle.size()) != hay + n;
}

QString asciiPreview(const unsigned char* data, size_t n)
{
    QString out;
    out.reserve(static_cast<int>(n));
    for (size_t i = 0; i < n; ++i) {
        const unsigned char c = data[i];
        out.append((c >= 0x20 && c < 0x7F) ? QLatin1Char(static_cast<char>(c))
                                           : QLatin1Char('.'));
    }
    return out;
}

int cmdScan(const Options& opt)
{
    if (!opt.hasValue && opt.extraStrings.empty()) {
        std::fprintf(stderr, "用法: scan --pid N --value 2790 [--str 文本]\n");
        return 2;
    }

    platform::NtdllMemory mem;
    if (!mem.open(opt.pid)) {
        std::fprintf(stderr, "NtOpenProcess(%lu) 失败：进程不存在或权限不足（需管理员）\n",
                     static_cast<unsigned long>(opt.pid));
        return 2;
    }

    struct Pattern {
        QString name;
        QByteArray bytes;
    };
    std::vector<Pattern> patterns;

    if (opt.hasValue) {
        const long long v = opt.value;
        int32_t i32 = static_cast<int32_t>(v);
        int64_t i64 = v;
        float f32 = static_cast<float>(v);
        double f64 = static_cast<double>(v);
        const QString digits = QString::number(v);
        patterns.push_back({QStringLiteral("i32:%1").arg(v), QByteArray(reinterpret_cast<const char*>(&i32), 4)});
        patterns.push_back({QStringLiteral("i64:%1").arg(v), QByteArray(reinterpret_cast<const char*>(&i64), 8)});
        patterns.push_back({QStringLiteral("f32:%1").arg(v), QByteArray(reinterpret_cast<const char*>(&f32), 4)});
        patterns.push_back({QStringLiteral("f64:%1").arg(v), QByteArray(reinterpret_cast<const char*>(&f64), 8)});
        patterns.push_back({QStringLiteral("ascii:%1").arg(v), digits.toLatin1()});
        patterns.push_back({QStringLiteral("utf16:%1").arg(v),
                            QByteArray(reinterpret_cast<const char*>(
                                           digits.utf16()),
                                       digits.size() * 2)});
    }
    for (const auto& text : opt.extraStrings) {
        patterns.push_back({QStringLiteral("ascii:%1").arg(text), text.toUtf8()});
        // UTF-16LE：直接取 QString 的码元
        QByteArray wide(reinterpret_cast<const char*>(text.utf16()), text.size() * 2);
        patterns.push_back({QStringLiteral("utf16:%1").arg(text), wide});
    }

    std::vector<platform::NtdllMemory::Region> regions;
    mem.regions(regions, 0x1000, 0x400000);

    std::map<QString, std::vector<uint64_t>> hits;
    std::vector<unsigned char> buf;
    size_t scanned = 0;

    for (const auto& region : regions) {
        if (region.type != MEM_PRIVATE) continue;
        buf.resize(static_cast<size_t>(region.size));
        size_t got = 0;
        if (!mem.read(region.base, buf.data(), buf.size(), &got) || got == 0) continue;
        scanned += got;

        for (const auto& pattern : patterns) {
            const size_t step = pattern.name.startsWith(QStringLiteral("utf16")) ? 2 : 1;
            for (size_t off = 0; off + pattern.bytes.size() <= got; off += step) {
                if (std::memcmp(buf.data() + off, pattern.bytes.constData(),
                                pattern.bytes.size()) != 0) {
                    continue;
                }
                hits[pattern.name].push_back(region.base + off);
            }
        }
    }

    print(QStringLiteral("[*] 扫描 %1 个区域，%2 MB").arg(regions.size()).arg(scanned / 1048576.0, 0, 'f', 1));
    for (const auto& [name, addrs] : hits) {
        print(QStringLiteral("\n=== %1  命中 %2 ===").arg(name).arg(addrs.size()));
        size_t shown = 0;
        for (uint64_t addr : addrs) {
            if (shown >= opt.limit) {
                print(QStringLiteral("  … 其余 %1 条省略").arg(addrs.size() - shown));
                break;
            }
            unsigned char ctx[64] = {0};
            size_t gotCtx = 0;
            mem.read(addr >= 24 ? addr - 24 : addr, ctx, sizeof(ctx), &gotCtx);
            print(QStringLiteral("  0x%1  %2")
                      .arg(addr, 12, 16, QLatin1Char('0'))
                      .arg(asciiPreview(ctx, gotCtx)));
            ++shown;
        }
    }
    return 0;
}

int cmdDump(const Options& opt)
{
    if (opt.addr == 0) {
        std::fprintf(stderr, "用法: dump --pid N --addr 0x... [--len 256]\n");
        return 2;
    }
    platform::NtdllMemory mem;
    if (!mem.open(opt.pid)) {
        std::fprintf(stderr, "NtOpenProcess(%lu) 失败\n", static_cast<unsigned long>(opt.pid));
        return 2;
    }

    std::vector<unsigned char> buf(opt.len);
    size_t got = 0;
    if (!mem.read(opt.addr, buf.data(), buf.size(), &got) || got == 0) {
        std::fprintf(stderr, "读取 0x%llx 失败\n", static_cast<unsigned long long>(opt.addr));
        return 1;
    }

    for (size_t off = 0; off < got; off += 16) {
        QString hex;
        for (size_t i = 0; i < 16; ++i) {
            hex += (off + i < got)
                       ? QStringLiteral("%1 ").arg(buf[off + i], 2, 16, QLatin1Char('0')).toUpper()
                       : QStringLiteral("   ");
        }
        print(QStringLiteral("0x%1  %2 %3")
                  .arg(opt.addr + off, 12, 16, QLatin1Char('0'))
                  .arg(hex)
                  .arg(asciiPreview(buf.data() + off, std::min<size_t>(16, got - off))));
    }
    return 0;
}

int cmdStrings(const Options& opt)
{
    if (opt.addr == 0) {
        std::fprintf(stderr, "用法: strings --pid N --addr 0x... [--len 65536] [--cjk]\n");
        return 2;
    }
    platform::NtdllMemory mem;
    if (!mem.open(opt.pid)) {
        std::fprintf(stderr, "NtOpenProcess(%lu) 失败\n", static_cast<unsigned long>(opt.pid));
        return 2;
    }

    std::vector<unsigned char> buf(opt.len);
    size_t got = 0;
    if (!mem.read(opt.addr, buf.data(), buf.size(), &got) || got == 0) {
        std::fprintf(stderr, "读取 0x%llx 失败\n", static_cast<unsigned long long>(opt.addr));
        return 1;
    }

    // ASCII 连续可打印串（>=4）
    for (size_t i = 0; i + 4 <= got;) {
        size_t j = i;
        while (j < got && buf[j] >= 0x20 && buf[j] < 0x7F) ++j;
        if (j - i >= 4) {
            const QString s = QString::fromLatin1(reinterpret_cast<const char*>(buf.data() + i),
                                                  static_cast<int>(j - i));
            if (!opt.cjkOnly) {
                print(QStringLiteral("+0x%1  A  %2").arg(i, 6, 16, QLatin1Char('0')).arg(s));
            }
            i = j;
            continue;
        }
        i = (j == i) ? i + 1 : j;
    }

    // UTF-16LE：字符可用且 NUL 结尾
    for (size_t i = 0; i + 6 <= got; i += 2) {
        QString s;
        size_t j = i;
        while (j + 1 < got) {
            const ushort ch = static_cast<ushort>(buf[j] | (buf[j + 1] << 8));
            if (ch == 0) break;
            const bool ok = (ch >= 0x20 && ch <= 0x7E) || (ch >= 0x4E00 && ch <= 0x9FFF)
                || (ch >= 0x3000 && ch <= 0x303F) || (ch >= 0xFF01 && ch <= 0xFF60);
            if (!ok) break;
            s.append(QChar(ch));
            j += 2;
        }
        if (s.size() >= 3 && j + 1 < got && buf[j] == 0 && buf[j + 1] == 0) {
            const bool hasCjk = std::any_of(s.begin(), s.end(), [](QChar c) {
                return c.unicode() >= 0x4E00 && c.unicode() <= 0x9FFF;
            });
            if (!opt.cjkOnly || hasCjk) {
                print(QStringLiteral("+0x%1  W  %2").arg(i, 6, 16, QLatin1Char('0')).arg(s));
            }
            i = j;
        }
    }
    return 0;
}

} // namespace

int main(int argc, char** argv)
{
#ifdef _WIN32
    ::SetConsoleOutputCP(CP_UTF8);
#endif
    // watch 模式要即时输出，关掉 stdout 缓冲
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    Options opt;
    if (!parseOptions(argc, argv, opt)) {
        print("yys-memtool - 开发用内存查看工具");
        print("");
        print("  list                     列出当前界面 UI 文本");
        print("  honor  [--max 4000]      一次性读取荣誉值（取到即返回，不监听）");
        print("  ratio  [--max 4000]      只列 a/b 数值（--max 锁定分母）");
        print("  watch  [--max 4000] [--interval ms]   轮询，只打印变化");
        print("  scan   --value N [--str 文本] [--limit N]");
        print("  dump   --addr 0x.. [--len N]");
        print("  strings --addr 0x.. [--len N] [--cjk]");
        print("");
        print("  公共参数：--pid N（必填，需要管理员权限）");
        return argc < 2 ? 1 : 2;
    }

    if (opt.pid == 0) {
        std::fprintf(stderr, "缺少 --pid\n");
        return 2;
    }

    if (opt.cmd == "list") return cmdList(opt, false);
    if (opt.cmd == "ratio") return cmdList(opt, true);
    if (opt.cmd == "honor") return cmdHonor(opt);
    if (opt.cmd == "watch") return cmdWatch(opt);
    if (opt.cmd == "scan") return cmdScan(opt);
    if (opt.cmd == "dump") return cmdDump(opt);
    if (opt.cmd == "strings") return cmdStrings(opt);

    std::fprintf(stderr, "未知子命令: %s\n", opt.cmd.c_str());
    return 2;
}
