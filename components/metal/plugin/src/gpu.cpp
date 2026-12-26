#include <cstdio>
#include <time.h>
#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif
#if defined(__APPLE__)
#include <stdlib.h>
#endif
#include "hakios-metal/gpu.hpp"
#include "hakios-metal/pm4.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>

namespace hakios::metal {

namespace {
constexpr uint64_t kPage = 0x4000;  // Darwin's page; the driver rounds to its own (4 KB) inside it

MsmTimespec deadline(Transport& t, int64_t ns) {
    // the driver takes a deadline, not a length: a time of the clock that goes on while the machine sleeps
    // (mach_continuous_time, which is Darwin's CLOCK_MONOTONIC), as Linux's msm takes one of CLOCK_MONOTONIC
    if (ns < 0) {
        ns = 0;
    }
    int64_t at = t.nowNs() + ns;
    return MsmTimespec{at / 1000000000, at % 1000000000};
}
}  // namespace

int Gpu::param(uint32_t which, uint64_t* value) {
    MsmParam p{};
    p.pipe = kPipe3D;
    p.param = which;
    int e = t_->call(kGetParam, &p, sizeof(p));
    if (e == 0) {
        *value = p.value;
    }
    return e;
}

uint32_t Gpu::chipId() {
    uint64_t v = 0;
    return param(kParamChipId, &v) == 0 ? uint32_t(v) : 0;
}

uint64_t Gpu::faults() {
    uint64_t v = 0;
    return param(kParamFaults, &v) == 0 ? v : 0;
}

namespace {
// (boot-arg gpu_log=1: "tl: N" a buffer that took 3 ms or more to make, by step -- the kernel's GEM_NEW, its address,
// the mapping into this process -- in microseconds of the monotonic clock)
bool boPhasesOn() {
    static int on = -1;
    if (on < 0) {
        char args[1024] = {0};
        size_t size = sizeof(args) - 1;
#if defined(__APPLE__)
        on = sysctlbyname("kern.bootargs", args, &size, nullptr, 0) == 0 && strstr(args, "gpu_log=1") != nullptr;
#else
        (void)size, on = 0;
#endif
    }
    return on != 0;
}
uint64_t boNowUs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000u + uint64_t(ts.tv_nsec) / 1000u;
}
}  // namespace

namespace {
// the pool's bounds: the window server's own buffers come and go every frame; every other process that draws keeps less
uint64_t poolMaxBytes() {
#if defined(__APPLE__)
    static const uint64_t max = strcmp(getprogname(), "backboardd") == 0 ? 128ull << 20 : 16ull << 20;
    return max;
#else
    return 128ull << 20;
#endif
}
constexpr uint64_t kMaxPoolEntry = 16ull << 20;
constexpr size_t kMaxPoolCount = 256;
}  // namespace

