#pragma once
// CertiFried build: publishes every presented frame (generated frames too) to the
// CertiFried Studio source in another process through named shared D3D12
// textures, a named shared fence and a named shared-memory header
// (SharedFrameHeader.h has the names, the layout and the consumer protocol).
//
// record() writes the frame into a slot that is neither the latest nor the one
// the consumer reads, through a small compute pass that sets alpha to 1 (the
// graph's alpha is not always opaque) and converts frames that are not
// R8G8B8A8 (an HDR fallback; headless Veyra forces SDR): scRGB/PQ is scaled to
// the fixed 203-nit reference white and clamped, with no tone-mapping curve. A
// worker thread waits for the frame's own fence, then signals the shared fence
// from the CPU and publishes the slot. record() never waits for the GPU or the
// consumer: with no free slot the frame is dropped.
//
// The textures are D3D12_HEAP_FLAG_SHARED committed resources, like
// Rdna3NrBackend's shared images, with D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
// (without it ID3D11Device1::OpenSharedResource1/ByName fails with E_INVALIDARG,
// seen on WARP and an RTX 5080) and nothing else: D3D11 refuses one that is
// also a UAV, so the pass writes a private texture that is copied into the
// slot. They do not use ALLOW_SIMULTANEOUS_ACCESS: the producer writes a slot
// only while no reader may hold it and publishes it after the write finished,
// so access is never simultaneous, and opening works without it.
//
// record/submitted/discarded/sessionEnded: engine thread. start/stop/setStatus/
// status: any thread.
#include "veyra/engine/PresentCapture.h"
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace veyra::engine {

struct SharedOutputStatus {
    bool active=false;      // started: the header exists
    bool publishing=false;  // textures and fence exist on the current device
    uint32_t width=0,height=0;
    uint64_t frames=0,dropped=0;
    std::wstring error;
};

class SharedTextureOutput final : public PresentCapture {
public:
    SharedTextureOutput();
    ~SharedTextureOutput() override; // closes every named object
    // session: exactly 16 hex digits. Creates the header; the textures and the
    // fence follow with the first frame (they need its device).
    bool start(std::wstring_view session,std::wstring& error);
    void stop();
    // Session over: the textures and the fence are released (latestSlot first
    // becomes kSharedFrameNoSlot); the next frame creates them on its device.
    void sessionEnded();
    // Header status for the source's status frame (SharedFrameStatus).
    void setStatus(uint32_t status,std::string_view text);
    SharedOutputStatus status() const;
    bool needsFrame() const override;
    bool record(ID3D12GraphicsCommandList* list,const Frame& frame) override;
    void submitted(ID3D12Fence* fence,uint64_t value) override;
    void discarded() override;
    static bool validSession(std::wstring_view session);
private:
    struct State;
    std::shared_ptr<State> state_;
};

} // namespace veyra::engine
