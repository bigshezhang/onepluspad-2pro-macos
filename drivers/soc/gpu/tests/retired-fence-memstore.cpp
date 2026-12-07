// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host verification of the shared read-only retired-fence page ABI (v2), Turnip lockless poll
// contract, and hang-containment / recovery / per-context loss semantics.
// Runs standalone without $BUILD; when compiled with -DGPU_TEST_WITH_A830FENCE against PianoA830,
// also exercises A830Fence::setFencePage(), signal(), forceComplete(), markLost(), clearLost(),
// and syncFencePage() with external lost/recovering gates.
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <atomic>
#include <thread>

#ifdef GPU_TEST_WITH_A830FENCE
#include "A830Fence.h"
#include "A830HostSched.h"
#include "A830Irq.h"
#include "Adreno830Status.h"
#else
#ifndef NATIVE_ADRENO_FENCE_PAGE_ABI
#define NATIVE_ADRENO_FENCE_PAGE_ABI 1
enum {
    NativeAdrenoFencePageType = 0x464Eu,
    NativeAdrenoFencePageMagic = (uint32_t)('F') << 24 | (uint32_t)('N') << 16 |
                                 (uint32_t)('C') << 8 | (uint32_t)('1'),
    NativeAdrenoFencePageVersion = 2u,
    NativeAdrenoFenceFlagLost = 1u << 0,
    NativeAdrenoFenceFlagPolling = 1u << 1,
    NativeAdrenoFenceFlagRecovering = 1u << 2,
};
struct NativeAdrenoAbiFencePage {
    uint32_t magic;
    uint32_t version;
    uint32_t retired;
    uint32_t flags;
    uint32_t epoch;
    uint32_t reserved;
};
#endif
#endif

static_assert(sizeof(NativeAdrenoAbiFencePage) == 24, "NativeAdrenoAbiFencePage must be 24 bytes");
static_assert(offsetof(NativeAdrenoAbiFencePage, magic) == 0, "magic offset");
static_assert(offsetof(NativeAdrenoAbiFencePage, version) == 4, "version offset");
static_assert(offsetof(NativeAdrenoAbiFencePage, retired) == 8, "retired offset");
static_assert(offsetof(NativeAdrenoAbiFencePage, flags) == 12, "flags offset");
static_assert(offsetof(NativeAdrenoAbiFencePage, epoch) == 16, "epoch offset");
static_assert(offsetof(NativeAdrenoAbiFencePage, reserved) == 20, "reserved offset");
static_assert(NativeAdrenoFencePageType == 0x464Eu, "fence page selector constant");
static_assert(NativeAdrenoFencePageMagic == 0x464E4331u, "FNC1 magic");
static_assert(NativeAdrenoFencePageVersion == 2u, "fence page ABI version 2");