std::unique_ptr<Bo> Gpu::newBo(uint64_t size, uint32_t flags, int* error, bool zero, bool* reused) {
    *error = 0;
    if (reused != nullptr) *reused = false;
    const uint64_t t0 = boNowUs();
    if (size == 0) {
        *error = EINVAL;
        return nullptr;
    }
    if (poolEnabled_) {
        const uint64_t want = (size + kPage - 1) & ~(kPage - 1);
        const uint64_t maxAccept = want >= 65536 ? want + (want >> 2) : want;
        PooledBo found{};
        bool hit = false;
        {
            std::lock_guard<std::mutex> g(poolLock_);
            size_t best = pool_.size();
            for (size_t i = pool_.size(); i > 0; --i) {
                const PooledBo& p = pool_[i - 1];
                if (p.flags != flags || p.size < want || p.size > maxAccept) continue;
                if (p.size == want) {
                    best = i - 1;
                    break;
                }
                if (best == pool_.size() || p.size < pool_[best].size) best = i - 1;
            }
            if (best != pool_.size()) {
                found = pool_[best];
                pool_.erase(pool_.begin() + ptrdiff_t(best));
                poolBytes_ -= found.size;
                hit = true;
            }
        }
        if (hit) {
            if (zero) memset(found.cpu, 0, found.size);
            std::unique_ptr<Bo> bo(new Bo(*this, found.handle, found.size, found.iova, found.cpu, false, flags));
            bo->counted_ = true;
            bo->poolable_ = true;
            allocated_ += found.size;
            if (reused != nullptr) *reused = true;
            return bo;
        }
    }
    MsmGemNew n{};
    n.size = (size + kPage - 1) & ~(kPage - 1);
    n.flags = flags;
    if ((*error = t_->call(kGemNew, &n, sizeof(n))) != 0) {
        return nullptr;
    }
    const uint64_t t1 = boNowUs();
    MsmGemInfo info{};
    info.handle = n.handle;
    info.info = kInfoGetIova;
    if ((*error = t_->call(kGemInfo, &info, sizeof(info))) != 0) {
        DrmGemClose c{n.handle, 0};
        t_->call(kGemClose, &c, sizeof(c));
        return nullptr;
    }
    const uint64_t t2 = boNowUs();
    void* cpu = nullptr;   // (mapped when first asked for: Bo::cpu)
    const uint64_t t3 = boNowUs();
    if (boPhasesOn() && t3 - t0 >= 3000) {
        fprintf(stderr, "tl: N %llu us for %llu KB: new %llu, address %llu, map %llu\n", (unsigned long long)(t3 - t0),
                (unsigned long long)(n.size >> 10), (unsigned long long)(t1 - t0), (unsigned long long)(t2 - t1),
                (unsigned long long)(t3 - t2));
    }
    std::unique_ptr<Bo> bo(new Bo(*this, n.handle, n.size, info.value, cpu, true, flags));
    bo->counted_ = true;
    bo->poolable_ = true;
    allocated_ += n.size;
    return bo;
}

std::atomic<void (*)(uint32_t)> gSurfaceWritten{nullptr};

std::unique_ptr<Bo> Gpu::surfaceBo(uint32_t surfaceId, SurfaceInfo* out, int* error) {
    HakiosSurface s{};
    s.surface = surfaceId;
    if ((*error = t_->call(kHakiosSurface, &s, sizeof(s))) != 0) {
        return nullptr;
    }
    MsmGemInfo info{};
    info.handle = s.handle;
    info.info = kInfoGetIova;
    if ((*error = t_->call(kGemInfo, &info, sizeof(info))) != 0) {
        DrmGemClose c{s.handle, 0};
        t_->call(kGemClose, &c, sizeof(c));
        return nullptr;
    }
    *out = SurfaceInfo{s.size, s.offset, s.rowBytes, s.width, s.height, s.pixelFormat, s.planes};
    std::unique_ptr<Bo> bo(new Bo(*this, s.handle, s.size, info.value, t_->map(s.handle, s.size)));
    bo->surface_ = true;
    bo->surfaceId_ = surfaceId;
    return bo;
}

void* Bo::cpu() const {
    void* p = cpu_.load(std::memory_order_acquire);
    return p != nullptr || !lazy_ ? p : gpu_.mapLazily(*this);
}

void* Gpu::mapLazily(const Bo& bo) {
    std::lock_guard<std::mutex> g(mapLock_);
    void* p = bo.cpu_.load(std::memory_order_acquire);
    if (p == nullptr && bo.lazy_) {
        p = t_->map(bo.handle_, bo.size_);
        bo.lazy_ = false;
        bo.cpu_.store(p, std::memory_order_release);
    }
    return p;
}

void Gpu::disown(Bo& bo) {
    {
        std::lock_guard<std::mutex> g(mapLock_);
        bo.lazy_ = false;   // (not mapped from now on: the handle is another's)
    }
    if (void* p = bo.cpu_.exchange(nullptr); p != nullptr) {
        t_->unmap(bo.handle_, p);
    }
    bo.owned_ = false;
    if (bo.counted_) {
        allocated_ -= bo.size_;
        bo.counted_ = false;
    }
}

