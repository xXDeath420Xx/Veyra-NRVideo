// CertiFried build: shared-texture output for the CertiFried Studio source.
// See SharedTextureOutput.h and SharedFrameHeader.h.
#include "veyra/engine/SharedTextureOutput.h"
#include "veyra/engine/SharedFrameHeader.h"
#include "veyra/pipeline/GpuPassUtils.h"
#include "veyra/Log.h"

#include <array>
#include <bit>
#include <cstring>
#include <condition_variable>
#include <deque>
#include <format>
#include <mutex>
#include <thread>
#include <vector>

namespace veyra::engine {
namespace {
using Microsoft::WRL::ComPtr;
constexpr unsigned kSlots=kSharedFrameSlots;
constexpr uint64_t kRetryMs=250;      // re-try names that still exist (old objects not yet released)
constexpr unsigned kMaxExtent=16384;

std::wstring headerName(const std::wstring& s){return L"Local\\CertiFriedVeyra-"+s;}
std::wstring textureName(const std::wstring& s,unsigned i){return std::format(L"Local\\CertiFriedVeyraTex{}-{}",i,s);}
std::wstring fenceName(const std::wstring& s){return L"Local\\CertiFriedVeyraFence-"+s;}
std::string narrow(const std::wstring& w){std::string out;for(wchar_t c:w)out+=c<128?char(c):'?';return out;}

// The view the pass reads the frame through: typeless as its plain format;
// sRGB views decode, so the pass encodes again (`srgb`).
DXGI_FORMAT viewFormat(DXGI_FORMAT f,bool& srgb){
    srgb=f==DXGI_FORMAT_R8G8B8A8_UNORM_SRGB||f==DXGI_FORMAT_B8G8R8A8_UNORM_SRGB||f==DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
    switch(f){
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:return f;
    }
}
bool processAlive(uint32_t pid){
    if(pid==GetCurrentProcessId())return true;
    const HANDLE p=OpenProcess(SYNCHRONIZE,FALSE,pid);
    if(!p)return GetLastError()==ERROR_ACCESS_DENIED; // exists, but not ours to open
    const bool alive=WaitForSingleObject(p,0)==WAIT_TIMEOUT;
    CloseHandle(p);return alive;
}
void barrier(ID3D12GraphicsCommandList* list,ID3D12Resource* r,D3D12_RESOURCE_STATES from,D3D12_RESOURCE_STATES to){
    D3D12_RESOURCE_BARRIER b{};b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;b.Transition.pResource=r;
    b.Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;b.Transition.StateBefore=from;b.Transition.StateAfter=to;
    list->ResourceBarrier(1,&b);
}

// The named textures and fence on one device at one size. Released when the
// last of State::objects, State::pending and the worker's jobs lets go; the
// names exist until then.
struct Objects {
    ComPtr<ID3D12Device> device;
    unsigned width=0,height=0;
    std::array<ComPtr<ID3D12Resource>,kSlots> textures;
    std::array<HANDLE,kSlots> textureHandles{};
    ComPtr<ID3D12Fence> fence;
    HANDLE fenceHandle=nullptr;
    std::array<bool,kSlots> busy{};  // recorded and not yet published or discarded (State::mutex)
    // The publish pass writes `converted` (a UAV; D3D11 cannot open a shared
    // texture that is both a render target and a UAV), copied into the slot.
    // Descriptors: SRV of the frame at index `slot`, UAV of `converted` at
    // kSlots. A slot is busy until its frame is published (its GPU work
    // finished), so a frame's SRV is never rewritten while a frame in flight
    // still reads it. `converted` is shared by frames in flight: they run in
    // order on the one present queue, with barriers around each use.
    pipeline::ComputePass pass;
    pipeline::DescriptorStager staging;
    ComPtr<ID3D12Resource> converted;
    ~Objects(){
        for(HANDLE h:textureHandles)if(h)CloseHandle(h);
        if(fenceHandle)CloseHandle(fenceHandle);
    }
    bool matches(ID3D12Device* d,unsigned w,unsigned h)const{return device.Get()==d&&width==w&&height==h;}
    // false with `named` true: a name still exists (the worker still holds the
    // previous objects for a GPU copy, or another program took it).
    bool create(ID3D12Device* d,unsigned w,unsigned h,const std::wstring& session,std::wstring& error,bool& named){
        device=d;width=w;height=h;named=false;
        std::vector<uint8_t> shader;
        converted=pipeline::makeTexture(d,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,true);
        if(!converted||!pass.loadShader("SharedOutputRgba8.dxil",shader)||!pass.create(d,shader,kSlots+1,1,1)||!staging.initialize(d,4)){
            error=L"shared output publish pass (SharedOutputRgba8.dxil) could not be created";return false;
        }
        pipeline::makeUav(d,converted.Get(),DXGI_FORMAT_R8G8B8A8_UNORM,pipeline::cpuHandleOf(pass,kSlots));
        for(unsigned i=0;i<kSlots;++i){
            D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC rd{};rd.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;rd.Width=w;rd.Height=h;
            rd.DepthOrArraySize=1;rd.MipLevels=1;rd.Format=DXGI_FORMAT_R8G8B8A8_UNORM;rd.SampleDesc.Count=1;
            // D3D11 refuses (E_INVALIDARG) to open a D3D12 texture that cannot be a
            // render target, and one that is also a UAV. Simultaneous access is not
            // needed (SharedTextureOutput.h).
            rd.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            HRESULT hr=d->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_SHARED,&rd,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&textures[i]));
            if(FAILED(hr)){error=std::format(L"shared texture {} {}x{} allocation failed hr=0x{:08X}",i,w,h,unsigned(hr));return false;}
            hr=d->CreateSharedHandle(textures[i].Get(),nullptr,GENERIC_ALL,textureName(session,i).c_str(),&textureHandles[i]);
            if(FAILED(hr)){named=true;error=std::format(L"shared texture {} name unavailable hr=0x{:08X}",i,unsigned(hr));return false;}
        }
        HRESULT hr=d->CreateFence(0,D3D12_FENCE_FLAG_SHARED,IID_PPV_ARGS(&fence));
        if(FAILED(hr)){error=std::format(L"shared fence creation failed hr=0x{:08X}",unsigned(hr));return false;}
        hr=d->CreateSharedHandle(fence.Get(),nullptr,GENERIC_ALL,fenceName(session).c_str(),&fenceHandle);
        if(FAILED(hr)){named=true;error=std::format(L"shared fence name unavailable hr=0x{:08X}",unsigned(hr));return false;}
        return true;
    }
    // Inside the present list. Every frame goes through the pass, which writes
    // alpha 1 (the graph's alpha is not always opaque) and converts non-RGBA8
    // frames. frame.texture is COMMON on entry and on exit; slots are COMMON at rest.
    void record(ID3D12GraphicsCommandList* list,const PresentCapture::Frame& frame,unsigned slot){
        ID3D12Resource* target=textures[slot].Get();
        bool srgb=false;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};srv.Format=viewFormat(frame.format,srgb);srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;srv.Texture2D.MipLevels=1;
        staging.stageSrv(frame.texture,&srv,pass.heap.Get(),slot);
        barrier(list,frame.texture,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        barrier(list,converted.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const float constants[8]={std::bit_cast<float>(width),std::bit_cast<float>(height),std::bit_cast<float>(frame.hdrMode),
                                  std::bit_cast<float>(unsigned(srgb)),0,0,0,0};
        pass.bind(list,constants,pipeline::gpuHandleOf(pass,slot).ptr,pipeline::gpuHandleOf(pass,kSlots).ptr);
        list->Dispatch((width+7)/8,(height+7)/8,1);
        barrier(list,converted.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE);
        barrier(list,frame.texture,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON);
        barrier(list,target,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyResource(target,converted.Get());
        barrier(list,target,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_COMMON);
        barrier(list,converted.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COMMON);
    }
};
} // namespace

struct SharedTextureOutput::State {
    mutable std::mutex mutex;
    std::wstring session;
    HANDLE mapping=nullptr;
    SharedFrameHeader* header=nullptr;
    std::shared_ptr<Objects> objects;
    std::shared_ptr<Objects> pending;  // recorded into a list, not yet submitted
    unsigned pendingSlot=0;
    uint64_t counter=0;                // last published frame number = shared fence value
    uint64_t retryAt=0;
    uint64_t frames=0,dropped=0;
    std::wstring error;
    uint32_t status=kSharedFrameOk;
    std::string statusText;
    struct Job {std::shared_ptr<Objects> objects;unsigned slot=0;ComPtr<ID3D12Fence> fence;uint64_t value=0;};
    std::deque<Job> jobs;
    std::condition_variable wake;
    bool quit=false;
    std::thread worker;

