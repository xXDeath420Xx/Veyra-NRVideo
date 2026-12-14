// CertiFried build: the shared-texture output (SharedTextureOutput.h) against a
// D3D11 consumer in the same process, as the CertiFried Studio source reads it:
// textures by name, the fence through its name, the header protocol of
// SharedFrameHeader.h. Runs on WARP always and on the first hardware adapter
// when there is one (CI runners have none).
#include "veyra/engine/SharedTextureOutput.h"
#include "veyra/engine/SharedFrameHeader.h"

#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <DirectXPackedVector.h>
#include <wrl/client.h>

#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <format>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
using veyra::engine::PresentCapture;
using veyra::engine::SharedFrameHeader;
using veyra::engine::SharedTextureOutput;
namespace ve=veyra::engine;

namespace {
int failures=0,passes=0;
const char* mode="";
void check(bool ok,const std::string& what){std::printf("%s [%s] %s\n",ok?"PASS":"FAIL",mode,what.c_str());ok?++passes:++failures;}

std::wstring headerName(const std::wstring& s){return L"Local\\CertiFriedVeyra-"+s;}
std::wstring textureName(const std::wstring& s,unsigned i){return std::format(L"Local\\CertiFriedVeyraTex{}-{}",i,s);}
std::wstring fenceName(const std::wstring& s){return L"Local\\CertiFriedVeyraFence-"+s;}
std::wstring newSession(){
    static unsigned n=0;
    LARGE_INTEGER t{};QueryPerformanceCounter(&t);
    return std::format(L"{:08X}{:08X}",GetCurrentProcessId()^unsigned(t.LowPart),++n*2654435761u);
}

// The pid of a process that has exited.
uint32_t deadPid(){
    wchar_t cmd[MAX_PATH+32]{};GetSystemDirectoryW(cmd,MAX_PATH);wcscat_s(cmd,L"\\cmd.exe /c exit 0");
    STARTUPINFOW si{sizeof(si)};PROCESS_INFORMATION pi{};
    if(!CreateProcessW(nullptr,cmd,nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,nullptr,&si,&pi))return 0x7FFFFFF0u;
    WaitForSingleObject(pi.hProcess,10000);CloseHandle(pi.hThread);CloseHandle(pi.hProcess);
    return pi.dwProcessId;
}

struct Rgba {uint8_t r,g,b,a;};
bool sameColor(Rgba x,Rgba y,int tolerance=0){
    return std::abs(x.r-y.r)<=tolerance&&std::abs(x.g-y.g)<=tolerance&&std::abs(x.b-y.b)<=tolerance&&std::abs(x.a-y.a)<=tolerance;
}

// The producer side: a D3D12 device playing the presenter.
struct Producer {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12CommandAllocator> allocator2;
    ComPtr<ID3D12GraphicsCommandList> list2;
    ComPtr<ID3D12Fence> gate;  // holds the queue back so recorded frames stay in flight
    uint64_t gateValue=0;
    HANDLE event=CreateEventW(nullptr,FALSE,FALSE,nullptr);
    uint64_t value=0;
    ~Producer(){idle();CloseHandle(event);}
    bool create(IDXGIAdapter1* adapter){
        if(FAILED(D3D12CreateDevice(adapter,D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&device))))return false;
        D3D12_COMMAND_QUEUE_DESC qd{};qd.Type=D3D12_COMMAND_LIST_TYPE_DIRECT;
        return SUCCEEDED(device->CreateCommandQueue(&qd,IID_PPV_ARGS(&queue)))&&
               SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&allocator)))&&
               SUCCEEDED(device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,allocator.Get(),nullptr,IID_PPV_ARGS(&list)))&&
               SUCCEEDED(list->Close())&&SUCCEEDED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence)))&&
               SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&allocator2)))&&
               SUCCEEDED(device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,allocator2.Get(),nullptr,IID_PPV_ARGS(&list2)))&&
               SUCCEEDED(list2->Close())&&SUCCEEDED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&gate)));
    }
    void idle(){
        if(!fence||fence->GetCompletedValue()>=value)return;
        fence->SetEventOnCompletion(value,event);WaitForSingleObject(event,10000);
    }
    void begin(){idle();allocator->Reset();list->Reset(allocator.Get(),nullptr);}
    void execute(ID3D12GraphicsCommandList* l=nullptr){
        if(!l)l=list.Get();
        l->Close();ID3D12CommandList* lists[]={l};
        queue->ExecuteCommandLists(1,lists);queue->Signal(fence.Get(),++value);
    }
    // A solid-colour frame texture, left in COMMON like the graph output.
    ComPtr<ID3D12Resource> frame(DXGI_FORMAT format,unsigned w,unsigned h,const void* texel,unsigned texelBytes){
        D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td{};td.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;td.Width=w;td.Height=h;
        td.DepthOrArraySize=1;td.MipLevels=1;td.Format=format;td.SampleDesc.Count=1;
        ComPtr<ID3D12Resource> texture;
        if(FAILED(device->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&td,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&texture))))return nullptr;
        const unsigned pitch=(w*texelBytes+255)&~255u;
        D3D12_HEAP_PROPERTIES up{};up.Type=D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd{};bd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;bd.Width=uint64_t(pitch)*h;bd.Height=1;
        bd.DepthOrArraySize=1;bd.MipLevels=1;bd.SampleDesc.Count=1;bd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> upload;
        if(FAILED(device->CreateCommittedResource(&up,D3D12_HEAP_FLAG_NONE,&bd,D3D12_RESOURCE_STATE_GENERIC_READ,nullptr,IID_PPV_ARGS(&upload))))return nullptr;
        uint8_t* p=nullptr;upload->Map(0,nullptr,reinterpret_cast<void**>(&p));
        for(unsigned y=0;y<h;++y)for(unsigned x=0;x<w;++x)std::memcpy(p+size_t(y)*pitch+size_t(x)*texelBytes,texel,texelBytes);
        upload->Unmap(0,nullptr);
        begin();
        D3D12_RESOURCE_BARRIER b{};b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;b.Transition.pResource=texture.Get();
        b.Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore=D3D12_RESOURCE_STATE_COMMON;b.Transition.StateAfter=D3D12_RESOURCE_STATE_COPY_DEST;
        list->ResourceBarrier(1,&b);
        D3D12_TEXTURE_COPY_LOCATION dst{},src{};dst.pResource=texture.Get();dst.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.pResource=upload.Get();src.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;src.PlacedFootprint.Footprint={format,w,h,1,pitch};
        list->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
        std::swap(b.Transition.StateBefore,b.Transition.StateAfter);list->ResourceBarrier(1,&b);
        execute();idle();
        return texture;
    }
    // One presentation: the capture records into the present list, which is submitted.
    bool present(PresentCapture& capture,const PresentCapture::Frame& f){
        begin();const bool recorded=capture.record(list.Get(),f);execute();
        if(recorded)capture.submitted(fence.Get(),value);
        return recorded;
    }
    // Two presentations recorded and submitted while the GPU has run neither
    // (the GPU running behind the CPU); then the GPU is let go.
    std::pair<bool,bool> presentHeld(PresentCapture& capture,const PresentCapture::Frame& a,const PresentCapture::Frame& b){
        idle();queue->Wait(gate.Get(),gateValue+1);
        allocator->Reset();list->Reset(allocator.Get(),nullptr);
        const bool first=capture.record(list.Get(),a);execute(list.Get());if(first)capture.submitted(fence.Get(),value);
        allocator2->Reset();list2->Reset(allocator2.Get(),nullptr);
        const bool second=capture.record(list2.Get(),b);execute(list2.Get());if(second)capture.submitted(fence.Get(),value);
        Sleep(20);gate->Signal(++gateValue);
        return {first,second};
    }
};