void Gpu::disown(std::unique_ptr<Bo> bo) {
    if (bo != nullptr) disown(*bo);
}

Bo::~Bo() { gpu_.release(*this); }

void Gpu::release(Bo& bo) {
    if (!bo.owned_) {
        return;
    }
    if (bo.counted_) {
        allocated_ -= bo.size_;
        bo.counted_ = false;
    }
    void* mapped = bo.cpu_.load(std::memory_order_acquire);
    if (poolEnabled_ && bo.poolable_ && mapped != nullptr && bo.size_ <= kMaxPoolEntry) {
        std::vector<PooledBo> evict;
        bool kept = false;
        {
            std::lock_guard<std::mutex> g(poolLock_);
            if (!closing_) {
                pool_.push_back(PooledBo{bo.handle_, bo.flags_, bo.size_, bo.iova_, mapped});
                poolBytes_ += bo.size_;
                kept = true;
                while ((poolBytes_ > poolMaxBytes() || pool_.size() > kMaxPoolCount) && !pool_.empty()) {
                    evict.push_back(pool_.front());
                    poolBytes_ -= pool_.front().size;
                    pool_.erase(pool_.begin());
                }
            }
        }
        for (const PooledBo& e : evict) {
            t_->unmap(e.handle, e.cpu);
            DrmGemClose c{e.handle, 0};
            t_->call(kGemClose, &c, sizeof(c));
        }
        if (kept) {
            bo.cpu_.store(nullptr, std::memory_order_release);
            bo.owned_ = false;
            return;
        }
    }
    if (void* p = bo.cpu_.exchange(nullptr); p != nullptr) {
        t_->unmap(bo.handle_, p);
    }
    DrmGemClose c{bo.handle_, 0};
    t_->call(kGemClose, &c, sizeof(c));
}

Gpu::~Gpu() {
    {
        std::unique_lock<std::mutex> g(queuesLock_);
        queuesGone_.wait(g, [this] { return queues_ == 0; });
    }
    forgetSurfaceBuffers(this);
    std::vector<PooledBo> drain;
    {
        std::lock_guard<std::mutex> g(poolLock_);
        closing_ = true;
        drain.swap(pool_);
        poolBytes_ = 0;
    }
    for (const PooledBo& e : drain) {
        t_->unmap(e.handle, e.cpu);
        DrmGemClose c{e.handle, 0};
        t_->call(kGemClose, &c, sizeof(c));
    }
}

Gpu::QueueHold::QueueHold(Gpu& gpu) : gpu_(gpu) {
    std::lock_guard<std::mutex> g(gpu_.queuesLock_);
    gpu_.queues_++;
}

Gpu::QueueHold::~QueueHold() {
    // (told under the lock: once it is let go the Gpu may be destroyed, and nothing of it is touched after)
    std::lock_guard<std::mutex> g(gpu_.queuesLock_);
    if (--gpu_.queues_ == 0) gpu_.queuesGone_.notify_all();
}

int Gpu::newQueue(uint32_t priority, uint32_t* id) {
    MsmSubmitQueue q{0, priority, 0};
    int e = t_->call(kSubmitQueueNew, &q, sizeof(q));
    if (e == 0) {
        *id = q.id;
    }
    return e;
}

void Gpu::closeQueue(uint32_t id) {
    if (id != 0) {
        uint32_t q = id;
        t_->call(kSubmitQueueClose, &q, sizeof(q));
    }
}

int Gpu::submit(uint32_t queue, const Bo& commands, uint32_t offsetBytes, uint32_t words, const std::vector<BoUse>& uses,
                uint32_t* fence) {
    return submit(queue, commands, std::vector<std::pair<uint32_t, uint32_t>>{{offsetBytes, words}}, uses, fence);
}