namespace {

struct TurnipConnState {
    const NativeAdrenoAbiFencePage *page = nullptr;
    uint32_t fence_epoch = 0;
    uint64_t submitted = 1;
    bool device_lost = false;
};

static inline bool withinQuarterRing(uint32_t a, uint32_t b)
{
    uint32_t d = a - b;
    return d < 0x40000000u || d > 0xc0000000u;
}

// Exact mirror of Turnip's validate + epoch init in 0052-turnip-darwin-retired-fence-memstore.patch.
bool attachMappedPage(TurnipConnState *conn, const void *addr, size_t len)
{
    conn->page = nullptr;
    conn->fence_epoch = 0;
    if (!addr || len < sizeof(NativeAdrenoAbiFencePage))
        return false;
    const auto *fp = static_cast<const NativeAdrenoAbiFencePage *>(addr);
    if (__atomic_load_n(&fp->magic, __ATOMIC_ACQUIRE) != NativeAdrenoFencePageMagic)
        return false;
    if (__atomic_load_n(&fp->version, __ATOMIC_ACQUIRE) != NativeAdrenoFencePageVersion)
        return false;
    conn->page = fp;
    const uint32_t ep1 = __atomic_load_n(&fp->epoch, __ATOMIC_ACQUIRE);
    const uint32_t fl1 = __atomic_load_n(&fp->flags, __ATOMIC_ACQUIRE);
    const uint32_t ep2 = __atomic_load_n(&fp->epoch, __ATOMIC_ACQUIRE);
    if (fl1 == 0 && ep1 != 0 && ep1 == ep2)
        __atomic_store_n(&conn->fence_epoch, ep1, __ATOMIC_RELEASE);
    return true;
}

void syncConnEpoch(TurnipConnState *conn, uint32_t epoch)
{
    if (!epoch)
        return;
    uint32_t cur = __atomic_load_n(&conn->fence_epoch, __ATOMIC_RELAXED);
    while ((cur == 0u || static_cast<int32_t>(epoch - cur) > 0) &&
           !__atomic_compare_exchange_n(&conn->fence_epoch, &cur, epoch, true,
                                         __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {}
}

// Exact mirror of dw_fence_poll_memstore() in 0052-turnip-darwin-retired-fence-memstore.patch.
int pollMemstore(const TurnipConnState *conn, uint32_t fence)
{
    const NativeAdrenoAbiFencePage *fp = conn ? conn->page : nullptr;
    if (!fp || !fence || !__atomic_load_n(&conn->submitted, __ATOMIC_ACQUIRE))
        return -1;
    const uint32_t known_epoch = __atomic_load_n(&conn->fence_epoch, __ATOMIC_ACQUIRE);
    if (!known_epoch)
        return -1;
    const uint32_t epoch1 = __atomic_load_n(&fp->epoch, __ATOMIC_ACQUIRE);
    if (epoch1 != known_epoch)
        return -1;
    if (__atomic_load_n(&fp->flags, __ATOMIC_ACQUIRE) != 0)
        return -1;
    const uint32_t retired = __atomic_load_n(&fp->retired, __ATOMIC_ACQUIRE);
    const uint32_t flags2 = __atomic_load_n(&fp->flags, __ATOMIC_ACQUIRE);
    const uint32_t epoch2 = __atomic_load_n(&fp->epoch, __ATOMIC_ACQUIRE);
    if (flags2 != 0 || epoch2 != epoch1 || !retired)
        return -1;
    if (!withinQuarterRing(retired, fence))
        return -1;
    return static_cast<int32_t>(retired - fence) >= 0 ? 1 : 0;
}

void publishMonotonic(volatile NativeAdrenoAbiFencePage *page, uint32_t seq, uint32_t flags, bool force = false)
{
    if (force) {
        __atomic_store_n(&page->retired, seq, __ATOMIC_RELEASE);
    } else if (seq != 0u) {
        uint32_t cur = __atomic_load_n(&page->retired, __ATOMIC_RELAXED);
        while ((cur == 0u || static_cast<int32_t>(seq - cur) > 0) &&
               !__atomic_compare_exchange_n(&page->retired, &cur, seq, true, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {}
    }
    __atomic_store_n(&page->flags, flags, __ATOMIC_RELEASE);
}

void bumpEpoch(volatile NativeAdrenoAbiFencePage *page)
{
    uint32_t next = __atomic_add_fetch(&page->epoch, 1u, __ATOMIC_RELEASE);
    if (next == 0u)
        __atomic_add_fetch(&page->epoch, 1u, __ATOMIC_RELEASE);
}

void testValidationAndFlags()
{
    NativeAdrenoAbiFencePage page{};
    TurnipConnState conn{};
    assert(!attachMappedPage(&conn, nullptr, 4096));
    assert(!attachMappedPage(&conn, &page, sizeof(page) - 1));
    assert(!attachMappedPage(&conn, &page, sizeof(page))); // zero magic

    page.magic = NativeAdrenoFencePageMagic;
    page.version = 1; // legacy v1 without epoch/recovering must be rejected
    assert(!attachMappedPage(&conn, &page, 4096));

    page.version = 3; // incompatible future version
    assert(!attachMappedPage(&conn, &page, 4096));

    page.version = NativeAdrenoFencePageVersion;
    page.epoch = 1;
    page.retired = 10;
    page.flags = 0;
    assert(attachMappedPage(&conn, &page, 4096));
    assert(conn.page == &page);
    assert(conn.fence_epoch == 1);

    // Null state or fence 0 always falls back to WaitFence (-1).
    assert(pollMemstore(nullptr, 1) == -1);
    assert(pollMemstore(&conn, 0) == -1);

    // Lost, Polling, and Recovering flags all force fallback (-1); clearing restores fast path.
    page.flags = NativeAdrenoFenceFlagLost;
    assert(pollMemstore(&conn, 10) == -1);
    assert(pollMemstore(&conn, 11) == -1);

    page.flags = NativeAdrenoFenceFlagPolling;
    assert(pollMemstore(&conn, 10) == -1);
    assert(pollMemstore(&conn, 11) == -1);

    page.flags = NativeAdrenoFenceFlagRecovering;
    assert(pollMemstore(&conn, 10) == -1);
    assert(pollMemstore(&conn, 11) == -1);

    page.flags = 0;
    assert(pollMemstore(&conn, 9) == 1);
    assert(pollMemstore(&conn, 10) == 1);
    assert(pollMemstore(&conn, 11) == 0);

    // Connection opened while recovering starts with fence_epoch == 0 until kernel WaitFence confirms.
    page.flags = NativeAdrenoFenceFlagRecovering;
    TurnipConnState connDuringRec{};
    assert(attachMappedPage(&connDuringRec, &page, 4096));
    assert(connDuringRec.fence_epoch == 0);
    page.flags = 0;
    assert(pollMemstore(&connDuringRec, 10) == -1);
    syncConnEpoch(&connDuringRec, page.epoch);
    assert(pollMemstore(&connDuringRec, 10) == 1);
}

void testHangContainmentAndEpochResync()
{
    // Simulate two connections: culprit (hangs GPU) and innocent (replayed and stays alive).
    NativeAdrenoAbiFencePage page{};
    page.version = NativeAdrenoFencePageVersion;
    page.retired = 100;
    page.flags = 0;
    page.epoch = 1;
    page.magic = NativeAdrenoFencePageMagic;

    TurnipConnState culpritConn{}, innocentConn{};
    assert(attachMappedPage(&culpritConn, &page, 4096));
    assert(attachMappedPage(&innocentConn, &page, 4096));
    assert(pollMemstore(&culpritConn, 100) == 1);
    assert(pollMemstore(&innocentConn, 100) == 1);

    bool culpritKernelLost = false;
    bool innocentKernelLost = false;

    auto waitWithFallback = [&](TurnipConnState *conn, bool *kernelContextLost, uint32_t fence) -> int {
        if (conn->device_lost)
            return -2; // VK_ERROR_DEVICE_LOST
        const int fast = pollMemstore(conn, fence);
        if (fast == 1)
            return 1; // fast-path VK_SUCCESS
        if (fast == 0)
            return 0; // fast-path VK_TIMEOUT
        // Fallback to kernel WaitFence: snapshot pre_epoch & pre_flags before kernel call.
        const uint32_t pre_epoch = __atomic_load_n(&page.epoch, __ATOMIC_ACQUIRE);
        const bool can_sync = (__atomic_load_n(&page.flags, __ATOMIC_ACQUIRE) == 0);
        // Kernel AGXDeviceUserClient::waitFence / NativeAdrenoSubmit::wait semantics:
        if ((__atomic_load_n(&page.flags, __ATOMIC_ACQUIRE) & NativeAdrenoFenceFlagLost) != 0) {
            conn->device_lost = true;
            return -2;
        }
        if ((__atomic_load_n(&page.flags, __ATOMIC_ACQUIRE) & NativeAdrenoFenceFlagRecovering) != 0)
            return 0; // kIOReturnTimeout while recovering
        if (*kernelContextLost) {
            conn->device_lost = true;
            return -2; // NativeAdrenoReturnNotResponding -> VK_ERROR_DEVICE_LOST
        }
        const uint32_t cur = __atomic_load_n(&page.retired, __ATOMIC_ACQUIRE);
        if (static_cast<int32_t>(cur - fence) >= 0) {
            if (can_sync && pre_epoch)
                syncConnEpoch(conn, pre_epoch);
            return 2; // kernel WaitFence KERN_SUCCESS
        }
        return 0;
    };

    // 1. Recovery begins: Recovering flag closes fast path for everyone.
    publishMonotonic(&page, 100, NativeAdrenoFenceFlagRecovering);
    assert(pollMemstore(&culpritConn, 100) == -1);
    assert(pollMemstore(&innocentConn, 100) == -1);
    assert(waitWithFallback(&culpritConn, &culpritKernelLost, 101) == 0);
    assert(waitWithFallback(&innocentConn, &innocentKernelLost, 102) == 0);

    // 2. Plan isolates culprit: loseContext() -> bumpEpoch(), then S6 restarts CP and retires
    // culprit's CP_NOP fence 101 and replayed innocent fence 102 while Recovering is still set.
    culpritKernelLost = true;
    bumpEpoch(&page);
    publishMonotonic(&page, 102, NativeAdrenoFenceFlagRecovering);
    assert(pollMemstore(&culpritConn, 101) == -1);
    assert(pollMemstore(&innocentConn, 102) == -1);

    // 3. Recovery ends (reopen + orphan reap complete): Recovering clears, flags == 0.
    publishMonotonic(&page, 102, 0u);

    // Culprit MUST NOT mistake retired=102 for VK_SUCCESS: epoch mismatch forces WaitFence -> DEVICE_LOST.
    assert(pollMemstore(&culpritConn, 101) == -1);
    assert(waitWithFallback(&culpritConn, &culpritKernelLost, 101) == -2);
    assert(culpritConn.device_lost);
    assert(culpritConn.fence_epoch == 1); // never advanced

    // Innocent falls back once to WaitFence, gets KERN_SUCCESS, resyncs epoch to 2, then resumes fast path.
    assert(pollMemstore(&innocentConn, 102) == -1);
    assert(waitWithFallback(&innocentConn, &innocentKernelLost, 102) == 2);
    assert(!innocentConn.device_lost);
    assert(innocentConn.fence_epoch == 2);
    assert(pollMemstore(&innocentConn, 102) == 1);
    assert(pollMemstore(&innocentConn, 103) == 0);

    // 4. Orphan slot reclaimed and a brand-new connection mounts after recovery: immediately active at epoch 2.
    TurnipConnState newConn{};
    assert(attachMappedPage(&newConn, &page, 4096));
    assert(newConn.fence_epoch == 2);
    assert(pollMemstore(&newConn, 102) == 1);
}

void testSeqnoWraparoundAndMonotonicity()
{
    NativeAdrenoAbiFencePage page{
        NativeAdrenoFencePageMagic, NativeAdrenoFencePageVersion, 0xFFFFFFFDu, 0u, 1u, 0u};
    TurnipConnState conn{};
    assert(attachMappedPage(&conn, &page, sizeof(page)));

    assert(pollMemstore(&conn, 0xFFFFFFFDu) == 1);
    assert(pollMemstore(&conn, 0xFFFFFFFEu) == 0);
    assert(pollMemstore(&conn, 0xFFFFFFFFu) == 0);
    assert(pollMemstore(&conn, 0x00000001u) == 0);

    // Advance across UINT32_MAX -> 0 -> 2.
    publishMonotonic(&page, 0x00000002u, 0u);
    assert(pollMemstore(&conn, 0xFFFFFFFDu) == 1);
    assert(pollMemstore(&conn, 0xFFFFFFFFu) == 1);
    assert(pollMemstore(&conn, 0x00000001u) == 1);
    assert(pollMemstore(&conn, 0x00000002u) == 1);
    assert(pollMemstore(&conn, 0x00000003u) == 0);

    // Stale pre-wrap seqno after crossing 0 must not regress retired.
    publishMonotonic(&page, 0xFFFFFFFFu, 0u);
    assert(page.retired == 0x00000002u);

    // Quarter-ring window (aligned with v0.6.2 2^31 fence aging): fences outside +/-2^30
    // fall back to kernel WaitFence (-1) so aged-out fences hit kIOReturnBadArgument -> aged_out.
    publishMonotonic(&page, 0x80000005u, 0u, true);
    assert(pollMemstore(&conn, 0x40000006u) == 1);   // diff = 0x3FFFFFFF (retired)
    assert(pollMemstore(&conn, 0x40000005u) == -1);  // diff = 0x40000000 (fallback)
    assert(pollMemstore(&conn, 0x00000006u) == -1);  // diff = 0x7FFFFFFF (fallback)
    assert(pollMemstore(&conn, 0x00000005u) == -1);  // diff = 0x80000000 (fallback)
    assert(pollMemstore(&conn, 0xC0000005u) == -1);  // diff = 0xC0000000 (fallback)
    assert(pollMemstore(&conn, 0xC0000004u) == 0);   // diff = 0xC0000001 (pending)

    // Epoch wraparound skips 0 so fence_epoch == 0 remains reserved for "unverified".
    page.epoch = 0xFFFFFFFFu;
    bumpEpoch(&page);
    assert(page.epoch == 1u);
}

void testReadOnlySharedPageAndConcurrency()
{
    const size_t pageSize = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    assert(pageSize >= 4096);

    FILE *tmp = tmpfile();
    assert(tmp != nullptr);
    const int fd = fileno(tmp);
    assert(ftruncate(fd, static_cast<off_t>(pageSize)) == 0);

    void *rwMap = mmap(nullptr, pageSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    void *roMap = mmap(nullptr, pageSize, PROT_READ, MAP_SHARED, fd, 0);
    assert(rwMap != MAP_FAILED && roMap != MAP_FAILED);

    auto *kPage = static_cast<volatile NativeAdrenoAbiFencePage *>(rwMap);
    memset(rwMap, 0, pageSize);
    __atomic_store_n(&kPage->version, NativeAdrenoFencePageVersion, __ATOMIC_RELAXED);
    __atomic_store_n(&kPage->retired, 0xFFFFF000u, __ATOMIC_RELAXED);
    __atomic_store_n(&kPage->flags, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&kPage->epoch, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&kPage->reserved, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&kPage->magic, NativeAdrenoFencePageMagic, __ATOMIC_RELEASE);

    TurnipConnState conn{};
    assert(attachMappedPage(&conn, roMap, pageSize));
    assert(pollMemstore(&conn, 0xFFFFF000u) == 1);
    assert(pollMemstore(&conn, 0xFFFFF001u) == 0);

    constexpr uint32_t kSteps = 100000;
    const uint32_t startSeq = 0xFFFFF000u;
    std::atomic<bool> done{false};
    std::thread reader([&] {
        uint32_t lastSeen = startSeq;
        while (!done.load(std::memory_order_acquire)) {
            const uint32_t r = __atomic_load_n(&conn.page->retired, __ATOMIC_ACQUIRE);
            assert(static_cast<int32_t>(r - lastSeen) >= 0);
            if (r != 0)
                assert(pollMemstore(&conn, r) == 1);
            lastSeen = r;
        }
    });

    for (uint32_t i = 1; i <= kSteps; ++i) {
        const uint32_t seq = startSeq + i;
        publishMonotonic(kPage, seq, 0u);
    }
    done.store(true, std::memory_order_release);
    reader.join();

    const uint32_t finalSeq = startSeq + kSteps;
    assert(pollMemstore(&conn, finalSeq) == 1);
    assert(pollMemstore(&conn, finalSeq + 1u) == 0);

    // Lost transition immediately propagates to RO mapping.
    __atomic_or_fetch(&kPage->flags, NativeAdrenoFenceFlagLost, __ATOMIC_RELEASE);
    assert(pollMemstore(&conn, finalSeq) == -1);

    assert(munmap(roMap, pageSize) == 0);
    assert(munmap(rwMap, pageSize) == 0);
    fclose(tmp);
}

#ifdef GPU_TEST_WITH_A830FENCE
void testRealA830FencePublication()
{
    uint32_t memptrs[1024]{};
    memptrs[1] = 0xFFFFFFFEu;
    uint32_t extLost = 0;
    uint32_t extRec = 0;

    A830Fence fence;
    A830FenceConfig cfg{};
    cfg.memptrs = memptrs;
    cfg.irq = nullptr; // no IRQ -> polling() is true
    assert(fence.start(cfg) == kIOReturnSuccess);

    NativeAdrenoAbiFencePage page{};
    fence.setFencePage(&page, &extLost, &extRec);
    TurnipConnState conn{};
    assert(attachMappedPage(&conn, &page, sizeof(page)));
    assert(page.retired == 0xFFFFFFFEu);
    assert(page.epoch == 1u);
    assert((page.flags & NativeAdrenoFenceFlagPolling) != 0);
    assert(pollMemstore(&conn, 0xFFFFFFFEu) == -1); // polling falls back

    // Advance memptrs across wraparound and signal.
    __atomic_store_n(&memptrs[1], 0x00000003u, __ATOMIC_RELEASE);
    fence.signal();
    assert(__atomic_load_n(&page.retired, __ATOMIC_ACQUIRE) == 0x00000003u);

    // External recovery gate must NOT be clobbered by signal(), clearLost(), or forceComplete().
    __atomic_store_n(&extRec, 1u, __ATOMIC_RELEASE);
    fence.syncFencePage();
    assert((__atomic_load_n(&page.flags, __ATOMIC_ACQUIRE) & NativeAdrenoFenceFlagRecovering) != 0);

    fence.markLost();
    assert((__atomic_load_n(&page.flags, __ATOMIC_ACQUIRE) & NativeAdrenoFenceFlagLost) != 0);
    assert((__atomic_load_n(&page.flags, __ATOMIC_ACQUIRE) & NativeAdrenoFenceFlagRecovering) != 0);

    fence.clearLost();
    assert((__atomic_load_n(&page.flags, __ATOMIC_ACQUIRE) & NativeAdrenoFenceFlagLost) == 0);
    assert((__atomic_load_n(&page.flags, __ATOMIC_ACQUIRE) & NativeAdrenoFenceFlagRecovering) != 0);

    fence.forceComplete(0x00000042u);
    assert(__atomic_load_n(&page.retired, __ATOMIC_ACQUIRE) == 0x00000042u);
    assert((__atomic_load_n(&page.flags, __ATOMIC_ACQUIRE) & NativeAdrenoFenceFlagRecovering) != 0);

    fence.signal();
    assert((__atomic_load_n(&page.flags, __ATOMIC_ACQUIRE) & NativeAdrenoFenceFlagRecovering) != 0);

    // Clearing extRec + syncFencePage() clears Recovering.
    __atomic_store_n(&extRec, 0u, __ATOMIC_RELEASE);
    fence.syncFencePage();
    assert((__atomic_load_n(&page.flags, __ATOMIC_ACQUIRE) & NativeAdrenoFenceFlagRecovering) == 0);

    // External lost gate also reflects into page->flags even if A830Fence::lost_ is false.
    __atomic_store_n(&extLost, 1u, __ATOMIC_RELEASE);
    fence.syncFencePage();
    assert((__atomic_load_n(&page.flags, __ATOMIC_ACQUIRE) & NativeAdrenoFenceFlagLost) != 0);
    __atomic_store_n(&extLost, 0u, __ATOMIC_RELEASE);
    fence.syncFencePage();
    assert((__atomic_load_n(&page.flags, __ATOMIC_ACQUIRE) & NativeAdrenoFenceFlagLost) == 0);

    fence.setFencePage(nullptr);
    fence.stopWatchdog();
    a830HostShutdown();
}
#endif

} // namespace

void testRolloverAndQuarterRingFallback()
{
    NativeAdrenoAbiFencePage page{};
    page.magic = NativeAdrenoFencePageMagic;
    page.version = NativeAdrenoFencePageVersion;
    page.epoch = 1;
    page.retired = 0;
    page.flags = 0;

    TurnipConnState conn{};
    assert(attachMappedPage(&conn, &page, 4096));

    // Before any submission or while retired == 0, always fall back to kernel WaitFence (-1).
    conn.submitted = 0;
    page.retired = 10;
    assert(pollMemstore(&conn, 5) == -1);
    conn.submitted = 1;
    page.retired = 0;
    assert(pollMemstore(&conn, 1) == -1);

    // Reserved fence 0 must never overwrite a high pre-wrap retired fence on !force.
    publishMonotonic(&page, 0xfffffffeu, 0);
    assert(page.retired == 0xfffffffeu);
    publishMonotonic(&page, 0u, 0, false);
    assert(page.retired == 0xfffffffeu);

    // Wrap 0xffffffff -> 1 skipping reserved 0.
    publishMonotonic(&page, 0xffffffffu, 0);
    assert(page.retired == 0xffffffffu);
    assert(pollMemstore(&conn, 0xfffffffeu) == 1);
    assert(pollMemstore(&conn, 0xffffffffu) == 1);
    assert(pollMemstore(&conn, 1u) == 0);
    publishMonotonic(&page, 1u, 0);
    assert(page.retired == 1u);
    assert(pollMemstore(&conn, 0xffffffffu) == 1);
    assert(pollMemstore(&conn, 1u) == 1);
    assert(pollMemstore(&conn, 2u) == 0);

    // Fences outside the quarter-ring window (approaching or past 2^31 aging) must fall back (-1).
    page.retired = 0x50000000u;
    assert(pollMemstore(&conn, 0x10000001u) == 1);   // diff = 0x3fffffff < 2^30
    assert(pollMemstore(&conn, 0x10000000u) == -1);  // diff = 0x40000000 -> kernel fallback
    assert(pollMemstore(&conn, 0xd0000000u) == -1);  // diff = 0x80000000 -> kernel fallback (aged_out)
    assert(pollMemstore(&conn, 0x90000000u) == -1);  // diff = 0xc0000000 -> kernel fallback
    assert(pollMemstore(&conn, 0x8fffffffu) == 0);   // diff = 0xc0000001 -> pending within quarter-ring
}

int main()
{
    testValidationAndFlags();
    testRolloverAndQuarterRingFallback();
    testHangContainmentAndEpochResync();
    testSeqnoWraparoundAndMonotonicity();
    testReadOnlySharedPageAndConcurrency();
#ifdef GPU_TEST_WITH_A830FENCE
    testRealA830FencePublication();
#endif
    printf("PASS: gpu-retired-fence-memstore (ABI v2, hang-containment/epoch, wraparound, RO shared page, concurrency%s)\n",
#ifdef GPU_TEST_WITH_A830FENCE
           ", A830Fence"
#else
           ""
#endif
    );
    return 0;
}