PresentCapture::Frame frameOf(ID3D12Resource* texture,DXGI_FORMAT format,unsigned w,unsigned h,uint32_t hdrMode=0,bool generated=false){
    PresentCapture::Frame f;f.texture=texture;f.format=format;f.width=w;f.height=h;f.hdrMode=hdrMode;
    f.generated=generated;f.preferredWidth=w;f.preferredHeight=h;return f;
}

// The header as the consumer maps it.
struct HeaderView {
    HANDLE mapping=nullptr;SharedFrameHeader* h=nullptr;
    bool open(const std::wstring& session){
        close();mapping=OpenFileMappingW(FILE_MAP_ALL_ACCESS,FALSE,headerName(session).c_str());
        if(!mapping)return false;
        h=static_cast<SharedFrameHeader*>(MapViewOfFile(mapping,FILE_MAP_ALL_ACCESS,0,0,sizeof(SharedFrameHeader)));
        return h!=nullptr;
    }
    void close(){if(h)UnmapViewOfFile(h);if(mapping)CloseHandle(mapping);h=nullptr;mapping=nullptr;}
    ~HeaderView(){close();}
    uint64_t counter()const{return ve::sharedLoad(h->frameCounter);}
    // Waits until the producer published a frame after `after`.
    bool waitPublished(uint64_t after,DWORD ms=5000)const{
        const auto until=GetTickCount64()+ms;
        while(GetTickCount64()<until){if(counter()>after)return true;Sleep(1);}
        return false;
    }
};

