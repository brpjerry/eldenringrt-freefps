// SPDX-License-Identifier: BSD-3-Clause
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include "er_batch.hpp"
#include "er_batch_test_device.hpp"
#include <vector>
#include <array>
#include <iostream>
#include <stdexcept>
#include <string>
#include <cstring>
using Microsoft::WRL::ComPtr;
extern "C" unsigned ERBatchControl(unsigned);
extern "C" unsigned ERBatchBarrierOpt(unsigned);
extern "C" unsigned ERBatchCoalesce(unsigned);
extern "C" unsigned ERBatchAnimOverlap(unsigned);
extern "C" unsigned ERBatchCompactStatic(unsigned);
extern "C" unsigned ERBatchAsyncBlas(unsigned);
extern "C" void ERBatchTick(uint64_t);
extern "C" void ERBatchStatus(char*,unsigned);
void check(HRESULT hr){if(FAILED(hr))throw std::runtime_error("D3D12 failure "+std::to_string(static_cast<unsigned>(hr)));}
uint64_t aligned(uint64_t n){return (n+255)&~255ull;}
void uav(ID3D12GraphicsCommandList*l){D3D12_RESOURCE_BARRIER b={};b.Type=D3D12_RESOURCE_BARRIER_TYPE_UAV;l->ResourceBarrier(1,&b);}
ComPtr<ID3D12Resource> buffer(ID3D12Device*d,uint64_t size,D3D12_HEAP_TYPE heap,D3D12_RESOURCE_STATES state,D3D12_RESOURCE_FLAGS flags=D3D12_RESOURCE_FLAG_NONE){
    D3D12_HEAP_PROPERTIES h={};h.Type=heap;D3D12_RESOURCE_DESC r={};r.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;r.Width=size;
    r.Height=1;r.DepthOrArraySize=1;r.MipLevels=1;r.SampleDesc.Count=1;r.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;r.Flags=flags;
    ComPtr<ID3D12Resource> result;check(d->CreateCommittedResource(&h,D3D12_HEAP_FLAG_NONE,&r,state,nullptr,IID_PPV_ARGS(&result)));
    er_batch::committed_resource(result.Get(),D3D12_HEAP_FLAG_NONE);return result;
}
int main(){try{
    ComPtr<ID3D12Debug> debug;bool debug_on=SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)));if(debug_on)debug->EnableDebugLayer();
    ComPtr<IDXGIFactory6> factory;check(CreateDXGIFactory2(0,IID_PPV_ARGS(&factory)));
    ComPtr<IDXGIAdapter1> adapter;check(factory->EnumAdapterByGpuPreference(0,DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,IID_PPV_ARGS(&adapter)));
    DXGI_ADAPTER_DESC1 adapter_desc;adapter->GetDesc1(&adapter_desc);std::wcout<<L"Adapter: "<<adapter_desc.Description<<L"\n";
    ComPtr<ID3D12Device5> device;check(D3D12CreateDevice(adapter.Get(),D3D_FEATURE_LEVEL_12_1,IID_PPV_ARGS(&device)));
    ComPtr<ID3D12InfoQueue> info;device.As(&info);
    D3D12_COMMAND_QUEUE_DESC qd={};ComPtr<ID3D12CommandQueue> queue;check(device->CreateCommandQueue(&qd,IID_PPV_ARGS(&queue)));
    ComPtr<ID3D12CommandAllocator> allocator;check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&allocator)));
    ComPtr<ID3D12GraphicsCommandList4> list;check(device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,allocator.Get(),nullptr,IID_PPV_ARGS(&list)));
    ComPtr<ID3D12Fence> fence;check(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence)));uint64_t serial=0;
    HANDLE event=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!event)throw std::runtime_error("No fence event");
    reshade::d3d12::device_impl adapter_device(device.Get());er_batch::state batch;batch.init(&adapter_device,list.Get());
    auto submit=[&](){batch.flush("Close");check(list->Close());ID3D12CommandList*l=list.Get();queue->ExecuteCommandLists(1,&l);
        er_batch::submitted(queue.Get(),batch.scratch());
        check(queue->Signal(fence.Get(),++serial));check(fence->SetEventOnCompletion(serial,event));
        if(WaitForSingleObject(event,10000)!=WAIT_OBJECT_0)throw std::runtime_error("GPU fence timeout");
        check(device->GetDeviceRemovedReason());batch.reset();check(allocator->Reset());check(list->Reset(allocator.Get(),nullptr));};
    // Distinct, nondegenerate triangles and distinct BLAS destinations.
    constexpr unsigned count=32,triangles=256;
    std::vector<float> vertices(triangles*9);
    for(unsigned i=0;i<triangles;++i){float x=float(i%16)*2,y=float(i/16)*2;
        const float t[9]={x,y,0,x+1,y,0,x,y+1,0};std::memcpy(vertices.data()+i*9,t,sizeof(t));}
    auto upload=buffer(device.Get(),vertices.size()*4,D3D12_HEAP_TYPE_UPLOAD,D3D12_RESOURCE_STATE_GENERIC_READ);
    void*data=nullptr;check(upload->Map(0,nullptr,&data));std::memcpy(data,vertices.data(),vertices.size()*4);upload->Unmap(0,nullptr);
    D3D12_HEAP_DESC input_heap_desc={};input_heap_desc.SizeInBytes=3*65536;input_heap_desc.Properties.Type=D3D12_HEAP_TYPE_DEFAULT;input_heap_desc.Flags=D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    ComPtr<ID3D12Heap> input_heap;check(device->CreateHeap(&input_heap_desc,IID_PPV_ARGS(&input_heap)));
    auto input_desc=upload->GetDesc();ComPtr<ID3D12Resource> input,nonoverlap;
    check(device->CreatePlacedResource(input_heap.Get(),0,&input_desc,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&input)));
    er_batch::placed_resource(input.Get(),input_heap.Get(),0);
    check(device->CreatePlacedResource(input_heap.Get(),65536,&input_desc,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,nullptr,IID_PPV_ARGS(&nonoverlap)));
    er_batch::placed_resource(nonoverlap.Get(),input_heap.Get(),65536);
    list->CopyBufferRegion(input.Get(),0,upload.Get(),0,vertices.size()*4);
    D3D12_RESOURCE_BARRIER transition={};transition.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;transition.Transition.pResource=input.Get();
    transition.Transition.StateBefore=D3D12_RESOURCE_STATE_COPY_DEST;transition.Transition.StateAfter=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    transition.Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;list->ResourceBarrier(1,&transition);
    D3D12_RAYTRACING_GEOMETRY_DESC geometry={};geometry.Type=D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;geometry.Flags=D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
    geometry.Triangles.VertexBuffer={input->GetGPUVirtualAddress(),12};geometry.Triangles.VertexCount=triangles*3;geometry.Triangles.VertexFormat=DXGI_FORMAT_R32G32B32_FLOAT;
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs={};inputs.Type=D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
    inputs.Flags=D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE|D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
    inputs.DescsLayout=D3D12_ELEMENTS_LAYOUT_ARRAY;inputs.NumDescs=1;inputs.pGeometryDescs=&geometry;
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO sizes={};device->GetRaytracingAccelerationStructurePrebuildInfo(&inputs,&sizes);
    const auto stride=aligned(sizes.ResultDataMaxSizeInBytes);
    auto result=buffer(device.Get(),stride*count,D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    auto scratch=buffer(device.Get(),aligned((std::max)(sizes.ScratchDataSizeInBytes,sizes.UpdateScratchDataSizeInBytes)),D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    adapter_device.buffers={input.Get(),result.Get(),scratch.Get()};
    std::vector<D3D12_GPU_VIRTUAL_ADDRESS> addresses(count);
    for(unsigned i=0;i<count;++i){addresses[i]=result->GetGPUVirtualAddress()+stride*i;D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC d={};
        d.Inputs=inputs;d.DestAccelerationStructureData=addresses[i];d.ScratchAccelerationStructureData=scratch->GetGPUVirtualAddress();list->BuildRaytracingAccelerationStructure(&d,0,nullptr);uav(list.Get());}
    submit();
    bool last_deferred=false;
    auto update=[&](unsigned i){D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC d={};d.Inputs=inputs;
        d.Inputs.Flags|=D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
        d.DestAccelerationStructureData=d.SourceAccelerationStructureData=addresses[i];d.ScratchAccelerationStructureData=scratch->GetGPUVirtualAddress();
        batch.tag(0x101);last_deferred=batch.build(&d,0);if(!last_deferred){list->BuildRaytracingAccelerationStructure(&d,0,nullptr);uav(list.Get());}};
    // Obtain serialization sizes using the real GPU, then compare exact serialized
    // contents for the same AS addresses after serial and batched refits.
    auto meta=buffer(device.Get(),count*16,D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    auto meta_read=buffer(device.Get(),count*16,D3D12_HEAP_TYPE_READBACK,D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC post={meta->GetGPUVirtualAddress(),D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_SERIALIZATION};
    list->EmitRaytracingAccelerationStructurePostbuildInfo(&post,count,addresses.data());uav(list.Get());
    transition.Transition.pResource=meta.Get();transition.Transition.StateBefore=D3D12_RESOURCE_STATE_UNORDERED_ACCESS;transition.Transition.StateAfter=D3D12_RESOURCE_STATE_COPY_SOURCE;
    list->ResourceBarrier(1,&transition);list->CopyResource(meta_read.Get(),meta.Get());submit();
    check(meta_read->Map(0,nullptr,&data));std::array<uint64_t,count> offsets{},lengths{};uint64_t total=0;
    auto*m=static_cast<D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_SERIALIZATION_DESC*>(data);
    for(unsigned i=0;i<count;++i){offsets[i]=total;lengths[i]=m[i].SerializedSizeInBytes;if(!lengths[i]||lengths[i]>16*1024*1024)throw std::runtime_error("Invalid serialized size");total+=aligned(lengths[i]);}
    meta_read->Unmap(0,nullptr);
    auto zero=buffer(device.Get(),total,D3D12_HEAP_TYPE_UPLOAD,D3D12_RESOURCE_STATE_GENERIC_READ);check(zero->Map(0,nullptr,&data));std::memset(data,0,total);zero->Unmap(0,nullptr);
    auto serialized=buffer(device.Get(),total,D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    auto readback=buffer(device.Get(),total,D3D12_HEAP_TYPE_READBACK,D3D12_RESOURCE_STATE_COPY_DEST);
    auto snapshot=[&](){batch.flush("serialize");list->CopyResource(serialized.Get(),zero.Get());
        transition.Transition.pResource=serialized.Get();transition.Transition.StateBefore=D3D12_RESOURCE_STATE_COPY_DEST;transition.Transition.StateAfter=D3D12_RESOURCE_STATE_UNORDERED_ACCESS;list->ResourceBarrier(1,&transition);
        for(unsigned i=0;i<count;++i)list->CopyRaytracingAccelerationStructure(serialized->GetGPUVirtualAddress()+offsets[i],addresses[i],D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_SERIALIZE);
        uav(list.Get());transition.Transition.StateBefore=D3D12_RESOURCE_STATE_UNORDERED_ACCESS;transition.Transition.StateAfter=D3D12_RESOURCE_STATE_COPY_SOURCE;list->ResourceBarrier(1,&transition);
        list->CopyResource(readback.Get(),serialized.Get());transition.Transition.StateBefore=D3D12_RESOURCE_STATE_COPY_SOURCE;transition.Transition.StateAfter=D3D12_RESOURCE_STATE_COPY_DEST;list->ResourceBarrier(1,&transition);submit();
        check(readback->Map(0,nullptr,&data));std::vector<unsigned char> bytes(total);std::memcpy(bytes.data(),data,total);readback->Unmap(0,nullptr);return bytes;};
    ERBatchControl(0);for(unsigned i=0;i<count;++i)update(i);auto reference=snapshot();
    auto batches_so_far=[&](){char text[2048];ERBatchStatus(text,sizeof(text));const std::string s(text);const auto at=s.find(" batches=");return std::stoull(s.substr(at+9));};
    // Bugs caught: 0, False positives: 0
    // Audit mode must model batch mode's arena sizing: same group boundaries.
    const auto audit_start=batches_so_far();ERBatchControl(1);for(unsigned i=0;i<count;++i){batch.tag(1);batch.dispatch();update(i);}snapshot();
    const auto audit_batches=batches_so_far()-audit_start;
    const auto batch_start=batches_so_far();ERBatchControl(2);for(unsigned i=0;i<count;++i){batch.tag(1);batch.dispatch();update(i);}auto batched=snapshot();
    if(batches_so_far()-batch_start!=audit_batches)throw std::runtime_error("Audit and batch modes formed different groups");
    if(reference!=batched)throw std::runtime_error("Serial/batched serialized geometry differs");
    std::cout<<"PASS: 32 batched updates match serial AS serialization byte-for-byte ("<<total<<" bytes).\n";
    ComPtr<ID3D12Resource> alias;
    check(device->CreatePlacedResource(input_heap.Get(),0,&input_desc,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,nullptr,IID_PPV_ARGS(&alias)));
    er_batch::placed_resource(alias.Get(),input_heap.Get(),0);
    update(0);if(last_deferred)throw std::runtime_error("Aliased input was admitted");
    er_batch::forget_resource(alias.Get());alias.Reset();update(1);
    if(!last_deferred)throw std::runtime_error("Nonaliasing placed input was rejected");
    auto alias_test=snapshot();if(reference!=alias_test)throw std::runtime_error("Alias fallback mismatch");
    std::cout<<"PASS: nonoverlapping placed resources accepted, alias rejected, destruction re-enables safe allocation.\n";
    // A repeated destination must force an ordering boundary.
    update(0);update(1);update(0);auto repeated=snapshot();if(reference!=repeated)throw std::runtime_error("Repeated destination mismatch");
    // An input transition must flush while the buffer is still readable.
    update(0);update(1);transition.Transition.pResource=input.Get();transition.Transition.StateBefore=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;transition.Transition.StateAfter=D3D12_RESOURCE_STATE_COPY_SOURCE;
    batch.barrier(1,&transition);list->ResourceBarrier(1,&transition);std::swap(transition.Transition.StateBefore,transition.Transition.StateAfter);batch.barrier(1,&transition);list->ResourceBarrier(1,&transition);
    batch.tag(0);batch.dispatch();update(2);submit();
    for(unsigned n=0;n<10;++n){for(unsigned i=0;i<count;++i)update(i);submit();}
    // Hold an actual GPU submission behind a CPU-controlled fence. Releasing
    // its command-list lease must not make the in-flight scratch reusable.
    ComPtr<ID3D12Fence> gate;check(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&gate)));
    struct release_gate {ID3D12Fence*f;~release_gate(){f->Signal(1);}} gate_guard{gate.Get()};
    // Bugs caught: 1, False positives: 0
    // Only the pool may own the arena once the list is reset; its fence
    // receipt alone must keep it in flight until the gate opens.
    update(0);batch.flush("Close");check(list->Close());
    std::weak_ptr<er_batch::arena> first_weak;const er_batch::arena*first_identity=nullptr;
    {
        auto first_arenas=batch.scratch();if(first_arenas.size()!=1)throw std::runtime_error("Expected one scratch arena");
        first_weak=first_arenas.front();first_identity=first_arenas.front().get();
        check(queue->Wait(gate.Get(),1));ID3D12CommandList*first_list=list.Get();queue->ExecuteCommandLists(1,&first_list);
        er_batch::submitted(queue.Get(),first_arenas);
    }
    batch.reset();
    if(first_weak.expired())throw std::runtime_error("Pool released an in-flight arena");
    if(er_batch::scratch_idle(first_weak.lock()))throw std::runtime_error("In-flight arena reported idle: submission fence not recorded");
    ComPtr<ID3D12CommandAllocator> second_allocator;check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&second_allocator)));
    ComPtr<ID3D12GraphicsCommandList4> second_list;check(device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,second_allocator.Get(),nullptr,IID_PPV_ARGS(&second_list)));
    er_batch::state second_batch;second_batch.init(&adapter_device,second_list.Get());
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC second_desc={};second_desc.Inputs=inputs;
    second_desc.Inputs.Flags|=D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
    second_desc.SourceAccelerationStructureData=second_desc.DestAccelerationStructureData=addresses[1];
    second_desc.ScratchAccelerationStructureData=scratch->GetGPUVirtualAddress();
    second_batch.tag(0x101);
    if(!second_batch.build(&second_desc,0) || second_batch.scratch().empty() || second_batch.scratch().front().get()==first_identity)throw std::runtime_error("In-flight scratch reused");
    second_batch.flush("Close");check(second_list->Close());ID3D12CommandList*second_submission=second_list.Get();queue->ExecuteCommandLists(1,&second_submission);
    er_batch::submitted(queue.Get(),second_batch.scratch());check(queue->Signal(fence.Get(),++serial));
    check(gate->Signal(1));check(fence->SetEventOnCompletion(serial,event));
    if(WaitForSingleObject(event,10000)!=WAIT_OBJECT_0)throw std::runtime_error("Deferred scratch test timeout");
    if(!er_batch::scratch_idle(first_weak.lock()))throw std::runtime_error("Arena not reusable after its submission completed");
    check(device->GetDeviceRemovedReason());second_batch.reset();check(allocator->Reset());check(list->Reset(allocator.Get(),nullptr));
    if(reference!=snapshot())throw std::runtime_error("Deferred scratch serialization mismatch");
    std::cout<<"PASS: GPU fence prevents reuse of in-flight scratch after command-list lease release.\n";
    char status[2048];ERBatchStatus(status,sizeof(status));std::cout<<status<<"\n";
    // Bugs caught: 0, False positives: 0
    // Scratch arenas are sized to the refits: these small updates must not
    // reserve fixed 8 MiB arenas per command list (1.0.3 used 16 MiB here).
    {
        const std::string text(status);const auto at=text.find("scratch_kib=");
        if(at==std::string::npos || std::stoull(text.substr(at+12))>=8*1024)throw std::runtime_error("Scratch pool not right-sized: "+text);
        std::cout<<"PASS: scratch arenas sized to refit needs.\n";
    }
    auto stat_u64=[&](const char*key)->uint64_t{
        char buf[2048];ERBatchStatus(buf,sizeof(buf));
        const std::string s(buf);const std::string needle=std::string(" ")+key+"=";
        const auto pos=s.find(needle);if(pos==std::string::npos)throw std::runtime_error("Missing stat "+std::string(key));
        return std::stoull(s.substr(pos+needle.size()));
    };
    // Bugs caught: 0, False positives: 0
    // BarrierOpt=2 must cancel zero-work A->B->A pairs, collapse A->B->C, and
    // defer SRV->RTV transitions across unrelated CopyBufferRegion/Dispatch calls.
    {
        ERBatchBarrierOpt(2);
        const uint64_t elided0=stat_u64("elided_barriers");
        D3D12_HEAP_PROPERTIES hp={};hp.Type=D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td={};td.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;td.Width=64;td.Height=64;
        td.DepthOrArraySize=1;td.MipLevels=1;td.Format=DXGI_FORMAT_R8G8B8A8_UNORM;td.SampleDesc.Count=1;
        td.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        ComPtr<ID3D12Resource> rt_tex;
        check(device->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&td,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE|D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,nullptr,IID_PPV_ARGS(&rt_tex)));
        auto mk_trans=[](ID3D12Resource*r,D3D12_RESOURCE_STATES sb,D3D12_RESOURCE_STATES sa){
            D3D12_RESOURCE_BARRIER b={};b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource=r;b.Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore=sb;b.Transition.StateAfter=sa;return b;};
        const D3D12_RESOURCE_STATES all_srv=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE|D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        // 1) Pure A->B->A cancels completely, leaving list empty.
        auto b1=mk_trans(rt_tex.Get(),all_srv,D3D12_RESOURCE_STATE_RENDER_TARGET);
        auto b2=mk_trans(rt_tex.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,all_srv);
        if(!batch.barrier(1,&b1) || !batch.barrier(1,&b2))throw std::runtime_error("BarrierOpt did not absorb transition");
        if(!batch.empty())throw std::runtime_error("Canceled A->B->A pair left list non-empty");
        // 2) SRV->RTV deferred across unrelated CopyBufferRegion cancels against RTV->SRV.
        auto copy_dst=buffer(device.Get(),256,D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_COPY_DEST);
        if(!batch.barrier(1,&b1))throw std::runtime_error("BarrierOpt did not absorb deferred RTV enter");
        batch.flush_copy_buffer(copy_dst.Get(),upload.Get());
        list->CopyBufferRegion(copy_dst.Get(),0,upload.Get(),0,256);
        if(!batch.barrier(1,&b2))throw std::runtime_error("BarrierOpt did not cancel RTV pair across CopyBufferRegion");
        // 3) A->B->C collapses to A->C.
        auto b3=mk_trans(rt_tex.Get(),all_srv,D3D12_RESOURCE_STATE_COPY_SOURCE);
        auto b4=mk_trans(rt_tex.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_RENDER_TARGET);
        auto b5=mk_trans(rt_tex.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,all_srv);
        batch.barrier(1,&b3);batch.barrier(1,&b4);batch.barrier(1,&b5);
        submit();
        if(stat_u64("elided_barriers")<elided0+6)throw std::runtime_error("BarrierOpt did not record expected elisions");
        ERBatchBarrierOpt(0);
        std::cout<<"PASS: BarrierOpt=2 cancels A->B->A, collapses A->B->C, and defers SRV->RTV across CopyBufferRegion.\n";
    }
    // Bugs caught: 0, False positives: 0
    // A UAV->B->UAV round trip orders the dispatches before and after it, so BarrierOpt must not cancel it,
    // also when the way back is collapsed from several steps. B->UAV->B with no work inside orders nothing.
    for(const unsigned opt:{1u,2u}){
        ERBatchBarrierOpt(opt);
        auto written=buffer(device.Get(),256,D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        auto step=[&](D3D12_RESOURCE_STATES sb,D3D12_RESOURCE_STATES sa){
            D3D12_RESOURCE_BARRIER b={};b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;b.Transition.pResource=written.Get();
            b.Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;b.Transition.StateBefore=sb;b.Transition.StateAfter=sa;
            if(!batch.barrier(1,&b))throw std::runtime_error("BarrierOpt did not absorb a UAV transition");};
        constexpr auto ua=D3D12_RESOURCE_STATE_UNORDERED_ACCESS,srv=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,copy=D3D12_RESOURCE_STATE_COPY_SOURCE;
        const uint64_t kept=stat_u64("kept_uav_pairs"),merged=stat_u64("merged_barriers");
        step(ua,srv);step(srv,ua);
        if(batch.empty()||stat_u64("kept_uav_pairs")!=kept+1)throw std::runtime_error("BarrierOpt canceled a UAV round trip");
        if(stat_u64("merged_barriers")!=merged)throw std::runtime_error("BarrierOpt counted two separate barrier calls as merged");
        submit();
        step(ua,srv);step(srv,copy);step(copy,ua);
        if(batch.empty()||stat_u64("kept_uav_pairs")!=kept+2)throw std::runtime_error("BarrierOpt canceled a UAV round trip of three steps");
        submit();
        step(ua,srv);submit();
        step(srv,ua);step(ua,srv);
        if(!batch.empty())throw std::runtime_error("BarrierOpt kept an unused UAV entry");
        submit();
    }
    ERBatchBarrierOpt(0);
    std::cout<<"PASS: BarrierOpt keeps UAV->B->UAV round trips.\n";
    // Bugs caught: 0, False positives: 0
    // AnimOverlap=2 (Enhanced Barrier SyncBefore=NONE) must hold post-anim transitions,
    // elide deferred BLAS UAV barriers, and produce byte-identical BLAS output.
    {
        ERBatchAnimOverlap(2);
        const uint64_t held0=stat_u64("anim_held_post"),pre0=stat_u64("anim_elided_pre"),uav0=stat_u64("anim_elided_uav");
        std::vector<ComPtr<ID3D12Resource>> anim_bufs;
        for(unsigned i=0;i<4;++i){
            anim_bufs.push_back(buffer(device.Get(),256,D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
        }
        for(unsigned i=0;i<4;++i){
            D3D12_RESOURCE_BARRIER pre={};pre.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            pre.Transition.pResource=anim_bufs[i].Get();pre.Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            pre.Transition.StateBefore=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;pre.Transition.StateAfter=D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            if(!batch.barrier(1,&pre))list->ResourceBarrier(1,&pre);
            batch.tag(1);batch.dispatch();
            D3D12_RESOURCE_BARRIER post=pre;std::swap(post.Transition.StateBefore,post.Transition.StateAfter);
            if(!batch.barrier(1,&post))list->ResourceBarrier(1,&post);
            update(i);
            D3D12_RESOURCE_BARRIER ub={};ub.Type=D3D12_RESOURCE_BARRIER_TYPE_UAV;ub.UAV.pResource=result.Get();
            if(!batch.barrier(1,&ub))list->ResourceBarrier(1,&ub);
        }
        auto aov_snap=snapshot();
        if(reference!=aov_snap)throw std::runtime_error("AnimOverlap=2 serialized geometry mismatch");
        if(stat_u64("anim_held_post")<held0+4 || stat_u64("anim_elided_pre")<pre0+3 || stat_u64("anim_elided_uav")<uav0+4)
            throw std::runtime_error("AnimOverlap=2 counters did not advance as expected");
        // Bugs caught: 0, False positives: 0
        // Held post-anim transition must flush before CopyBufferRegion, and
        // count > 16 pre-anim transitions in AnimOverlap=2 must fall back instead of dropping.
        {
            auto copy_src=buffer(device.Get(),256,D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            auto copy_dst=buffer(device.Get(),256,D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_COPY_DEST);
            D3D12_RESOURCE_BARRIER pre={};pre.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            pre.Transition.pResource=copy_src.Get();pre.Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            pre.Transition.StateBefore=D3D12_RESOURCE_STATE_COPY_SOURCE;pre.Transition.StateAfter=D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            if(!batch.barrier(1,&pre))list->ResourceBarrier(1,&pre);
            batch.tag(1);batch.dispatch();
            D3D12_RESOURCE_BARRIER post=pre;std::swap(post.Transition.StateBefore,post.Transition.StateAfter);
            if(!batch.barrier(1,&post))throw std::runtime_error("Expected post-anim transition to be held");
            batch.flush_copy_buffer(copy_dst.Get(),copy_src.Get());
            list->CopyBufferRegion(copy_dst.Get(),0,copy_src.Get(),0,256);
            submit();
            // Trigger an active anim run, then send 17 pre-anim transitions at once.
            std::vector<ComPtr<ID3D12Resource>> many_bufs;
            D3D12_RESOURCE_BARRIER many_pre[17]={};
            for(unsigned i=0;i<17;++i){
                many_bufs.push_back(buffer(device.Get(),256,D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
                many_pre[i].Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                many_pre[i].Transition.pResource=many_bufs[i].Get();
                many_pre[i].Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                many_pre[i].Transition.StateBefore=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                many_pre[i].Transition.StateAfter=D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            }
            update(0);
            const uint64_t pre_before=stat_u64("anim_elided_pre");
            if(batch.barrier(17,many_pre))throw std::runtime_error("AnimOverlap=2 dropped count>16 pre-anim barriers");
            list->ResourceBarrier(17,many_pre);
            if(stat_u64("anim_elided_pre")!=pre_before)throw std::runtime_error("AnimOverlap=2 counted fallback barriers as elided");
            submit();
        }
        ERBatchAnimOverlap(0);
        std::cout<<"PASS: AnimOverlap=2 Enhanced Barriers, CopyBufferRegion held-flush, and >16 fallback.\n";
    }
    // Bugs caught: 0, False positives: 0
    // AsyncBLAS=1 + CoalesceSubmits=2 must offload deferred BLAS refits across multiple
    // lists into one async compute mega-batch, skip empty command lists, fence-wait before
    // CopyRaytracingAccelerationStructure, and match serial BLAS serialization byte-for-byte.
    {
        ERBatchCoalesce(2);
        ERBatchAsyncBlas(1);
        const uint64_t ab0=stat_u64("async_batches"),abld0=stat_u64("async_builds"),aw0=stat_u64("async_waits"),sk0=stat_u64("skipped_empty_cls");
        // List 1: first half of BLAS updates.
        for(unsigned i=0;i<count/2;++i){batch.tag(1);batch.dispatch();update(i);}
        batch.flush("Close");check(list->Close());
        if(!batch.has_async_builds())throw std::runtime_error("AsyncBLAS did not queue async builds on list 1");
        // List 2: second half of BLAS updates.
        check(second_allocator->Reset());check(second_list->Reset(second_allocator.Get(),nullptr));
        for(unsigned i=count/2;i<count;++i){
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC d={};d.Inputs=inputs;
            d.Inputs.Flags|=D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
            d.SourceAccelerationStructureData=d.DestAccelerationStructureData=addresses[i];
            d.ScratchAccelerationStructureData=scratch->GetGPUVirtualAddress();
            second_batch.tag(1);second_batch.dispatch();second_batch.tag(0x101);
            if(!second_batch.build(&d,0))throw std::runtime_error("AsyncBLAS list 2 refit not deferred");
        }
        second_batch.flush("Close");check(second_list->Close());
        // List 3: completely empty list (must be skipped by CoalesceSubmits=2).
        ComPtr<ID3D12CommandAllocator> empty_alloc;check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&empty_alloc)));
        ComPtr<ID3D12GraphicsCommandList4> empty_list;check(device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,empty_alloc.Get(),nullptr,IID_PPV_ARGS(&empty_list)));
        er_batch::state empty_state;empty_state.init(&adapter_device,empty_list.Get());
        empty_state.flush("Close");check(empty_list->Close());
        // List 4: consumer list serializing BLASes (must trigger Direct->Wait(async_done_fence)).
        ComPtr<ID3D12CommandAllocator> cons_alloc;check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&cons_alloc)));
        ComPtr<ID3D12GraphicsCommandList4> cons_list;check(device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,cons_alloc.Get(),nullptr,IID_PPV_ARGS(&cons_list)));
        er_batch::state cons_state;cons_state.init(&adapter_device,cons_list.Get());
        cons_list->CopyResource(serialized.Get(),zero.Get());
        transition.Transition.pResource=serialized.Get();transition.Transition.StateBefore=D3D12_RESOURCE_STATE_COPY_DEST;transition.Transition.StateAfter=D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        cons_list->ResourceBarrier(1,&transition);
        for(unsigned i=0;i<count;++i){
            cons_state.flush("CopyRaytracingAccelerationStructure");
            cons_list->CopyRaytracingAccelerationStructure(serialized->GetGPUVirtualAddress()+offsets[i],addresses[i],D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_SERIALIZE);
        }
        uav(cons_list.Get());transition.Transition.StateBefore=D3D12_RESOURCE_STATE_UNORDERED_ACCESS;transition.Transition.StateAfter=D3D12_RESOURCE_STATE_COPY_SOURCE;cons_list->ResourceBarrier(1,&transition);
        cons_list->CopyResource(readback.Get(),serialized.Get());
        transition.Transition.StateBefore=D3D12_RESOURCE_STATE_COPY_SOURCE;transition.Transition.StateAfter=D3D12_RESOURCE_STATE_COPY_DEST;cons_list->ResourceBarrier(1,&transition);
        cons_state.flush("Close");check(cons_list->Close());
        ID3D12CommandList *cls[4]={list.Get(),second_list.Get(),empty_list.Get(),cons_list.Get()};
        er_batch::state *sts[4]={&batch,&second_batch,&empty_state,&cons_state};
        er_batch::execute_lists(queue.Get(),4,cls,sts,{});
        er_batch::flush_queue(queue.Get());
        check(queue->Signal(fence.Get(),++serial));check(fence->SetEventOnCompletion(serial,event));
        if(WaitForSingleObject(event,10000)!=WAIT_OBJECT_0)throw std::runtime_error("AsyncBLAS fence timeout");
        check(device->GetDeviceRemovedReason());
        check(readback->Map(0,nullptr,&data));std::vector<unsigned char> async_bytes(total);std::memcpy(async_bytes.data(),data,total);readback->Unmap(0,nullptr);
        if(reference!=async_bytes)throw std::runtime_error("AsyncBLAS serialized geometry mismatch");
        if(stat_u64("async_batches")<ab0+1 || stat_u64("async_builds")<abld0+count || stat_u64("async_waits")<aw0+1 || stat_u64("skipped_empty_cls")<sk0+1)
            throw std::runtime_error("AsyncBLAS/Coalesce counters did not advance as expected");
        // Bugs caught: 0, False positives: 0
        // Unverified compute and ExecuteIndirect must mark rt_consumer, and a second
        // consuming command queue must also wait on the in-flight async BLAS fence.
        {
            ComPtr<ID3D12CommandQueue> queue2;check(device->CreateCommandQueue(&qd,IID_PPV_ARGS(&queue2)));
            ComPtr<ID3D12CommandAllocator> q2_alloc;check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&q2_alloc)));
            ComPtr<ID3D12GraphicsCommandList4> q2_list;check(device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,q2_alloc.Get(),nullptr,IID_PPV_ARGS(&q2_list)));
            er_batch::state q2_state;q2_state.init(&adapter_device,q2_list.Get());
            q2_state.tag(0);q2_state.dispatch();
            if(!q2_state.has_rt_consumer())throw std::runtime_error("Unverified compute dispatch did not set rt_consumer");
            q2_state.flush("Close");check(q2_list->Close());
            const uint64_t aw_before_q2=stat_u64("async_waits");
            ID3D12CommandList *q2_cls[1]={q2_list.Get()};
            er_batch::state *q2_sts[1]={&q2_state};
            er_batch::execute_lists(queue2.Get(),1,q2_cls,q2_sts,{});
            er_batch::flush_queue(queue2.Get());
            if(stat_u64("async_waits")!=aw_before_q2+1)throw std::runtime_error("Second queue did not wait on in-flight async BLAS fence");
            check(queue2->Signal(fence.Get(),++serial));check(fence->SetEventOnCompletion(serial,event));
            if(WaitForSingleObject(event,10000)!=WAIT_OBJECT_0)throw std::runtime_error("Queue2 fence timeout");
            q2_state.reset();
            q2_state.flush("ExecuteIndirect");
            if(!q2_state.has_rt_consumer())throw std::runtime_error("ExecuteIndirect did not set rt_consumer");
        }
        ERBatchAsyncBlas(0);
        ERBatchCoalesce(0);
        batch.reset();second_batch.reset();check(allocator->Reset());check(list->Reset(allocator.Get(),nullptr));
        std::cout<<"PASS: AsyncBLAS=1 + CoalesceSubmits=2 mega-batch, unverified compute, and 2nd-queue wait.\n";
    }
    // Bugs caught: 0, False positives: 0
    // CompactStaticBLAS=1 must inject ALLOW_COMPACTION in prebuild+build and compact
    // static PREFER_FAST_TRACE BLASes in-place before TLAS build without errors.
    {
        ERBatchCompactStatic(1);
        const uint64_t cq0=stat_u64("compact_q"),cd0=stat_u64("compact_done");
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS static_in={};
        static_in.Type=D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        static_in.Flags=D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
        static_in.DescsLayout=D3D12_ELEMENTS_LAYOUT_ARRAY;static_in.NumDescs=1;static_in.pGeometryDescs=&geometry;
        auto pre_in=static_in;er_batch::adjust_prebuild_info(pre_in);
        if((pre_in.Flags&D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION)==0)
            throw std::runtime_error("adjust_prebuild_info did not add ALLOW_COMPACTION");
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO sinfo={};
        device->GetRaytracingAccelerationStructurePrebuildInfo(&pre_in,&sinfo);
        auto static_blas=buffer(device.Get(),aligned(sinfo.ResultDataMaxSizeInBytes),D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        auto static_scr=buffer(device.Get(),aligned(sinfo.ScratchDataSizeInBytes),D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        adapter_device.buffers.push_back(static_blas.Get());
        adapter_device.buffers.push_back(static_scr.Get());
        // Undersized scratch buffer must prevent ALLOW_COMPACTION injection.
        if(sinfo.ScratchDataSizeInBytes>512){
            auto tiny_scr=buffer(device.Get(),256,D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            adapter_device.buffers.push_back(tiny_scr.Get());
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bad_bd={};bad_bd.Inputs=static_in;
            bad_bd.DestAccelerationStructureData=static_blas->GetGPUVirtualAddress();
            bad_bd.ScratchAccelerationStructureData=tiny_scr->GetGPUVirtualAddress();
            if(batch.build(&bad_bd,0))throw std::runtime_error("CompactStaticBLAS accepted undersized scratch buffer");
            adapter_device.buffers.pop_back();
        }
        ERBatchTick(100);
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bd={};bd.Inputs=static_in;
        bd.DestAccelerationStructureData=static_blas->GetGPUVirtualAddress();
        bd.ScratchAccelerationStructureData=static_scr->GetGPUVirtualAddress();
        if(!batch.build(&bd,0))throw std::runtime_error("CompactStaticBLAS did not intercept static BLAS build");
        submit();
        if(stat_u64("compact_q")!=cq0+1)throw std::runtime_error("CompactStaticBLAS did not queue compaction");
        // Trigger copy_size (frame+4) and compact+clone (frame+8) before a TLAS build.
        D3D12_RAYTRACING_INSTANCE_DESC inst={};inst.Transform[0][0]=inst.Transform[1][1]=inst.Transform[2][2]=1.0f;
        inst.InstanceMask=1;inst.AccelerationStructure=static_blas->GetGPUVirtualAddress();
        auto inst_buf=buffer(device.Get(),sizeof(inst),D3D12_HEAP_TYPE_UPLOAD,D3D12_RESOURCE_STATE_GENERIC_READ);
        check(inst_buf->Map(0,nullptr,&data));std::memcpy(data,&inst,sizeof(inst));inst_buf->Unmap(0,nullptr);
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS tlas_in={};
        tlas_in.Type=D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;tlas_in.NumDescs=1;
        tlas_in.DescsLayout=D3D12_ELEMENTS_LAYOUT_ARRAY;tlas_in.InstanceDescs=inst_buf->GetGPUVirtualAddress();
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO tinfo={};
        device->GetRaytracingAccelerationStructurePrebuildInfo(&tlas_in,&tinfo);
        auto tlas_buf=buffer(device.Get(),aligned(tinfo.ResultDataMaxSizeInBytes),D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        auto tlas_scr=buffer(device.Get(),aligned(tinfo.ScratchDataSizeInBytes),D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC td={};td.Inputs=tlas_in;
        td.DestAccelerationStructureData=tlas_buf->GetGPUVirtualAddress();td.ScratchAccelerationStructureData=tlas_scr->GetGPUVirtualAddress();
        for(uint64_t f : {105ull, 110ull}){
            ERBatchTick(f);
            if(!batch.build(&td,0))list->BuildRaytracingAccelerationStructure(&td,0,nullptr);
            submit();
        }
        if(stat_u64("compact_done")<cd0+1)throw std::runtime_error("CompactStaticBLAS did not complete compaction");
        // Verify compacted static BLAS serializes cleanly with non-zero output.
        auto smeta=buffer(device.Get(),16,D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        auto smeta_rb=buffer(device.Get(),16,D3D12_HEAP_TYPE_READBACK,D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_GPU_VIRTUAL_ADDRESS saddr=static_blas->GetGPUVirtualAddress();
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC spost={smeta->GetGPUVirtualAddress(),D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_SERIALIZATION};
        list->EmitRaytracingAccelerationStructurePostbuildInfo(&spost,1,&saddr);uav(list.Get());
        transition.Transition.pResource=smeta.Get();transition.Transition.StateBefore=D3D12_RESOURCE_STATE_UNORDERED_ACCESS;transition.Transition.StateAfter=D3D12_RESOURCE_STATE_COPY_SOURCE;
        list->ResourceBarrier(1,&transition);list->CopyResource(smeta_rb.Get(),smeta.Get());submit();
        check(smeta_rb->Map(0,nullptr,&data));
        const uint64_t compact_ser_sz=static_cast<D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_SERIALIZATION_DESC*>(data)->SerializedSizeInBytes;
        smeta_rb->Unmap(0,nullptr);
        if(compact_ser_sz==0 || compact_ser_sz>16*1024*1024)throw std::runtime_error("Compacted static BLAS produced invalid serialized size");
        // Bugs caught: 0, False positives: 0
        // Rebuilding a BLAS at the same dest_va must invalidate any pending compaction entry.
        {
            ERBatchTick(120);
            if(!batch.build(&bd,0))throw std::runtime_error("CompactStaticBLAS did not queue second compaction");
            submit();
            const uint64_t cd_before_inv=stat_u64("compact_done");
            // Rebuild at same dest_va with compaction off (simulating sub-allocation reuse).
            ERBatchCompactStatic(0);
            batch.build(&bd,0);
            list->BuildRaytracingAccelerationStructure(&bd,0,nullptr);uav(list.Get());
            submit();
            ERBatchCompactStatic(1);
            for(uint64_t f : {125ull, 130ull}){
                ERBatchTick(f);
                if(!batch.build(&td,0))list->BuildRaytracingAccelerationStructure(&td,0,nullptr);
                submit();
            }
            if(stat_u64("compact_done")!=cd_before_inv)throw std::runtime_error("Stale compaction entry was not invalidated by rebuild at same VA");
        }
        er_batch::forget_resource(static_blas.Get());
        ERBatchCompactStatic(0);
        std::cout<<"PASS: CompactStaticBLAS=1 compacted static BLAS (serialized "<<compact_ser_sz<<" bytes), checked scratch bounds, and invalidated stale VA.\n";
    }
    size_t errors=0;if(info){for(UINT64 i=0;i<info->GetNumStoredMessages();++i){SIZE_T size=0;info->GetMessage(i,nullptr,&size);std::vector<unsigned char> storage(size);auto*msg=reinterpret_cast<D3D12_MESSAGE*>(storage.data());
        info->GetMessage(i,msg,&size);if(msg->Severity<=D3D12_MESSAGE_SEVERITY_ERROR){++errors;std::cerr<<msg->pDescription<<"\n";}}}
    check(list->Close());CloseHandle(event);er_batch::forget_resource(input.Get());er_batch::forget_resource(nonoverlap.Get());
    if(errors)throw std::runtime_error("D3D12 validation errors: "+std::to_string(errors));
    std::cout<<"PASS: conflict/transition boundaries, scratch reuse, device status; debug_layer="<<debug_on<<" errors="<<errors<<"\n";return 0;
}catch(const std::exception&e){std::cerr<<"FAIL: "<<e.what()<<"\n";return 1;}}