    void writeStatusLocked(){
        if(!header)return;
        std::string text=statusText.substr(0,sizeof(header->statusText)-1);
        // Do not cut a UTF-8 sequence in half.
        if(text.size()<statusText.size())while(!text.empty()&&(uint8_t(statusText[text.size()])&0xC0)==0x80)text.pop_back();
        std::memset(header->statusText,0,sizeof(header->statusText));
        std::memcpy(header->statusText,text.data(),text.size());
        sharedStore(header->status,status);
    }
    void failLocked(const std::wstring& message){
        if(error!=message)log::error("shared-output",narrow(message));
        error=message;status=kSharedFrameError;statusText=narrow(message);writeStatusLocked();
    }
    // latestSlot goes first: a consumer must not take a slot of objects being released.
    void retireLocked(){
        if(header)sharedStore(header->latestSlot,kSharedFrameNoSlot);
        objects.reset();retryAt=0;
    }
    void publish(const Job& job){
        std::lock_guard lock(mutex);
        job.objects->busy[job.slot]=false;
        if(!header||job.objects!=objects)return;
        const HRESULT hr=objects->fence->Signal(counter+1);
        if(FAILED(hr)){failLocked(std::format(L"shared fence signal failed hr=0x{:08X}",unsigned(hr)));return;}
        ++counter;++frames;
        sharedStore(header->fenceValue[job.slot],counter);
        sharedStore(header->latestSlot,job.slot);
        sharedStore(header->frameCounter,counter);
    }
    // Waits for each job's own fence, then publishes it. On quit the remaining
    // jobs are still waited for (bounded): their objects must outlive the GPU copy.
    void run(){
        const HANDLE done=CreateEventW(nullptr,FALSE,FALSE,nullptr);
        for(;;){
            Job job;
            {
                std::unique_lock lock(mutex);
                wake.wait(lock,[&]{return quit||!jobs.empty();});
                if(jobs.empty())break;
                job=std::move(jobs.front());jobs.pop_front();
            }
            // Up to ~5 s: a frame copy that takes longer means the GPU hung (Windows resets it).
            bool complete=false,lost=false;
            for(int waited=0;!complete&&!lost&&waited<50;++waited){
                const uint64_t reached=job.fence->GetCompletedValue();
                if(reached==UINT64_MAX){lost=true;break;}
                if(reached>=job.value){complete=true;break;}
                if(!done||FAILED(job.fence->SetEventOnCompletion(job.value,done)))Sleep(100);
                else WaitForSingleObject(done,100);
                bool stopping;{std::lock_guard lock(mutex);stopping=quit;}
                if(stopping&&waited>=20)break;  // ~2 s at shutdown
            }
            if(complete){publish(job);continue;}
            std::lock_guard lock(mutex);
            job.objects->busy[job.slot]=false;
            if(lost&&job.objects==objects)failLocked(L"the GPU was removed while publishing a frame");
        }
        if(done)CloseHandle(done);
    }
};

SharedTextureOutput::SharedTextureOutput():state_(std::make_shared<State>()){
    state_->worker=std::thread([s=state_.get()]{s->run();});
}
SharedTextureOutput::~SharedTextureOutput(){
    stop();
    {std::lock_guard lock(state_->mutex);state_->quit=true;}
    state_->wake.notify_all();
    if(state_->worker.joinable())state_->worker.join();
    std::lock_guard lock(state_->mutex);
    state_->pending.reset();state_->objects.reset();
}
bool SharedTextureOutput::validSession(std::wstring_view session){
    if(session.size()!=16)return false;
    for(wchar_t c:session)if(!((c>=L'0'&&c<=L'9')||(c>=L'a'&&c<=L'f')||(c>=L'A'&&c<=L'F')))return false;
    return true;
}
bool SharedTextureOutput::start(std::wstring_view session,std::wstring& error){
    if(!validSession(session)){error=L"shared output session id must be 16 hex digits";return false;}
    auto& s=*state_;std::lock_guard lock(s.mutex);
    if(s.header){error=L"shared output is already running";return false;}
    const std::wstring id(session);
    const HANDLE mapping=CreateFileMappingW(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,sizeof(SharedFrameHeader),headerName(id).c_str());
    if(!mapping){error=std::format(L"shared output header creation failed win32={}",GetLastError());return false;}
    const bool existed=GetLastError()==ERROR_ALREADY_EXISTS;
    auto* h=static_cast<SharedFrameHeader*>(MapViewOfFile(mapping,FILE_MAP_ALL_ACCESS,0,0,sizeof(SharedFrameHeader)));
    if(!h){error=std::format(L"shared output header mapping failed win32={}",GetLastError());CloseHandle(mapping);return false;}
    uint64_t counter=0;uint32_t reader=kSharedFrameNoSlot;bool takeover=false;
    if(existed){
        // A consumer can keep the header of a producer that stopped or died: take
        // it over. A live producer keeps its session.
        const uint32_t pid=sharedLoad(h->producerAlive);
        if(h->magic==kSharedFrameMagic&&pid&&processAlive(pid)){
            error=std::format(L"shared output session is in use by process {}",pid);
            UnmapViewOfFile(h);CloseHandle(mapping);return false;
        }
        // A producer that died may have signalled its fence one past the last
        // frameCounter it published: start one further, so the first new value
        // is above anything the dead fence reached and a consumer still holding
        // it sees it as stale.
        if(h->magic==kSharedFrameMagic){counter=sharedLoad(h->frameCounter);reader=sharedLoad(h->readerSlot);takeover=true;}
    }
    sharedStore(h->magic,0u);
    h->version=kSharedFrameVersion;h->width=h->height=0;h->dxgiFormat=DXGI_FORMAT_R8G8B8A8_UNORM;h->adapterLuid={};
    sharedStore(h->latestSlot,kSharedFrameNoSlot);sharedStore(h->readerSlot,reader);
    for(auto& v:h->fenceValue)sharedStore(v,0ull);
    sharedStore(h->frameCounter,counter);
    sharedStore(h->producerAlive,uint32_t(GetCurrentProcessId()));
    s.session=id;s.mapping=mapping;s.header=h;s.counter=takeover?counter+1:counter;s.error.clear();
    s.writeStatusLocked();
    sharedStore(h->magic,kSharedFrameMagic);
    log::info("shared-output",std::format("started session {} takeover={}",narrow(id),existed));
    return true;
}
void SharedTextureOutput::stop(){
    auto& s=*state_;std::lock_guard lock(s.mutex);
    s.retireLocked();
    if(!s.header)return;
    sharedStore(s.header->producerAlive,0u);
    UnmapViewOfFile(s.header);CloseHandle(s.mapping);
    s.header=nullptr;s.mapping=nullptr;
    log::info("shared-output",std::format("stopped session {} frames={} dropped={}",narrow(s.session),s.frames,s.dropped));
}
void SharedTextureOutput::sessionEnded(){
    auto& s=*state_;std::lock_guard lock(s.mutex);
    s.retireLocked();
}
void SharedTextureOutput::setStatus(uint32_t status,std::string_view text){
    auto& s=*state_;std::lock_guard lock(s.mutex);
    s.status=status;s.statusText=std::string(text);s.writeStatusLocked();
}
SharedOutputStatus SharedTextureOutput::status()const{
    auto& s=*state_;std::lock_guard lock(s.mutex);SharedOutputStatus out;
    out.active=s.header!=nullptr;out.publishing=s.objects!=nullptr;
    if(s.objects){out.width=s.objects->width;out.height=s.objects->height;}
    out.frames=s.frames;out.dropped=s.dropped;out.error=s.error;return out;
}
bool SharedTextureOutput::needsFrame()const{
    auto& s=*state_;std::lock_guard lock(s.mutex);
    return s.header&&sharedLoad(s.header->latestSlot)==kSharedFrameNoSlot;
}
bool SharedTextureOutput::record(ID3D12GraphicsCommandList* list,const Frame& frame){
    auto& s=*state_;
    std::unique_lock lock(s.mutex,std::try_to_lock);
    if(!lock){++s.dropped;return false;}  // stop()/setStatus() hold it for microseconds; never wait here
    if(!s.header||!list||!frame.texture||s.pending)return false;
    if(frame.width<1||frame.height<1||frame.width>kMaxExtent||frame.height>kMaxExtent){
        s.failLocked(std::format(L"frame size {}x{} is outside the shared output range",frame.width,frame.height));return false;
    }
    ComPtr<ID3D12Device> device;
    if(FAILED(frame.texture->GetDevice(IID_PPV_ARGS(&device)))){s.failLocked(L"shared output cannot reach the frame's device");return false;}
    if(!s.objects||!s.objects->matches(device.Get(),frame.width,frame.height)){
        // New device or size: release the old objects (their names), then make new ones.
        if(s.objects)s.retireLocked();
        const uint64_t now=GetTickCount64();
        if(now<s.retryAt){++s.dropped;return false;}
        auto next=std::make_shared<Objects>();std::wstring error;bool named=false;
        if(!next->create(device.Get(),frame.width,frame.height,s.session,error,named)){
            s.retryAt=now+kRetryMs;++s.dropped;
            if(!named){s.failLocked(error);return false;}
            if(s.error!=error)log::warn("shared-output",narrow(error)+"; retrying");
            s.error=error;
            return false;
        }
        s.objects=std::move(next);s.error.clear();
        if(s.status==kSharedFrameError){s.status=kSharedFrameOk;s.statusText.clear();s.writeStatusLocked();}
        auto& h=*s.header;
        h.width=frame.width;h.height=frame.height;h.dxgiFormat=DXGI_FORMAT_R8G8B8A8_UNORM;h.adapterLuid=device->GetAdapterLuid();
        log::info("shared-output",std::format("publishing {}x{} adapter {:08X}:{:08X}",frame.width,frame.height,
            unsigned(h.adapterLuid.HighPart),unsigned(h.adapterLuid.LowPart)));
    }
    // Neither the latest slot nor the consumer's, nor one still being written.
    const uint32_t latest=sharedLoad(s.header->latestSlot),reader=sharedLoad(s.header->readerSlot);
    unsigned slot=kSlots;
    for(unsigned i=0;i<kSlots;++i)if(i!=latest&&i!=reader&&!s.objects->busy[i]){slot=i;break;}
    if(slot==kSlots){++s.dropped;return false;}
    s.objects->record(list,frame,slot);
    s.objects->busy[slot]=true;s.pending=s.objects;s.pendingSlot=slot;
    return true;
}
void SharedTextureOutput::submitted(ID3D12Fence* fence,uint64_t value){
    auto& s=*state_;
    {
        std::lock_guard lock(s.mutex);
        if(!s.pending)return;
        if(!fence||!value){s.pending->busy[s.pendingSlot]=false;s.pending.reset();return;}
        s.jobs.push_back({std::move(s.pending),s.pendingSlot,fence,value});
    }
    s.wake.notify_one();
}
void SharedTextureOutput::discarded(){
    auto& s=*state_;std::lock_guard lock(s.mutex);
    if(!s.pending)return;
    s.pending->busy[s.pendingSlot]=false;s.pending.reset();
}
} // namespace veyra::engine