// The consumer: D3D11 on the producer's adapter, plus a D3D12 device only to
// turn the fence name into an NT handle (D3D11 has no fence-by-name open).
struct Consumer {
    ComPtr<ID3D11Device5> device;
    ComPtr<ID3D11DeviceContext4> context;
    ComPtr<ID3D12Device> names;
    std::array<ComPtr<ID3D11Texture2D>,3> textures;
    ComPtr<ID3D11Fence> fence;
    std::string why;  // the step a failed read stopped at
    bool create(IDXGIAdapter1* adapter){
        ComPtr<ID3D11Device> d;ComPtr<ID3D11DeviceContext> c;
        if(FAILED(D3D11CreateDevice(adapter,D3D_DRIVER_TYPE_UNKNOWN,nullptr,0,nullptr,0,D3D11_SDK_VERSION,&d,nullptr,&c)))return false;
        return SUCCEEDED(d.As(&device))&&SUCCEEDED(c.As(&context))&&SUCCEEDED(D3D12CreateDevice(adapter,D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&names)));
    }
    unsigned opens=0;  // how often the objects were (re)opened
    HRESULT openFence(const std::wstring& session){
        HANDLE handle=nullptr;
        HRESULT hr=names->OpenSharedHandleByName(fenceName(session).c_str(),GENERIC_ALL,&handle);
        if(FAILED(hr))return hr;
        hr=device->OpenSharedFence(handle,IID_PPV_ARGS(&fence));CloseHandle(handle);return hr;
    }
    void release(){for(auto& t:textures)t.Reset();fence.Reset();context->ClearState();context->Flush();}
    // SharedFrameHeader.h step 2: the fence first, then all three textures.
    HRESULT openAll(const std::wstring& session){
        release();++opens;
        HRESULT hr=openFence(session);
        for(unsigned i=0;i<3&&SUCCEEDED(hr);++i)
            hr=device->OpenSharedResourceByName(textureName(session,i).c_str(),DXGI_SHARED_RESOURCE_READ|DXGI_SHARED_RESOURCE_WRITE,IID_PPV_ARGS(&textures[i]));
        if(FAILED(hr))release();
        return hr;
    }
    // The consumer protocol (SharedFrameHeader.h): open or keep the objects,
    // then take the latest slot, then check the fence on the CPU; stale objects
    // are released and opened again.
    bool read(const std::wstring& session,SharedFrameHeader& h,Rgba& out,uint32_t* slotOut=nullptr){
        why.clear();
        for(int attempt=0;attempt<2;++attempt){
            if(!fence){const HRESULT hr=openAll(session);if(FAILED(hr)){why=std::format("open hr=0x{:08X}",unsigned(hr));return false;}}
            uint32_t slot=0;uint64_t value=0;
            if(!ve::sharedFrameAcquire(h,slot,value)){why="no slot";return false;}
            if(fence->GetCompletedValue()<value){why=std::format("stale objects (fence {} < {})",fence->GetCompletedValue(),value);release();continue;}
            if(slotOut)*slotOut=slot;
            why.clear();
            return texel(slot,value,out);
        }
        return false;
    }
    // One given slot (no new frames are coming), with the same CPU check.
    bool readSlot(const std::wstring& session,SharedFrameHeader& h,uint32_t slot,Rgba& out){
        why.clear();
        if(!fence){const HRESULT hr=openAll(session);if(FAILED(hr)){why=std::format("open hr=0x{:08X}",unsigned(hr));return false;}}
        const uint64_t value=ve::sharedLoad(h.fenceValue[slot]);
        if(fence->GetCompletedValue()<value){why="fence below the slot's value";return false;}
        return texel(slot,value,out);
    }
    bool texel(uint32_t slot,uint64_t value,Rgba& out){
        if(FAILED(context->Wait(fence.Get(),value))){why="wait";return false;}  // already reached: never blocks
        D3D11_TEXTURE2D_DESC d{};textures[slot]->GetDesc(&d);
        D3D11_TEXTURE2D_DESC sd=d;sd.Usage=D3D11_USAGE_STAGING;sd.BindFlags=0;sd.MiscFlags=0;sd.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> staging;if(FAILED(device->CreateTexture2D(&sd,nullptr,&staging))){why="staging";return false;}
        context->CopyResource(staging.Get(),textures[slot].Get());
        D3D11_MAPPED_SUBRESOURCE m{};if(FAILED(context->Map(staging.Get(),0,D3D11_MAP_READ,0,&m))){why="map";return false;}
        const auto* row=static_cast<const uint8_t*>(m.pData)+size_t(d.Height/2)*m.RowPitch;
        std::memcpy(&out,row+size_t(d.Width/2)*4,4);
        context->Unmap(staging.Get(),0);
        return true;
    }
};

