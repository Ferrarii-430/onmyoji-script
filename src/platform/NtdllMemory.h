#ifndef NTDLLMEMORY_H
#define NTDLLMEMORY_H

#include <windows.h>

#include <cstdint>
#include <vector>

namespace platform {

// 通过 ntdll 原生接口读取目标进程内存。
//
// 不走 OpenProcess / ReadProcessMemory / VirtualQueryEx：这三个导出常被反作弊在
// 用户态 inline hook，调用会被记录或直接拒绝。这里改用
//   NtOpenProcess / NtReadVirtualMemory / NtQueryVirtualMemory
// 并且函数地址在运行时从 ntdll.dll 动态解析（GetProcAddress），导入表里不留 Nt* 记录。
//
// 用法与平台能力同层：open(pid) 一次，之后 read()/regions() 复用句柄。
// 句柄只申请 PROCESS_VM_READ | PROCESS_QUERY_INFORMATION，不申请写权限。
class NtdllMemory
{
public:
    struct Region {
        uint64_t base = 0;
        uint64_t size = 0;
        DWORD protect = 0;
        DWORD type = 0; // MEM_PRIVATE / MEM_IMAGE / MEM_MAPPED
    };

    // ntdll 函数是否全部解析成功（进程级，只解析一次）
    static bool available();

    NtdllMemory() = default;
    ~NtdllMemory();

    NtdllMemory(const NtdllMemory&) = delete;
    NtdllMemory& operator=(const NtdllMemory&) = delete;

    // 打开进程；已有句柄时先关闭。失败返回 false（权限不足时 NTSTATUS 为 0xC0000022）
    bool open(DWORD pid);
    void close();
    bool isOpen() const { return handle_ != nullptr; }
    DWORD pid() const { return pid_; }
    HANDLE handle() const { return handle_; }

    // 读取内存。got 回填实际读到的字节数（STATUS_PARTIAL_COPY 时也有效，
    // 缓冲区前 got 字节可用）。全部读到时返回 true。
    bool read(uint64_t addr, void* buffer, size_t size, size_t* got = nullptr) const;

    template <typename T>
    bool tryRead(uint64_t addr, T& out) const
    {
        return read(addr, &out, sizeof(T));
    }

    // 枚举已提交且可读的区域（含类型，调用方按需过滤 MEM_PRIVATE 等）。
    // minSize/maxSize 用来跳过页表和超大纹理区，减少无谓读取。
    bool regions(std::vector<Region>& out,
                 uint64_t minSize = 0x1000,
                 uint64_t maxSize = 0x400000) const;

private:
    HANDLE handle_ = nullptr;
    DWORD pid_ = 0;
};

} // namespace platform

#endif // NTDLLMEMORY_H
