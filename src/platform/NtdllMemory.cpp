#include "src/platform/NtdllMemory.h"

#include <winternl.h>

namespace {

using NtOpenProcessFn = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PCLIENT_ID);
using NtReadVirtualMemoryFn = NTSTATUS(NTAPI*)(HANDLE, PVOID, PVOID, SIZE_T, PSIZE_T);
using NtQueryVirtualMemoryFn = NTSTATUS(NTAPI*)(HANDLE, PVOID, ULONG, PVOID, SIZE_T, PSIZE_T);

struct NtdllApi {
    NtOpenProcessFn openProcess = nullptr;
    NtReadVirtualMemoryFn readVirtualMemory = nullptr;
    NtQueryVirtualMemoryFn queryVirtualMemory = nullptr;

    bool complete() const
    {
        return openProcess && readVirtualMemory && queryVirtualMemory;
    }
};

// 运行时解析，避免在导入表里出现 Nt* 条目。
// ntdll 由系统保证已加载，这里只取模块基址，不做 LoadLibrary。
const NtdllApi& api()
{
    static const NtdllApi resolved = [] {
        NtdllApi out;
        HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
        if (!ntdll) return out;
        out.openProcess = reinterpret_cast<NtOpenProcessFn>(
            ::GetProcAddress(ntdll, "NtOpenProcess"));
        out.readVirtualMemory = reinterpret_cast<NtReadVirtualMemoryFn>(
            ::GetProcAddress(ntdll, "NtReadVirtualMemory"));
        out.queryVirtualMemory = reinterpret_cast<NtQueryVirtualMemoryFn>(
            ::GetProcAddress(ntdll, "NtQueryVirtualMemory"));
        return out;
    }();
    return resolved;
}

constexpr ULONG kMemoryBasicInformation = 0;

bool readableProtect(DWORD protect)
{
    switch (protect & 0xFF) {
    case PAGE_READONLY:
    case PAGE_READWRITE:
    case PAGE_WRITECOPY:
    case PAGE_EXECUTE_READ:
    case PAGE_EXECUTE_READWRITE:
    case PAGE_EXECUTE_WRITECOPY:
        return true;
    default:
        return false;
    }
}

} // namespace

namespace platform {

bool NtdllMemory::available()
{
    return api().complete();
}

NtdllMemory::~NtdllMemory()
{
    close();
}

void NtdllMemory::close()
{
    if (handle_) {
        ::CloseHandle(handle_);
        handle_ = nullptr;
    }
    pid_ = 0;
}

bool NtdllMemory::open(DWORD pid)
{
    close();
    if (pid == 0 || !available()) return false;

    // winternl.h 里是花括号宏，不能带 :: 前缀
    OBJECT_ATTRIBUTES attributes;
    InitializeObjectAttributes(&attributes, nullptr, 0, nullptr, nullptr);

    CLIENT_ID clientId;
    clientId.UniqueProcess = reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(pid));
    clientId.UniqueThread = nullptr;

    HANDLE handle = nullptr;
    const NTSTATUS status = api().openProcess(
        &handle, PROCESS_VM_READ | PROCESS_QUERY_INFORMATION, &attributes, &clientId);
    if (status < 0 || !handle) return false;

    handle_ = handle;
    pid_ = pid;
    return true;
}

bool NtdllMemory::read(uint64_t addr, void* buffer, size_t size, size_t* got) const
{
    if (got) *got = 0;
    if (!handle_ || addr == 0 || !buffer || size == 0) return false;

    SIZE_T bytes = 0;
    const NTSTATUS status = api().readVirtualMemory(
        handle_, reinterpret_cast<PVOID>(addr), buffer, size, &bytes);
    if (got) *got = static_cast<size_t>(bytes);

    // STATUS_PARTIAL_COPY(0x8000000D) 时 status < 0，但 bytes 字节已经拷进来
    return status >= 0 ? bytes == size : bytes > 0;
}

bool NtdllMemory::regions(std::vector<Region>& out, uint64_t minSize, uint64_t maxSize) const
{
    out.clear();
    if (!handle_) return false;

    uint64_t address = 0;
    MEMORY_BASIC_INFORMATION info;

    while (api().queryVirtualMemory(handle_, reinterpret_cast<PVOID>(address),
                                    kMemoryBasicInformation, &info, sizeof(info), nullptr) >= 0) {
        if (info.RegionSize == 0) break;

        const uint64_t base = reinterpret_cast<uint64_t>(info.BaseAddress);
        const uint64_t size = static_cast<uint64_t>(info.RegionSize);

        if (info.State == MEM_COMMIT
            && readableProtect(info.Protect)
            && !(info.Protect & (PAGE_GUARD | PAGE_NOACCESS))
            && size >= minSize && size <= maxSize) {
            Region region;
            region.base = base;
            region.size = size;
            region.protect = info.Protect;
            region.type = info.Type;
            out.push_back(region);
        }

        const uint64_t next = base + size;
        if (next <= address) break;
        address = next;
    }

    return !out.empty();
}

} // namespace platform