void run(IDXGIAdapter1* adapter){
    DXGI_ADAPTER_DESC1 ad{};adapter->GetDesc1(&ad);
    std::printf("adapter: %ls\n",ad.Description);
    Producer producer;Consumer consumer;
    if(!producer.create(adapter)){check(false,"D3D12 producer device");return;}
    if(!consumer.create(adapter)){check(false,"D3D11 consumer device");return;}
    const auto luid=producer.device->GetAdapterLuid();
    constexpr unsigned W=64,H=32;
    const uint8_t red[4]={200,30,40,255},green[4]={10,220,60,90};  // the graph alpha is not always 1
    auto redFrame=producer.frame(DXGI_FORMAT_R8G8B8A8_UNORM,W,H,red,4);
    auto greenFrame=producer.frame(DXGI_FORMAT_R8G8B8A8_UNORM,W,H,green,4);
    check(redFrame&&greenFrame,"test frames uploaded");
    if(!redFrame||!greenFrame)return;

    {   // Session ids: exactly 16 hex digits, nothing else reaches an object name.
        SharedTextureOutput sink;std::wstring error;
        check(!sink.start(L"0123456789abcde",error)&&!error.empty(),"a 15-digit session id is refused");
        check(!sink.start(L"0123456789abcdeg",error),"a non-hex session id is refused");
        check(!sink.start(L"01234567\\9abcdef",error),"a backslash in the session id is refused");
        check(!sink.status().active,"a refused start leaves the output off");
    }

    const auto session=newSession();
    HeaderView view;
    {
        SharedTextureOutput sink;std::wstring error;
        check(sink.start(session,error),"start creates the header");
        check(view.open(session),"the header opens by name");
        if(!view.h)return;
        auto& h=*view.h;
        check(h.magic==ve::kSharedFrameMagic&&std::memcmp(&h.magic,"CFVY",4)==0,"magic reads CFVY");
        check(h.version==1,"header version 1");
        check(h.dxgiFormat==DXGI_FORMAT_R8G8B8A8_UNORM,"format is R8G8B8A8_UNORM");
        check(h.producerAlive==GetCurrentProcessId(),"producerAlive is the producer pid");
        check(h.latestSlot==ve::kSharedFrameNoSlot&&h.readerSlot==ve::kSharedFrameNoSlot&&h.frameCounter==0,"no frame before the first record");
        check(sink.needsFrame(),"an output without a published frame asks for one");
        {
            SharedTextureOutput second;std::wstring e2;
            check(!second.start(session,e2),"a second producer cannot take the same session");
        }

        // A known colour reaches the D3D11 consumer; generated frames are published too.
        check(producer.present(sink,frameOf(redFrame.Get(),DXGI_FORMAT_R8G8B8A8_UNORM,W,H)),"record accepts an SDR frame");
        check(view.waitPublished(0),"the frame is published");
        check(h.width==W&&h.height==H,"header size is the frame size");
        check(h.adapterLuid.LowPart==luid.LowPart&&h.adapterLuid.HighPart==luid.HighPart,"header LUID is the producer adapter");
        Rgba px{};
        bool ok=consumer.read(session,h,px);
        check(ok&&sameColor(px,{200,30,40,255}),std::format("D3D11 reads the red frame ({},{},{},{}) {}",px.r,px.g,px.b,px.a,consumer.why));
        const uint64_t before=view.counter();
        check(producer.present(sink,frameOf(greenFrame.Get(),DXGI_FORMAT_R8G8B8A8_UNORM,W,H,0,true)),"record accepts a generated frame");
        check(view.waitPublished(before)&&view.counter()==before+1,"the generated frame is published");
        ok=consumer.read(session,h,px);
        check(ok&&sameColor(px,{10,220,60,255}),std::format("D3D11 reads the generated green frame ({},{},{},{}) {}",px.r,px.g,px.b,px.a,consumer.why));
        check(ok&&px.a==255,"a translucent graph alpha is published opaque");
        check(h.fenceValue[h.latestSlot]==h.frameCounter,"fenceValue[latestSlot] is the frame counter");
        check(!sink.needsFrame(),"a publishing output does not force presentation");

        // HDR fallback: scRGB is scaled to 203-nit white and clamped to SDR R8G8B8A8.
        using DirectX::PackedVector::XMConvertFloatToHalf;
        const float white=203.0f/80.0f;
        const uint16_t hdr[4]={XMConvertFloatToHalf(2*white),XMConvertFloatToHalf(.2140f*white),XMConvertFloatToHalf(-1.0f),XMConvertFloatToHalf(1.0f)};
        auto hdrFrame=producer.frame(DXGI_FORMAT_R16G16B16A16_FLOAT,W,H,hdr,8);
        const uint64_t beforeHdr=view.counter();
        check(hdrFrame&&producer.present(sink,frameOf(hdrFrame.Get(),DXGI_FORMAT_R16G16B16A16_FLOAT,W,H,1)),"record accepts an scRGB frame");
        check(view.waitPublished(beforeHdr),"the converted frame is published");
        ok=consumer.read(session,h,px);
        check(ok&&sameColor(px,{255,128,0,255},2),std::format("scRGB clamps to SDR: white clips, mid grey encodes sRGB ({},{},{},{}) {}",px.r,px.g,px.b,px.a,consumer.why));
        // BGRA SDR also goes through the pass, unchanged in value.
        const uint8_t bgra[4]={40,30,200,255};
        auto bgraFrame=producer.frame(DXGI_FORMAT_B8G8R8A8_UNORM,W,H,bgra,4);
        const uint64_t beforeBgra=view.counter();
        check(bgraFrame&&producer.present(sink,frameOf(bgraFrame.Get(),DXGI_FORMAT_B8G8R8A8_UNORM,W,H)),"record accepts a BGRA frame");
        ok=view.waitPublished(beforeBgra)&&consumer.read(session,h,px);
        check(ok&&sameColor(px,{200,30,40,255}),std::format("BGRA is converted to RGBA ({},{},{},{}) {}",px.r,px.g,px.b,px.a,consumer.why));
        // HDR10 fallback: PQ 203 nits (code 594/1023) is reference white, PQ 0 is black.
        const uint32_t pq=594u|594u<<10|0u<<20|3u<<30;
        auto pqFrame=producer.frame(DXGI_FORMAT_R10G10B10A2_UNORM,W,H,&pq,4);
        const uint64_t beforePq=view.counter();
        ok=pqFrame&&producer.present(sink,frameOf(pqFrame.Get(),DXGI_FORMAT_R10G10B10A2_UNORM,W,H,2))&&view.waitPublished(beforePq)&&consumer.read(session,h,px);
        check(ok&&px.r>=250&&px.g>=250&&px.b<=40&&px.a==255,std::format("PQ reference white maps to SDR white, PQ black stays dark ({},{},{},{}) {}",px.r,px.g,px.b,px.a,consumer.why));
        // Two HDR frames recorded before the GPU ran either: each slot gets its own picture.
        const uint16_t hdrRed[4]={XMConvertFloatToHalf(white),0,0,XMConvertFloatToHalf(1.0f)};
        const uint16_t hdrBlue[4]={0,0,XMConvertFloatToHalf(white),XMConvertFloatToHalf(1.0f)};
        auto redHdr=producer.frame(DXGI_FORMAT_R16G16B16A16_FLOAT,W,H,hdrRed,8);
        auto blueHdr=producer.frame(DXGI_FORMAT_R16G16B16A16_FLOAT,W,H,hdrBlue,8);
        const uint64_t beforePair=view.counter();
        const auto [first,second]=producer.presentHeld(sink,frameOf(redHdr.Get(),DXGI_FORMAT_R16G16B16A16_FLOAT,W,H,1),
                                                       frameOf(blueHdr.Get(),DXGI_FORMAT_R16G16B16A16_FLOAT,W,H,1));
        check(first&&second,"two frames in flight get two slots");
        check(view.waitPublished(beforePair+1),"both frames in flight are published");
        uint32_t slotA=3,slotB=3;
        for(uint32_t i=0;i<3;++i){if(h.fenceValue[i]==beforePair+1)slotA=i;if(h.fenceValue[i]==beforePair+2)slotB=i;}
        Rgba pa{},pb{};
        ok=slotA<3&&slotB<3&&slotA!=slotB&&consumer.readSlot(session,h,slotA,pa)&&consumer.readSlot(session,h,slotB,pb);
        check(ok&&sameColor(pa,{255,0,0,255},1)&&sameColor(pb,{0,0,255,255},1),
              std::format("each frame in flight keeps its own picture: slot {} ({},{},{}) slot {} ({},{},{}) {}",slotA,pa.r,pa.g,pa.b,slotB,pb.r,pb.g,pb.b,consumer.why));
        consumer.release();ve::sharedStore(h.readerSlot,ve::kSharedFrameNoSlot);

        // The slot choice never equals readerSlot (nor the latest slot).
        bool neverReader=true,neverLatest=true;unsigned presented=0;
        const auto base=sink.status();
        for(uint32_t reader=0;reader<3;++reader){
            ve::sharedStore(h.readerSlot,reader);
            for(int i=0;i<6;++i){
                const uint32_t latestBefore=ve::sharedLoad(h.latestSlot);const uint64_t c=view.counter();
                if(!producer.present(sink,frameOf((i&1?redFrame:greenFrame).Get(),DXGI_FORMAT_R8G8B8A8_UNORM,W,H)))continue;
                ++presented;view.waitPublished(c);
                const uint32_t latest=ve::sharedLoad(h.latestSlot);
                neverReader&=latest!=reader;neverLatest&=latest!=latestBefore;
            }
            // Two frames before the first is published: distinct slots or a drop, never the reader.
            const uint64_t c=view.counter();
            const bool a=producer.present(sink,frameOf(redFrame.Get(),DXGI_FORMAT_R8G8B8A8_UNORM,W,H));
            const bool b=producer.present(sink,frameOf(greenFrame.Get(),DXGI_FORMAT_R8G8B8A8_UNORM,W,H));
            presented+=unsigned(a)+unsigned(b);
            view.waitPublished(c+unsigned(a)+unsigned(b)-1);Sleep(20);
            neverReader&=ve::sharedLoad(h.latestSlot)!=reader;
        }
        check(neverReader,"no frame is ever published into readerSlot");
        check(neverLatest,"no frame overwrites the latest slot");
        const auto after=sink.status();
        check(after.frames-base.frames==presented,std::format("every recorded frame is published ({} of {})",after.frames-base.frames,presented));
        ve::sharedStore(h.readerSlot,ve::kSharedFrameNoSlot);

        // discarded() releases the chosen slot.
        const auto beforeDiscard=sink.status();
        for(int i=0;i<5;++i){
            producer.begin();
            const bool recorded=sink.record(producer.list.Get(),frameOf(redFrame.Get(),DXGI_FORMAT_R8G8B8A8_UNORM,W,H));
            producer.list->Close();
            if(recorded)sink.discarded();
        }
        const uint64_t c=view.counter();
        check(producer.present(sink,frameOf(greenFrame.Get(),DXGI_FORMAT_R8G8B8A8_UNORM,W,H))&&view.waitPublished(c),"after five discarded frames a frame still gets a slot");
        check(sink.status().dropped==beforeDiscard.dropped,"discarded slots are free again");

        // Session end: latestSlot clears and the objects go. The next frame (here a
        // new size) creates them again even though the consumer still holds the
        // old ones; the consumer sees its fence is stale and opens the new ones.
        check(consumer.read(session,h,px),"the consumer holds the current objects");
        const unsigned opensBefore=consumer.opens;
        sink.sessionEnded();
        check(h.latestSlot==ve::kSharedFrameNoSlot,"session end clears latestSlot");
        check(sink.needsFrame(),"after session end the output asks for a frame");
        check(!consumer.read(session,h,px),"no frame to read between sessions");
        const uint64_t held=view.counter();
        constexpr unsigned W2=48,H2=40;
        auto bigFrame=producer.frame(DXGI_FORMAT_R8G8B8A8_UNORM,W2,H2,green,4);
        bool republished=false;
        for(int i=0;i<40&&!republished;++i){producer.present(sink,frameOf(bigFrame.Get(),DXGI_FORMAT_R8G8B8A8_UNORM,W2,H2));republished=view.waitPublished(held,100);}
        check(republished,"the next frame creates the objects again");
        check(h.width==W2&&h.height==H2,"the new size is in the header");
        ok=consumer.read(session,h,px);
        check(ok&&sameColor(px,{10,220,60,255})&&consumer.opens==opensBefore+1,
              std::format("a consumer holding the old objects detects the stale fence and reads the new ones {}",consumer.why));
        D3D11_TEXTURE2D_DESC d{};uint32_t slot=0;
        if(consumer.read(session,h,px,&slot)&&consumer.textures[slot])consumer.textures[slot]->GetDesc(&d);
        check(d.Width==W2&&d.Height==H2&&d.Format==DXGI_FORMAT_R8G8B8A8_UNORM,"the shared texture has the frame size and RGBA8");
        check(sink.status().publishing&&sink.status().width==W2,"status reports the published size");

        // Status for the source's status frame.
        sink.setStatus(ve::kSharedFrameDeviceBusy,"Capture card is in use by another app");
        check(h.status==ve::kSharedFrameDeviceBusy&&std::string(h.statusText)=="Capture card is in use by another app","setStatus writes status and text");
        sink.setStatus(ve::kSharedFrameOk,std::string(300,'x'));
        check(h.status==0&&std::strlen(h.statusText)==127,"long status text is truncated and terminated");

        // stop(): latestSlot cleared and producerAlive 0 before the names go.
        consumer.release();
        sink.stop();
        check(h.producerAlive==0&&h.latestSlot==ve::kSharedFrameNoSlot,"stop marks the producer gone");
        check(!sink.status().active,"stop turns the output off");
        // A restarted producer takes over a header the consumer still maps (its
        // producer is gone); the destructor is then tested on the restarted one.
        check(sink.start(session,error)&&h.producerAlive==GetCurrentProcessId()&&h.magic==ve::kSharedFrameMagic&&
              h.latestSlot==ve::kSharedFrameNoSlot,"a restart takes over the header of a stopped producer");
    }
    // The destructor closed every named object; only our own view kept the header.
    view.close();
    check(OpenFileMappingW(FILE_MAP_READ,FALSE,headerName(session).c_str())==nullptr,"the header name is gone after destruction");
    ComPtr<ID3D11Texture2D> t;bool texturesGone=true;
    for(unsigned i=0;i<3;++i)texturesGone&=FAILED(consumer.device->OpenSharedResourceByName(textureName(session,i).c_str(),DXGI_SHARED_RESOURCE_READ,IID_PPV_ARGS(&t)));
    check(texturesGone,"the texture names are gone after destruction");
    HANDLE fh=nullptr;const HRESULT fhr=consumer.names->OpenSharedHandleByName(fenceName(session).c_str(),GENERIC_ALL,&fh);
    if(fh)CloseHandle(fh);
    check(FAILED(fhr),"the fence name is gone after destruction");

    {   // Destruction while publishing closes everything as well.
        const auto s2=newSession();
        {
            SharedTextureOutput sink;std::wstring error;
            sink.start(s2,error);HeaderView v;v.open(s2);
            producer.present(sink,frameOf(redFrame.Get(),DXGI_FORMAT_R8G8B8A8_UNORM,W,H));
            check(v.h&&v.waitPublished(0),"a second session publishes");
        }
        producer.idle();
        check(OpenFileMappingW(FILE_MAP_READ,FALSE,headerName(s2).c_str())==nullptr,"destroying a publishing output removes the header");
        check(FAILED(consumer.device->OpenSharedResourceByName(textureName(s2,0).c_str(),DXGI_SHARED_RESOURCE_READ,IID_PPV_ARGS(&t))),"destroying a publishing output removes the textures");
        fh=nullptr;const HRESULT f2=consumer.names->OpenSharedHandleByName(fenceName(s2).c_str(),GENERIC_ALL,&fh);
        if(fh)CloseHandle(fh);
        check(FAILED(f2),"destroying a publishing output removes the fence");
    }

    {   // A producer died after signalling its fence for a frame it never
        // published. The next producer takes the header over, and a consumer
        // still holding the dead fence must see it as stale.
        const auto s3=newSession();HeaderView v;
        consumer.release();
        {
            SharedTextureOutput dead;std::wstring error;
            dead.start(s3,error);v.open(s3);
            producer.present(dead,frameOf(redFrame.Get(),DXGI_FORMAT_R8G8B8A8_UNORM,W,H));
            Rgba px{};
            check(v.h&&v.waitPublished(0)&&consumer.read(s3,*v.h,px)&&sameColor(px,{200,30,40,255}),"the consumer reads the first producer");
            HANDLE fh3=nullptr;ComPtr<ID3D12Fence> f3;
            if(SUCCEEDED(producer.device->OpenSharedHandleByName(fenceName(s3).c_str(),GENERIC_ALL,&fh3))){producer.device->OpenSharedHandle(fh3,IID_PPV_ARGS(&f3));CloseHandle(fh3);}
            check(f3&&SUCCEEDED(f3->Signal(v.counter()+1)),"the first producer signals a frame it never publishes");
        }
        producer.idle();
        if(v.h){
            v.h->producerAlive=deadPid();  // as if it had crashed instead of stopping
            SharedTextureOutput next;std::wstring error;
            check(next.start(s3,error),"a new producer takes over a crashed producer's header");
            const uint64_t c=v.counter();const unsigned opensBefore=consumer.opens;
            producer.present(next,frameOf(greenFrame.Get(),DXGI_FORMAT_R8G8B8A8_UNORM,W,H));
            Rgba px{};
            const bool ok=v.waitPublished(c)&&consumer.read(s3,*v.h,px);
            check(ok&&sameColor(px,{10,220,60,255})&&consumer.opens==opensBefore+1,
                  std::format("a consumer holding the dead producer's fence sees it as stale and reads the new frame ({},{},{}) {}",px.r,px.g,px.b,consumer.why));
            consumer.release();
        }
    }
}
}