int Gpu::submit(uint32_t queue, const Bo& commands, const std::vector<std::pair<uint32_t, uint32_t>>& runs, const std::vector<BoUse>& uses,
                uint32_t* fence) {
    // (each run is a CP_INDIRECT_BUFFER of its own in the kernel's ring, whose IB_SIZE holds 20 bits: a longer one would
    // run cut short, so it is refused here, as is a count the kernel would refuse)
    if (runs.empty() || runs.size() > kMaxSubmitCmds) {
        return EINVAL;
    }
    for (const auto& [offsetBytes, words] : runs) {
        if (words == 0 || words > pm4::kMaxIbWords || offsetBytes % 4 != 0 || offsetBytes + 4ull * words > commands.size()) {
            return EINVAL;
        }
    }
    // the command buffer is the first of the buffers; the others follow it once each, read or written
    bool tracked = false;
    std::vector<MsmSubmitBo> bos;
    bos.reserve(uses.size() + 1);
    bos.push_back(MsmSubmitBo{kSubmitBoRead, commands.handle(), commands.gpuAddress()});
    for (const BoUse& u : uses) {
        if (u.bo == &commands) {
            continue;
        }
        const uint32_t track = u.named && u.bo->surface_ ? uint32_t(kSubmitBoTrack) : 0u;
        tracked |= track != 0;
        bool seen = false;
        for (MsmSubmitBo& b : bos) {
            if (b.handle == u.bo->handle()) {
                b.flags |= track | (u.write ? kSubmitBoWrite : kSubmitBoRead);
                seen = true;
                break;
            }
        }
        if (!seen) {
            bos.push_back(MsmSubmitBo{track | (u.write ? kSubmitBoWrite : kSubmitBoRead), u.bo->handle(), u.bo->gpuAddress()});
        }
    }
    if (tracked) {
        // (one only read is left out: named so, the kernel would take it as drawn into. Its memory is the command
        // buffer's to keep, until all of it has run)
        bos.erase(std::remove_if(bos.begin() + 1, bos.end(), [](const MsmSubmitBo& b) { return b.flags == (kSubmitBoTrack | kSubmitBoRead); }), bos.end());
    }
    std::vector<MsmSubmitCmd> cmds(runs.size());
    for (size_t i = 0; i < runs.size(); i++) {
        cmds[i].type = kSubmitCmdBuf;
        cmds[i].submit_idx = 0;
        cmds[i].submit_offset = runs[i].first;
        cmds[i].size = runs[i].second * 4;
    }
    MsmGemSubmit s{};
    s.flags = kPipe3D;
    s.nr_bos = uint32_t(bos.size());
    s.nr_cmds = uint32_t(cmds.size());
    s.bos = uint64_t(uintptr_t(bos.data()));
    s.cmds = uint64_t(uintptr_t(cmds.data()));
    s.fence_fd = -1;
    s.queueid = queue;
    int e = t_->call(kGemSubmit, &s, sizeof(s));
    if (e == 0) {
        *fence = s.fence;
    }
    return e;
}

int Gpu::wait(uint32_t queue, uint32_t fence, int64_t timeoutNs) {
    MsmWaitFence w{};
    w.fence = fence;
    w.timeout = deadline(*t_, timeoutNs);
    w.queueid = queue;
    return t_->call(kWaitFence, &w, sizeof(w));
}

int Gpu::cpuPrep(const Bo& bo, uint32_t op, int64_t timeoutNs) {
    MsmGemCpuPrep p{bo.handle(), op, deadline(*t_, timeoutNs)};
    return t_->call(kGemCpuPrep, &p, sizeof(p));
}

void Gpu::cpuFini(const Bo& bo) {
    MsmGemCpuFini f{bo.handle()};
    t_->call(kGemCpuFini, &f, sizeof(f));
}

}  // namespace hakios::metal
