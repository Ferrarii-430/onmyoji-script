#include "Dx11EntityScanner.h"

#include "src/game/GameContext.h"

Dx11EntityScanner& Dx11EntityScanner::instance()
{
    static Dx11EntityScanner inst;
    return inst;
}

Dx11EntityScanner::~Dx11EntityScanner()
{
    close();
}

bool Dx11EntityScanner::mapForPid(DWORD pid)
{
    close();

    const std::wstring name = game::entitySharedName(pid);
    mapping_ = OpenFileMappingW(FILE_MAP_READ, FALSE, name.c_str());
    if (!mapping_) return false;

    view_ = static_cast<const Dx11EntityShared*>(
        MapViewOfFile(mapping_, FILE_MAP_READ, 0, 0, sizeof(Dx11EntityShared)));
    if (!view_) {
        CloseHandle(mapping_);
        mapping_ = nullptr;
        return false;
    }

    // 头部校验：magic/version 必须匹配，否则视为协议不兼容（DLL 版本过旧）
    if (view_->magic != DX11_ENTITY_MAGIC
        || view_->version != DX11_ENTITY_VERSION) {
        UnmapViewOfFile(view_);
        CloseHandle(mapping_);
        view_ = nullptr;
        mapping_ = nullptr;
        return false;
    }

    pid_ = pid;
    lastSequence_ = view_->sequence;
    return true;
}

bool Dx11EntityScanner::ensureOpen(DWORD pid)
{
    if (pid == 0) return false;
    if (view_ && pid_ == pid) return true;
    return mapForPid(pid);
}

void Dx11EntityScanner::close()
{
    if (view_) {
        UnmapViewOfFile(view_);
        view_ = nullptr;
    }
    if (mapping_) {
        CloseHandle(mapping_);
        mapping_ = nullptr;
    }
    pid_ = 0;
    lastSequence_ = 0;
}

Dx11EntityScanner::Snapshot Dx11EntityScanner::readCurrent()
{
    Snapshot snap;
    if (!view_) return snap;

    // sequence 读前/读后一致才接受，避免读到写入中途的撕裂帧
    for (int attempt = 0; attempt < 4; ++attempt) {
        const uint32_t seqBefore = view_->sequence;
        const Dx11EntityShared frame = *view_;
        const uint32_t seqAfter = view_->sequence;
        if (seqBefore != seqAfter || frame.sequence != seqBefore) continue;

        snap.sequence = frame.sequence;
        snap.status = frame.status;
        snap.scanMs = frame.scanMs;
        snap.trackTotal = frame.trackTotal;
        snap.beanNum = frame.beanNum;
        snap.chooseIndex = frame.chooseIndex;
        snap.options.clear();
        for (uint32_t i = 0; i < frame.optionCount && i < 4; ++i) {
            snap.options.push_back(frame.optionIds[i]);
        }
        if (frame.status == 0 && frame.magic == DX11_ENTITY_MAGIC) {
            const uint32_t count = qMin(frame.entityCount,
                uint32_t(DX11_ENTITY_CAPACITY));
            snap.entities.reserve(count);
            for (uint32_t i = 0; i < count; ++i) {
                const auto& e = frame.entities[i];
                Entity out;
                out.addr = e.addr;
                out.x = e.x;
                out.y = e.y;
                out.vx = e.vx;
                out.heroId = e.heroId;
                out.obs = e.obs;
                snap.entities.push_back(out);
            }
        }
        return snap;
    }
    return snap;
}

bool Dx11EntityScanner::poll(Snapshot& out)
{
    if (!view_) return false;
    Snapshot snap = readCurrent();
    if (snap.sequence == lastSequence_) return false;
    lastSequence_ = snap.sequence;
    out = snap;
    return true;
}