int main(int argc,char** argv){
    bool hardwareOnly=false,warpOnly=false;
    for(int i=1;i<argc;++i){hardwareOnly|=std::strcmp(argv[i],"--hardware")==0;warpOnly|=std::strcmp(argv[i],"--warp")==0;}
    ComPtr<IDXGIFactory6> factory;
    if(FAILED(CreateDXGIFactory2(0,IID_PPV_ARGS(&factory)))){std::printf("FAIL DXGI factory\n");return 1;}
    if(!hardwareOnly){
        ComPtr<IDXGIAdapter1> warp;
        if(FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)))){std::printf("FAIL WARP adapter\n");return 1;}
        mode="warp";run(warp.Get());
    }
    if(!warpOnly){
        ComPtr<IDXGIAdapter1> hardware;
        for(UINT i=0;;++i){
            ComPtr<IDXGIAdapter1> a;
            if(factory->EnumAdapterByGpuPreference(i,DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,IID_PPV_ARGS(&a))==DXGI_ERROR_NOT_FOUND)break;
            DXGI_ADAPTER_DESC1 d{};a->GetDesc1(&d);
            if(d.Flags&DXGI_ADAPTER_FLAG_SOFTWARE)continue;
            if(SUCCEEDED(D3D12CreateDevice(a.Get(),D3D_FEATURE_LEVEL_11_0,__uuidof(ID3D12Device),nullptr))){hardware=a;break;}
        }
        if(hardware){mode="hardware";run(hardware.Get());}
        else if(hardwareOnly){std::printf("FAIL no hardware D3D12 adapter\n");return 1;}
        else std::printf("SKIP [hardware] no hardware D3D12 adapter\n");
    }
    std::printf("%d passed, %d failed\n",passes,failures);
    return failures?1:0;
}
