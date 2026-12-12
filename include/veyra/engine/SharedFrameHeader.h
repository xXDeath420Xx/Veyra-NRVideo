#pragma once
// CertiFried build: the header of the shared-texture output (SharedTextureOutput.h).
// It lives in named shared memory Local\CertiFriedVeyra-<session>, next to three
// textures Local\CertiFriedVeyraTex<i>-<session> and one fence
// Local\CertiFriedVeyraFence-<session>; <session> is the 16-hex id given on the
// command line. The CertiFried Studio source (a D3D11 OBS plugin in another
// process) reads it, so this file stays plain: Windows headers only, no C++20.
//
// Producer (Veyra) publishes a frame in this order, each store a full barrier:
//   shared fence signalled to n (from the CPU, after the copy into the slot
//   finished on the GPU), fenceValue[slot]=n, latestSlot=slot, frameCounter=n.
// n only grows, also across re-created objects and across a producer taking
// over the header of one that stopped or died (it starts at frameCounter+1:
// the dead producer may have signalled one value it never published). The
// producer never writes into latestSlot, readerSlot or a slot it is writing.
//
// Consumer protocol, in this order for every frame:
//   1. Objects first. If none are open, open them: the fence first, then all
//      three textures. Open objects are kept; step 3 confirms them.
//   2. Then the slot: sharedFrameAcquire (below) reads frameCounter, then
//      latestSlot (kSharedFrameNoSlot: nothing to show), stores
//      readerSlot=latestSlot, and starts again if frameCounter moved. The slot
//      is the consumer's until it stores another readerSlot.
//   3. Then the CPU check: the open fence's GetCompletedValue() must be at
//      least fenceValue[slot]. If it is not, the objects are stale (re-created
//      on a new device or at a new size, or a new producer took over, and the
//      names now point at the new ones): release everything and start at 1.
//      Never queue a GPU wait for a value the CPU check has not seen reached -
//      a stale fence never reaches it.
//   4. Wait on the fence for fenceValue[slot] (already reached), copy the slot,
//      and keep readerSlot until that copy has finished on the consumer's GPU.
// Objects opened before the slot was taken can only be older than the slot's
// frame, never newer, so step 3 catches every mismatch; opening after taking
// the slot could pair an old slot index with newer, not yet written textures.
// latestSlot is kSharedFrameNoSlot while there is nothing to show (before the
// first frame, between sessions, after the producer stopped). width/height/
// dxgiFormat/adapterLuid describe the current objects and are written before
// their first frame is published. Every published texel has alpha 1.
// producerAlive is 0 after a clean stop; a pid that no longer runs means the
// producer died.
//
// D3D11 cannot open a fence by name: the consumer gets the NT handle with
// ID3D12Device::OpenSharedHandleByName (any D3D12 device) and passes it to
// ID3D11Device5::OpenSharedFence. Textures open with
// ID3D11Device1::OpenSharedResourceByName.
#include <windows.h>
#include <cstddef>
#include <cstdint>

namespace veyra::engine {

// The bytes in memory read "CFVY".
constexpr uint32_t kSharedFrameMagic=uint32_t('C')|uint32_t('F')<<8|uint32_t('V')<<16|uint32_t('Y')<<24;
constexpr uint32_t kSharedFrameVersion=1;
constexpr uint32_t kSharedFrameSlots=3;
constexpr uint32_t kSharedFrameNoSlot=0xFFFFFFFFu;

enum SharedFrameStatus : uint32_t {
    kSharedFrameOk=0,
    kSharedFrameNoSignal=1,
    kSharedFrameDeviceBusy=2,
    kSharedFrameError=3,
};

struct SharedFrameHeader {
    uint32_t magic;          // kSharedFrameMagic, written last when the header is ready
    uint32_t version;        // kSharedFrameVersion
    uint32_t width,height;   // size of every slot texture
    uint32_t dxgiFormat;     // always DXGI_FORMAT_R8G8B8A8_UNORM
    LUID adapterLuid;        // adapter the textures and the fence live on
    uint64_t frameCounter;   // last published frame number (= its fence value)
    uint32_t latestSlot;     // newest complete slot, or kSharedFrameNoSlot
    uint32_t readerSlot;     // consumer-owned: the slot it reads, or kSharedFrameNoSlot
    uint64_t fenceValue[kSharedFrameSlots]; // shared-fence value each slot was published with
    uint32_t producerAlive;  // producer pid; 0 after a clean exit
    uint32_t status;         // SharedFrameStatus
    char statusText[128];    // UTF-8, NUL-terminated, plain words for the source's status frame
};
static_assert(offsetof(SharedFrameHeader,magic)==0&&offsetof(SharedFrameHeader,version)==4);
static_assert(offsetof(SharedFrameHeader,width)==8&&offsetof(SharedFrameHeader,height)==12);
static_assert(offsetof(SharedFrameHeader,dxgiFormat)==16&&offsetof(SharedFrameHeader,adapterLuid)==20);
static_assert(offsetof(SharedFrameHeader,frameCounter)==32,"4 bytes of alignment padding follow adapterLuid");
static_assert(offsetof(SharedFrameHeader,latestSlot)==40&&offsetof(SharedFrameHeader,readerSlot)==44);
static_assert(offsetof(SharedFrameHeader,fenceValue)==48&&offsetof(SharedFrameHeader,producerAlive)==72);
static_assert(offsetof(SharedFrameHeader,status)==76&&offsetof(SharedFrameHeader,statusText)==80);
static_assert(sizeof(SharedFrameHeader)==208);

// Cross-process loads/stores on the mapped header. Stores are full barriers.
inline uint32_t sharedLoad(const volatile uint32_t& v){return uint32_t(ReadAcquire(reinterpret_cast<const volatile LONG*>(&v)));}
inline uint64_t sharedLoad(const volatile uint64_t& v){return uint64_t(ReadAcquire64(reinterpret_cast<const volatile LONG64*>(&v)));}
inline void sharedStore(volatile uint32_t& v,uint32_t x){InterlockedExchange(reinterpret_cast<volatile LONG*>(&v),LONG(x));}
inline void sharedStore(volatile uint64_t& v,uint64_t x){InterlockedExchange64(reinterpret_cast<volatile LONG64*>(&v),LONG64(x));}

// Consumer step 2. true: `slot` is held (readerSlot) and its picture is
// complete once the shared fence reaches `value`.
inline bool sharedFrameAcquire(volatile SharedFrameHeader& h,uint32_t& slot,uint64_t& value){
    for(int attempt=0;attempt<8;++attempt){
        const uint64_t counter=sharedLoad(h.frameCounter);
        const uint32_t latest=sharedLoad(h.latestSlot);
        if(latest>=kSharedFrameSlots)return false;
        sharedStore(h.readerSlot,latest);
        if(sharedLoad(h.frameCounter)!=counter||sharedLoad(h.latestSlot)!=latest)continue;
        slot=latest;value=sharedLoad(h.fenceValue[latest]);return true;
    }
    return false;
}

} // namespace veyra::engine
