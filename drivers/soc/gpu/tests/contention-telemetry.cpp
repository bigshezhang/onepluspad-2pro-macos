// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "A830Fence.h"
#include "A830HostSched.h"
#include "Adreno830Status.h"
#include "NativeAdrenoFenceSeq.h"
#include "NativeAdrenoRing.h"

#include <atomic>
#include <cassert>
#include <thread>

namespace {
constexpr uint64_t ms=1000000;

struct Rig {
    uint32_t memptrs[16]{};
    A830Fence fence;

    explicit Rig(uint32_t initial)
    {
        memptrs[1]=initial;
        assert(fence.start({memptrs,nullptr,0,0,0})==kIOReturnSuccess);
    }

    void complete(uint32_t seq,uint64_t time,bool polled=false)
    {
        __atomic_store_n(&memptrs[1],seq,__ATOMIC_RELEASE);
        fence.queueCompleted(time,polled);
    }

    void submit(uint32_t seq,uint64_t time,uint32_t source)
    {
        fence.queueSubmitted(seq,time,source);
        A830Fence::noteSubmitted(&fence,seq,A830Fence::retiredWatermark(&fence));
    }

    Adreno830ContentionSnapshot take(uint64_t now)
    {
        Adreno830StatusQueue queue{};
        fence.takeQueueAt(&queue,now);
        return fence.takeContention(queue);
    }
};

void windows()
{
    Rig rig(UINT32_MAX-1);
    const uint64_t t=(uint64_t(1)<<40)-ms;
    rig.submit(UINT32_MAX,t,NativeAdrenoRingSourceExternal);
    rig.submit(1,t+2*ms,NativeAdrenoRingSourceRender);
    auto sample=rig.take(t+3*ms);
    assert(sample.inflight_cur==2 && sample.inflight_max==2);
    assert(!sample.rs_samples && !sample.ext_samples && !sample.polled_samples);

    rig.complete(UINT32_MAX,t+10*ms);
    rig.complete(1,t+13*ms,true);
    sample=rig.take(t+14*ms);
    assert(sample.fw_max_ms==8 && sample.fw_n4_count==1);
    assert(sample.rs_samples==1 && sample.ext_samples==1 && sample.polled_samples==1);
    assert(!sample.inflight_cur && sample.inflight_max==2);

    const auto idle=rig.take(t+15*ms);
    assert(!idle.fw_max_ms && !idle.inflight_cur && !idle.inflight_max);
    assert(idle.fw_n4_count==1 && idle.rs_samples==1 && idle.ext_samples==1 && idle.polled_samples==1);
    assert(idle.sample_abs_time>=sample.sample_abs_time);

    rig.submit(2,t+20*ms,NativeAdrenoRingSourceExternal);
    rig.submit(3,t+21*ms,NativeAdrenoRingSourceRender);
    rig.complete(2,t+25*ms);
    rig.complete(3,t+26*ms);
    sample=rig.take(t+27*ms);
    assert(sample.fw_max_ms==4 && sample.fw_n4_count==1);
    assert(sample.rs_samples==2 && sample.ext_samples==2 && sample.polled_samples==1);

    rig.submit(4,t+28*ms,NativeAdrenoRingSourceKernel);
    rig.complete(4,t+29*ms,true);
    sample=rig.take(t+30*ms);
    assert(sample.rs_samples==2 && sample.ext_samples==2 && sample.polled_samples==2);

    // The two legacy exchanges can take the fw count and peak in different windows.
    Adreno830StatusQueue split{};
    split.fw_peak_us=4001;
    assert(rig.fence.takeContention(split).fw_max_ms==5);
}

void failedHandoffs()
{
    enum class Mode {normal,failBarrier,failDoorbell,completeOnDoorbell};
    struct Peer {Mode mode;Rig &rig;uint32_t finish=3;};
    for (const Mode failure:{Mode::failBarrier,Mode::failDoorbell}) {
        Rig rig(0);
        Peer peer{failure,rig};
        NativeAdrenoRing ring;
        uint32_t words[2048]{};
        const NativeAdrenoRingIo io={
            &peer,
            [](void *cookie,uint32_t,uint32_t) -> int {
                auto &p=*static_cast<Peer *>(cookie);
                if(p.mode==Mode::completeOnDoorbell)
                    p.rig.complete(p.finish,a830Now());
                return p.mode==Mode::failDoorbell;
            },
            [](void *,uint32_t,uint32_t *value) -> int {*value=0;return 0;},
            [](void *cookie) -> int {return static_cast<Peer *>(cookie)->mode==Mode::failBarrier;},
            nullptr,nullptr,nullptr
        };
        const NativeAdrenoRingCache cache{};
        const NativeAdrenoRingWaiter waiter={&rig.fence,A830Fence::ringWaiter,A830Fence::ringStamp,
            A830Fence::retiredWatermark,A830Fence::noteSubmitted};
        assert(ring.attach(&io,&cache,words,sizeof words,0x200000,rig.memptrs,sizeof rig.memptrs,0x300000)==kIOReturnSuccess);
        ring.setWaiter(&waiter);

        const uint32_t word=0;
        uint32_t seq=0;
        assert(ring.submit(&word,1,&seq)==kIOReturnIOError && seq==0 && ring.lastSubmitted()==0);
        auto sample=rig.take(a830Now());
        assert(sample.inflight_cur==0 && sample.inflight_max==0);

        peer.mode=Mode::normal;
        uint32_t last=0;
        rig.fence.queueSkip(0);
        assert(ring.recover(&last)==kIOReturnSuccess && last==0);
        sample=rig.take(a830Now());
        assert(sample.inflight_cur==0 && sample.inflight_max==0);
        assert(ring.submit(&word,1,&seq)==kIOReturnSuccess && seq==1);
        assert(ring.submit(&word,1,&seq)==kIOReturnSuccess && seq==2);
        sample=rig.take(a830Now());
        assert(sample.inflight_cur==2 && sample.inflight_max==2);

        // A failed stamp and the peak carried from the old window precede the CP restart.
        peer.mode=failure;
        assert(ring.submit(&word,1,&seq)==kIOReturnIOError && seq==0 && ring.lastSubmitted()==2);
        peer.mode=Mode::normal;
        const uint32_t restart=0;
        rig.fence.queueSkip(restart);
        assert(ring.recover(&last,&restart)==kIOReturnSuccess && last==2);
        sample=rig.take(a830Now());
        assert(sample.inflight_cur==0 && sample.inflight_max==0);

        assert(ring.submitRaw(&word,1,&seq)==kIOReturnSuccess);
        sample=rig.take(a830Now());
        assert(sample.inflight_cur==0 && sample.inflight_max==0);
        assert(ring.replayFramed(&word,1,1,restart,NativeAdrenoRingSourceKernel)==kIOReturnSuccess);
        sample=rig.take(a830Now());
        assert(sample.inflight_cur==1 && sample.inflight_max==1);
        assert(ring.replayFramed(&word,1,2,1,NativeAdrenoRingSourceKernel)==kIOReturnSuccess);
        rig.complete(2,a830Now());
        sample=rig.take(a830Now());
        assert(sample.inflight_cur==0 && sample.inflight_max==2);

        peer.mode=Mode::completeOnDoorbell;
        assert(ring.submit(&word,1,&seq)==kIOReturnSuccess && seq==3);
        sample=rig.take(a830Now());
        assert(sample.inflight_cur==0 && sample.inflight_max==1);

        peer.mode=Mode::normal;
        assert(ring.submit(&word,1,&seq)==kIOReturnSuccess && seq==4);
        peer.mode=Mode::completeOnDoorbell;
        peer.finish=5;
        assert(ring.submit(&word,1,&seq)==kIOReturnSuccess && seq==5);
        sample=rig.take(a830Now());
        assert(sample.inflight_cur==0 && sample.inflight_max==2);
    }
}

void concurrentSamples()
{
    constexpr uint32_t samples=140000;
    constexpr uint32_t initial=UINT32_MAX-samples/2;
    Rig rig(initial);
    std::atomic<bool> ready{false},finished{false};
    std::thread accountant([&] {
        while(!ready.load(std::memory_order_acquire))std::this_thread::yield();
        uint32_t seq=initial;
        for(uint32_t i=0;i<samples;++i) {
            seq=NativeAdrenoNextFence(seq);
            const bool polled=i%2==0;
            const uint32_t source=polled?NativeAdrenoRingSourceExternal:NativeAdrenoRingSourceRender;
            rig.submit(seq,2*ms*i,source);
            rig.complete(seq,2*ms*i+ms,polled);
        }
        finished.store(true,std::memory_order_release);
    });

    Adreno830ContentionSnapshot previous{};
    ready.store(true,std::memory_order_release);
    do {
        const auto sample=rig.fence.takeContention({});
        assert(sample.rs_samples>=previous.rs_samples && sample.ext_samples>=previous.ext_samples);
        assert(sample.polled_samples>=previous.polled_samples && !sample.fw_n4_count);
        assert(sample.inflight_cur<=1 && sample.inflight_max<=1);
        previous=sample;
    } while(!finished.load(std::memory_order_acquire));
    accountant.join();

    const auto sample=rig.take(2*ms*samples);
    assert(sample.rs_samples==samples/2 && sample.ext_samples==samples/2 && sample.polled_samples==samples/2);
    assert(!sample.fw_max_ms && !sample.fw_n4_count && !sample.inflight_cur);
}
}

int main()
{
    windows();
    failedHandoffs();
    concurrentSamples();
    a830HostShutdown();
}
