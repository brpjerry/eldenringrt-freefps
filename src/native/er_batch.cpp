// SPDX-License-Identifier: BSD-3-Clause
// Experimental D3D12 RT refit batching, animation compute barrier overlap,
// async compute BLAS refits, barrier/submit optimization, and static BLAS compaction.
#include "er_batch.hpp"
#include "er_scratch_policy.hpp"
#ifdef ER_BATCH_STANDALONE
#include "er_batch_test_device.hpp"
#else
#include "d3d12_command_list.hpp"
#include "d3d12_impl_device.hpp"
#endif
#include <wrl/client.h>
#include <array>
#include <atomic>
#include <algorithm>
#include <fstream>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <cstring>
#include <limits>
using Microsoft::WRL::ComPtr;
namespace er_batch {
namespace {
const GUID committed_id={0xe7812cc7,0x9157,0x4aaf,{0x9b,0x31,0x71,0xb5,0x3c,0x63,0x9d,0x15}};
// Scratch arenas are sized to the work (er_scratch_policy.hpp): fixed 8 MiB
// arenas per command list let idle lists pin the whole pool.
using scratch_policy::max_arena;
std::atomic<unsigned> mode{0}; // 0 passthrough, 1 audit/simulate, 2 batch
std::atomic<unsigned> barrier_opt{0}; // 0 off, 1 elide empty A->B->A + merge adjacent barriers
std::atomic<unsigned> coalesce_mode{0}; // 0 off, 1 skip empty CLs, 2 skip empty CLs + coalesce ExecuteCommandLists
std::atomic<unsigned> anim_overlap{0}; // 0 off, 1 elide redundant per-object pre-anim barriers, 2 enhanced SyncBefore=NONE
std::atomic<unsigned> compact_static{0}; // 0 off, 1 in-place static BLAS compaction
std::atomic<unsigned> async_blas{0}; // 0 off, 1 offload deferred BLAS refits to an async compute queue
std::atomic<bool> profiling_active{false};
std::atomic<uint64_t> candidates{0},accepted{0},batches{0},multi_batches{0},batched_builds{0},max_batch{0};
std::atomic<uint64_t> reject_post{0},reject_resource{0},reject_input{0},reject_scratch{0},reject_mode{0};
std::atomic<uint64_t> flush_transition{0},flush_alias{0},flush_dispatch{0},flush_work{0},flush_conflict{0};
std::atomic<uint64_t> elided_barriers{0},kept_uav_pairs{0},merged_barrier_calls{0},skipped_empty_cls{0},coalesced_submits{0},emitted_submits{0};
std::atomic<uint64_t> anim_held_post{0},anim_elided_pre{0},anim_elided_uav{0};
std::atomic<uint64_t> compact_queued{0},compact_done{0},compact_orig_kib{0},compact_new_kib{0};
std::atomic<uint64_t> async_blas_batches{0},async_blas_builds{0},async_blas_waits{0},async_blas_dropped{0};
std::atomic<uint64_t> uav_barriers_seen{0},uav_after_blas_seen{0};
std::atomic<uint64_t> async_inflight_atomic{0};
std::atomic<uint32_t> compact_pending_count{0};
std::atomic<uint64_t> live_frame{0},trace_frame{0};
std::mutex trace_mutex;
std::string trace_path;
std::vector<std::string> trace_rows;
std::atomic<uint64_t> list_ids{0};
struct allocation {ID3D12Heap*heap=nullptr;uint64_t begin=0,end=0;unsigned aliases=0;bool safe=false;};
std::mutex allocation_mutex;
std::unordered_map<ID3D12Resource*,allocation> allocations;
std::atomic<uint64_t> allocation_generation{1};
bool independent_allocation(ID3D12Resource*r){
    UINT committed=0,size=sizeof(committed);
    if(SUCCEEDED(r->GetPrivateData(committed_id,&size,&committed)) && committed==1)return true;
    std::lock_guard lock(allocation_mutex);auto it=allocations.find(r);
    return it!=allocations.end() && it->second.safe && it->second.aliases==0;
}
void trace(uint64_t list,const char *event,uint64_t a=0,uint64_t b=0,uint64_t c=0) {
    const auto f=live_frame.load(); if(!f || trace_frame.load()!=f)return;
    std::ostringstream s;s<<f<<','<<list<<','<<event<<','<<a<<','<<b<<','<<c;
    std::lock_guard lock(trace_mutex);if(trace_rows.size()<65536)trace_rows.push_back(s.str());
}
struct region { ID3D12Resource *resource=nullptr; uint64_t begin=0,end=0; };
bool overlap(const region&a,const region&b){return a.begin<b.end && b.begin<a.end;}
uint64_t align256(uint64_t x){return (x+255)&~255ull;}
struct receipt { ComPtr<ID3D12Fence> fence;uint64_t value=0; };
struct queue_state { ComPtr<ID3D12Fence> fence;uint64_t next=0; };
std::mutex pool_mutex;
std::unordered_map<ID3D12CommandQueue*,queue_state> queues;
std::vector<std::shared_ptr<arena>> pool;
struct pending_submit {
    std::vector<ID3D12CommandList*> lists;
    std::vector<state*> states;
    std::vector<std::shared_ptr<arena>> arenas;
    uint64_t call_count = 0;
    bool has_async = false;
};
std::mutex submit_mutex;
std::unordered_map<ID3D12CommandQueue*, pending_submit> pending_submits;

// Static BLAS in-place compaction state.
// Adds ALLOW_COMPACTION to static PREFER_FAST_TRACE BLAS builds, queries compacted size
// via postbuild info, then compacts in-place (COMPACT -> temp -> CLONE back to original GPUVA)
// right before TLAS build once the build's frame has settled.
constexpr uint32_t kCompactSlots = 4096;
struct compact_entry {
    ID3D12Resource *res = nullptr;
    uint64_t dest_va = 0;
    uint64_t orig_bytes = 0;
    uint32_t slot = 0;
    uint64_t build_frame = 0;
    bool copy_size_issued = false;
    uint64_t copy_size_frame = 0;
};
std::mutex compact_mutex;
ID3D12Device *compact_device = nullptr;
ComPtr<ID3D12Resource> compact_size_uav;
ComPtr<ID3D12Resource> compact_size_rb;
ComPtr<ID3D12Resource> compact_temp_as;
std::vector<ComPtr<ID3D12Resource>> compact_temp_retired;
uint64_t compact_temp_bytes = 0;
uint32_t compact_next_slot = 0;
std::vector<compact_entry> compact_pending;

bool ensure_compact_buffers(ID3D12Device *dev) {
    if (compact_size_uav && compact_size_rb && compact_device == dev) return true;
    if (!dev) return false;
    compact_device = dev;
    compact_temp_as.Reset();
    compact_temp_retired.clear();
    compact_temp_bytes = 0;
    D3D12_HEAP_PROPERTIES hp_def = {}; hp_def.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_HEAP_PROPERTIES hp_rb = {}; hp_rb.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = uint64_t(kCompactSlots) * sizeof(uint64_t);
    rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(dev->CreateCommittedResource(&hp_def, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&compact_size_uav))))
        return false;
    rd.Flags = D3D12_RESOURCE_FLAG_NONE;
    if (FAILED(dev->CreateCommittedResource(&hp_rb, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&compact_size_rb))))
        return false;
    return true;
}

bool ensure_compact_temp(ID3D12Device *dev, uint64_t bytes) {
    if (!dev || bytes > (64ull << 20)) return false;
    uint64_t cls = 4ull << 20;
    while (cls < bytes && cls < (64ull << 20)) cls <<= 1;
    if (cls < bytes) return false;
    if (compact_temp_as && compact_temp_bytes >= cls && compact_device == dev) return true;
    D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = cls;
    rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ComPtr<ID3D12Resource> tmp;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, nullptr, IID_PPV_ARGS(&tmp))))
        return false;
    // Keep outgrown temp buffers alive so recorded/in-flight COMPACT/CLONE commands never hit freed GPUVA.
    if (compact_temp_as && compact_device == dev) compact_temp_retired.push_back(std::move(compact_temp_as));
    compact_temp_as = std::move(tmp);
    compact_temp_bytes = cls;
    return true;
}

void invalidate_compact_va(uint64_t dest_va) {
    if (!dest_va || compact_pending_count.load(std::memory_order_relaxed) == 0) return;
    std::lock_guard lk(compact_mutex);
    compact_pending.erase(std::remove_if(compact_pending.begin(), compact_pending.end(),
        [dest_va](const compact_entry &e) {
            return dest_va >= e.dest_va && dest_va < e.dest_va + e.orig_bytes;
        }), compact_pending.end());
    compact_pending_count.store(static_cast<uint32_t>(compact_pending.size()), std::memory_order_relaxed);
}

bool is_compactable_static_blas(const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS &in) {
    return in.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL &&
           (in.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE) == 0 &&
           (in.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE) == 0 &&
           (in.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE) != 0 &&
           (in.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION) == 0;
}

// Async Compute Mega-Batch BLAS Refit state.
// Offloads deferred per-list BLAS refits from direct animation command lists onto a
// dedicated D3D12_COMMAND_LIST_TYPE_COMPUTE queue in one mega-batch, overlapping
// BLAS refits with independent direct-queue graphics work ahead of RT consumers.
constexpr uint32_t kAsyncSlots = 4;
struct async_slot {
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList4> cl4;
    uint64_t fence_val = 0;
};
std::mutex async_mutex;
ID3D12Device *async_device = nullptr;
ComPtr<ID3D12CommandQueue> async_queue;
ComPtr<ID3D12Fence> anim_done_fence;
ComPtr<ID3D12Fence> async_done_fence;
HANDLE async_event = nullptr;
uint64_t anim_fence_val = 0;
uint64_t async_fence_val = 0;
uint64_t async_inflight_val = 0;
std::unordered_map<ID3D12CommandQueue*, uint64_t> async_queue_waited;
uint32_t async_slot_cursor = 0;
async_slot async_slots[kAsyncSlots];
ComPtr<ID3D12Resource> async_scratch_buf;
uint64_t async_scratch_bytes = 0;
bool async_init_failed = false;

void wait_async_fence(uint64_t target) {
    if (!async_done_fence || target == 0) return;
    if (async_done_fence->GetCompletedValue() >= target) return;
    if (!async_event) async_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (async_event && SUCCEEDED(async_done_fence->SetEventOnCompletion(target, async_event))) {
        WaitForSingleObject(async_event, INFINITE);
    }
}

bool ensure_async_compute(ID3D12Device *dev, uint64_t want_scratch, uint64_t min_single_scratch) {
    if (!dev || min_single_scratch > max_arena) return false;
    if (async_init_failed && async_device == dev) return false;
    if (!async_queue || async_device != dev) {
        if (async_done_fence && async_fence_val > 0) wait_async_fence(async_fence_val);
        async_device = dev;
        async_init_failed = false;
        async_queue.Reset(); anim_done_fence.Reset(); async_done_fence.Reset();
        async_scratch_buf.Reset(); async_scratch_bytes = 0;
        anim_fence_val = 0; async_fence_val = 0; async_inflight_val = 0;
        async_queue_waited.clear();
        async_inflight_atomic.store(0, std::memory_order_relaxed); async_slot_cursor = 0;
        for (auto &s : async_slots) { s.alloc.Reset(); s.cl4.Reset(); s.fence_val = 0; }
        D3D12_COMMAND_QUEUE_DESC qd = {};
        qd.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
        if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&async_queue))) ||
            FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&anim_done_fence))) ||
            FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&async_done_fence)))) {
            async_init_failed = true;
            return false;
        }
        for (auto &s : async_slots) {
            if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&s.alloc))) ||
                FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, s.alloc.Get(), nullptr, IID_PPV_ARGS(&s.cl4)))) {
                async_init_failed = true;
                return false;
            }
            s.cl4->Close();
        }
    }
    const uint64_t target_sz = std::min<uint64_t>(max_arena, align256(std::max<uint64_t>(want_scratch, 4ull << 20)));
    if (!async_scratch_buf || async_scratch_bytes < target_sz) {
        if (async_scratch_buf && async_fence_val > 0) wait_async_fence(async_fence_val);
        D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd = {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = target_sz;
        rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ComPtr<ID3D12Resource> nb;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&nb)))) {
            if (!async_scratch_buf || async_scratch_bytes < min_single_scratch) {
                async_init_failed = true;
                return false;
            }
            return true;
        }
        nb->SetName(L"ER async BLAS scratch");
        async_scratch_buf = std::move(nb);
        async_scratch_bytes = target_sz;
    }
    return async_scratch_bytes >= min_single_scratch;
}
}
struct arena {
    ComPtr<ID3D12Resource> resource;
    ID3D12Device *device=nullptr;
    uint64_t size=0;
    std::vector<receipt> receipts;
    bool poisoned=false;
};
namespace {
uint64_t pool_bytes=0;
// No command list holds the arena and every recorded submission has completed.
bool idle(const std::shared_ptr<arena>&a){
    if(a.use_count()!=1 || a->poisoned)return false;
    for(auto&r:a->receipts)if(r.fence->GetCompletedValue()<r.value)return false;
    return true;
}
// Smallest idle arena of at least `bytes`, else a new one. Idle arenas are
// evicted when a new arena would exceed the pool cap.
std::shared_ptr<arena> acquire(ID3D12Device *device,uint64_t bytes) {
    std::lock_guard lock(pool_mutex);
    std::shared_ptr<arena> best;
    for(auto&a:pool) if(a->device==device && a->size>=bytes && (!best || a->size<best->size) && idle(a))best=a;
    if(best){best->receipts.clear();return best;}
    const auto size=scratch_policy::arena_class(bytes);
    if(!size)return {};
    for(auto it=pool.begin();it!=pool.end() && pool_bytes+size>scratch_policy::max_pool;){
        if(idle(*it)){pool_bytes-=(*it)->size;it=pool.erase(it);}
        else ++it;
    }
    if(pool_bytes+size>scratch_policy::max_pool)return {};
    auto a=std::make_shared<arena>();a->device=device;a->size=size;
    D3D12_HEAP_PROPERTIES heap={};heap.Type=D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d={};d.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;d.Width=size;
    d.Height=1;d.DepthOrArraySize=1;d.MipLevels=1;d.SampleDesc.Count=1;
    d.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;d.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if(FAILED(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&d,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,nullptr,IID_PPV_ARGS(&a->resource))))return {};
    a->resource->SetName(L"ER batching scratch (fence-retired)");pool.push_back(a);pool_bytes+=size;return a;
}
}
void committed_resource(ID3D12Resource*r,D3D12_HEAP_FLAGS flags) {
    if(!r || r->GetDesc().Dimension!=D3D12_RESOURCE_DIMENSION_BUFFER)return;
    const UINT safe=(flags&(D3D12_HEAP_FLAG_SHARED|D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER))==0?1:0;
    r->SetPrivateData(committed_id,sizeof(safe),&safe);
}
void placed_resource(ID3D12Resource*r,ID3D12Heap*heap,uint64_t offset){
    if(!r||!heap)return;
    const auto hd=heap->GetDesc();const auto desc=r->GetDesc();
    ComPtr<ID3D12Device> device;if(FAILED(r->GetDevice(IID_PPV_ARGS(&device))))return;
    const auto info=device->GetResourceAllocationInfo(0,1,&desc);
    if(!info.SizeInBytes || info.SizeInBytes==UINT64_MAX || offset>hd.SizeInBytes || info.SizeInBytes>hd.SizeInBytes-offset)return;
    allocation item{heap,offset,offset+info.SizeInBytes,0,(hd.Flags&(D3D12_HEAP_FLAG_SHARED|D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER))==0};
    std::lock_guard lock(allocation_mutex);
    for(auto&entry:allocations){auto&other=entry.second;if(other.heap==heap && item.begin<other.end && other.begin<item.end){++other.aliases;++item.aliases;}}
    allocations[r]=item;++allocation_generation;
}
void adjust_prebuild_info(D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS &inputs) {
    if (compact_static.load(std::memory_order_relaxed) != 0 && is_compactable_static_blas(inputs)) {
        inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION;
    }
}
void forget_resource(ID3D12Resource*r){
    {
        std::lock_guard lock(compact_mutex);
        compact_pending.erase(std::remove_if(compact_pending.begin(), compact_pending.end(),
            [r](const compact_entry &e) { return e.res == r; }), compact_pending.end());
        compact_pending_count.store(static_cast<uint32_t>(compact_pending.size()), std::memory_order_relaxed);
    }
    std::lock_guard lock(allocation_mutex);auto it=allocations.find(r);if(it==allocations.end())return;
    const auto item=it->second;
    for(auto&entry:allocations){auto&other=entry.second;if(entry.first!=r && other.heap==item.heap && item.begin<other.end && other.begin<item.end && other.aliases)--other.aliases;}
    allocations.erase(it);++allocation_generation;
}
struct single_geom_key {
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS flags;
    D3D12_RAYTRACING_GEOMETRY_DESC geom;
    bool operator==(const single_geom_key &o) const {
        return flags == o.flags && std::memcmp(&geom, &o.geom, sizeof(geom)) == 0;
    }
};
struct single_geom_hash {
    size_t operator()(const single_geom_key &k) const noexcept {
        uint64_t h = 14695981039346656037ull ^ static_cast<uint64_t>(k.flags);
        const auto *bytes = reinterpret_cast<const unsigned char*>(&k.geom);
        for (size_t i = 0; i < sizeof(k.geom); ++i) { h ^= bytes[i]; h *= 1099511628211ull; }
        return static_cast<size_t>(h);
    }
};
struct state::impl {
    reshade::d3d12::device_impl *device=nullptr;
    ID3D12GraphicsCommandList *native=nullptr;
    ComPtr<ID3D12Device5> dxr;
    ComPtr<ID3D12GraphicsCommandList7> cl7;
    bool cl7_checked=false,enhanced_barriers_ok=false;
    uint64_t id=++list_ids;
    bool safe_shader=false,eligible=false,disabled=false,has_work=false,last_was_safe_dispatch=false;
    bool rt_consumer=false,anim_dispatch=false,last_was_blas=false;
    std::atomic<uint32_t> queued_submits{0};
    unsigned pending_mode=0;
    uint64_t offset=0;
    uint64_t allocation_epoch=0;
    std::vector<D3D12_RESOURCE_BARRIER> pending_barriers;
    std::vector<D3D12_RESOURCE_BARRIER> held_post_anim;
    uint32_t pending_barrier_calls=0;
    void emit_held_post_anim(){
        if(held_post_anim.empty())return;
        native->ResourceBarrier(static_cast<UINT>(held_post_anim.size()),held_post_anim.data());
        held_post_anim.clear();has_work=true;
    }
    void flush_barriers_only(){
        if(pending_barriers.empty())return;
        if(pending_barrier_calls>1)merged_barrier_calls+=(pending_barrier_calls-1);
        native->ResourceBarrier(static_cast<UINT>(pending_barriers.size()),pending_barriers.data());
        pending_barriers.clear();pending_barrier_calls=0;has_work=true;
    }
    void flush_barriers_keep_rt_enter(ID3D12Resource *excl1, ID3D12Resource *excl2, bool keep_all_rt_dw) {
        if(pending_barriers.empty()) return;
        D3D12_RESOURCE_BARRIER emit_stack[32];
        D3D12_RESOURCE_BARRIER kept_stack[32];
        uint32_t n_emit = 0, n_kept = 0;
        auto should_keep = [&](const D3D12_RESOURCE_BARRIER &bar) {
            if(bar.Transition.pResource == excl1 || bar.Transition.pResource == excl2) return false;
            const auto sb = bar.Transition.StateBefore;
            const auto sa = bar.Transition.StateAfter;
            const bool sa_rt_dw = (sa == D3D12_RESOURCE_STATE_RENDER_TARGET || sa == D3D12_RESOURCE_STATE_DEPTH_WRITE);
            const bool sb_rt_dw = (sb == D3D12_RESOURCE_STATE_RENDER_TARGET || sb == D3D12_RESOURCE_STATE_DEPTH_WRITE);
            if(keep_all_rt_dw) return sa_rt_dw || sb_rt_dw;
            return sa_rt_dw && !sb_rt_dw;
        };
        if(pending_barriers.size() <= 32) {
            for(const auto &bar : pending_barriers) {
                if(should_keep(bar)) kept_stack[n_kept++] = bar;
                else emit_stack[n_emit++] = bar;
            }
            if(n_emit) {
                if(pending_barrier_calls > 1) merged_barrier_calls += (pending_barrier_calls - 1);
                native->ResourceBarrier(n_emit, emit_stack);
            }
            pending_barriers.assign(kept_stack, kept_stack + n_kept);
            pending_barrier_calls = n_kept ? 1 : 0;
        } else {
            std::vector<D3D12_RESOURCE_BARRIER> to_emit, kept;
            for(const auto &bar : pending_barriers) {
                if(should_keep(bar)) kept.push_back(bar);
                else to_emit.push_back(bar);
            }
            if(!to_emit.empty()) {
                if(pending_barrier_calls > 1) merged_barrier_calls += (pending_barrier_calls - 1);
                native->ResourceBarrier(static_cast<UINT>(to_emit.size()), to_emit.data());
            }
            pending_barriers = std::move(kept);
            pending_barrier_calls = pending_barriers.empty() ? 0 : 1;
        }
        has_work = true;
    }
    void mark_work(){flush_barriers_only();has_work=true;}
    bool is_held_post_anim(ID3D12Resource *r)const{
        for(const auto&h:held_post_anim)if(h.Transition.pResource==r)return true;
        return false;
    }
    struct build_record {
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC desc={};
        D3D12_RAYTRACING_GEOMETRY_DESC geom_inline[2]={};
        std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geom_heap;
        uint32_t geom_count=0;
        region reads_inline[4]={};
        std::vector<region> reads_heap;
        uint32_t read_count=0;
        region write;
        ID3D12Resource *game_scratch=nullptr;
        uint64_t scratch_offset=0;
        uint64_t scratch_bytes=0;
        void add_geom(const D3D12_RAYTRACING_GEOMETRY_DESC &g) {
            if(geom_count < 2 && geom_heap.empty()) { geom_inline[geom_count++] = g; }
            else {
                if(geom_heap.empty()) { geom_heap.assign(geom_inline, geom_inline + geom_count); }
                geom_heap.push_back(g); ++geom_count;
            }
        }
        void add_read(const region &r) {
            if(read_count < 4 && reads_heap.empty()) { reads_inline[read_count++] = r; }
            else {
                if(reads_heap.empty()) { reads_heap.assign(reads_inline, reads_inline + read_count); }
                reads_heap.push_back(r); ++read_count;
            }
        }
        const D3D12_RAYTRACING_GEOMETRY_DESC *geom_data() const { return geom_heap.empty() ? geom_inline : geom_heap.data(); }
        const region *reads_data() const { return reads_heap.empty() ? reads_inline : reads_heap.data(); }
    };
    std::vector<build_record> pending;
    std::vector<build_record> async_pending;
    std::shared_ptr<arena> scratch;
    std::vector<std::shared_ptr<arena>> retired; // outgrown arenas still referenced by this recording
    bool scratch_recorded=false; // a flushed batch in this recording used `scratch`
    uint64_t simulated=0;        // audit mode: arena size batch mode would hold
    std::unordered_map<single_geom_key,D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO,single_geom_hash> sizes1;
    std::unordered_map<std::string,D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO> sizes;
    bool resolve(uint64_t address,uint64_t bytes,region& out) {
        if(!address||!bytes||address>UINT64_MAX-bytes)return false;
        reshade::api::resource resource;uint64_t offset_in_resource=0;
        if(!device->resolve_gpu_address(address,&resource,&offset_in_resource))return false;
        auto*r=reinterpret_cast<ID3D12Resource*>(resource.handle);
        const auto desc=r->GetDesc();
        if(!independent_allocation(r) ||
           desc.Dimension!=D3D12_RESOURCE_DIMENSION_BUFFER ||
           (desc.Flags&D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS)!=0 ||
           offset_in_resource>desc.Width || bytes>desc.Width-offset_in_resource)return false;
        out={r,address,address+bytes};return true;
    }
    bool changed_aliases(){
        const auto epoch=allocation_generation.load(std::memory_order_relaxed);if(epoch==allocation_epoch)return false;
        allocation_epoch=epoch;
        for(const auto&r:pending){
            if(!independent_allocation(r.write.resource))return true;
            const auto *rd = r.reads_data();
            for(uint32_t i=0;i<r.read_count;++i)if(!independent_allocation(rd[i].resource))return true;
        }
        return false;
    }
};
state::state():p(std::make_unique<impl>()){}
state::~state()=default;
void state::init(reshade::d3d12::device_impl*d,ID3D12GraphicsCommandList*n){p->device=d;p->native=n;p->cl7.Reset();p->cl7_checked=false;p->enhanced_barriers_ok=false;}
void state::tag(unsigned flags){if(flags&0x100)p->eligible=(flags&1)!=0;else p->safe_shader=(flags&1)!=0;}
void state::reset(){
    if(p->queued_submits.load(std::memory_order_acquire)>0)flush_all_queues();
    p->pending.clear();p->async_pending.clear();p->pending_barriers.clear();p->held_post_anim.clear();p->pending_barrier_calls=0;
    p->scratch.reset();p->retired.clear();p->scratch_recorded=false;p->simulated=0;p->offset=0;
    p->pending_mode=0;p->safe_shader=false;p->eligible=false;p->disabled=false;p->has_work=false;p->last_was_safe_dispatch=false;
    p->rt_consumer=false;p->anim_dispatch=false;p->last_was_blas=false;
}
bool state::empty()const{
    return !p->has_work && p->pending.empty() && p->async_pending.empty() && p->pending_barriers.empty() && p->held_post_anim.empty();
}
bool state::has_rt_consumer()const{return p->rt_consumer;}
bool state::has_async_builds()const{return !p->async_pending.empty();}
bool state::has_anim_dispatch()const{return p->anim_dispatch;}
void state::track_queued(int delta){
    if(delta>0)p->queued_submits.fetch_add(static_cast<uint32_t>(delta),std::memory_order_release);
    else if(delta<0)p->queued_submits.fetch_sub(static_cast<uint32_t>(-delta),std::memory_order_release);
}
std::vector<std::shared_ptr<arena>> state::scratch()const{
    auto all=p->retired;if(p->scratch)all.push_back(p->scratch);return all;
}
void state::on_dispatch_rays(){
    if(!p->pending.empty() || !p->held_post_anim.empty()) flush_internal("DispatchRays", false);
    if(barrier_opt.load(std::memory_order_relaxed) >= 2) p->flush_barriers_keep_rt_enter(nullptr, nullptr, false);
    else p->flush_barriers_only();
    p->last_was_safe_dispatch = false;
    p->last_was_blas = false;
    p->rt_consumer = true;
    p->has_work = true;
}
void state::flush(const char *reason) {
    const bool is_close = reason && std::strcmp(reason,"Close")==0;
    if(reason && (std::strcmp(reason,"CopyRaytracingAccelerationStructure")==0 ||
                  std::strcmp(reason,"EmitRaytracingAccelerationStructurePostbuildInfo")==0 ||
                  std::strcmp(reason,"ExecuteIndirect")==0)) {
        p->rt_consumer = true;
    }
    flush_internal(reason, !is_close);
}
void state::flush_internal(const char *reason, bool external_work) {
    const bool is_close = reason && std::strcmp(reason,"Close")==0;
    p->last_was_safe_dispatch = false;
    if(!p->held_post_anim.empty()) {
        p->flush_barriers_only();
        p->emit_held_post_anim();
    }
    if(!p->pending.empty()) {
        p->flush_barriers_only();
        const uint64_t n=p->pending.size();++batches;
        if(n>1){++multi_batches;batched_builds+=n;}
        uint64_t old=max_batch.load();while(old<n&&!max_batch.compare_exchange_weak(old,n)){}
        if(std::strcmp(reason,"transition")==0)++flush_transition;
        else if(std::strcmp(reason,"alias")==0)++flush_alias;
        else if(std::strcmp(reason,"dispatch")==0)++flush_dispatch;
        else if(std::strcmp(reason,"conflict")==0)++flush_conflict;
        else ++flush_work;
        trace(p->id,reason,n,p->offset,p->pending_mode);
        if(p->pending_mode==2) {
            if(is_close && async_blas.load(std::memory_order_relaxed)!=0 && !async_init_failed) {
                for(auto &r : p->pending) p->async_pending.push_back(std::move(r));
                if(!p->scratch_recorded) p->scratch.reset();
                p->has_work = true;
            } else {
                // Input animation writes are complete before builds; all builds have
                // disjoint scratch and destinations.
                D3D12_RESOURCE_BARRIER b={};b.Type=D3D12_RESOURCE_BARRIER_TYPE_UAV;
                p->native->ResourceBarrier(1,&b);
                for(auto&r:p->pending) {
                    auto desc=r.desc;desc.Inputs.DescsLayout=D3D12_ELEMENTS_LAYOUT_ARRAY;
                    desc.Inputs.pGeometryDescs=r.geom_data();
                    desc.ScratchAccelerationStructureData=p->scratch->resource->GetGPUVirtualAddress()+r.scratch_offset;
                    static_cast<ID3D12GraphicsCommandList4*>(p->native)->BuildRaytracingAccelerationStructure(&desc,0,nullptr);
                }
                // Required before TLAS/rays, dependent work, and reuse of this arena.
                p->native->ResourceBarrier(1,&b);
                p->scratch_recorded=true;
                p->has_work=true;
            }
        }
        p->pending.clear();p->offset=0;p->pending_mode=0;
    }
    if(is_close) {
        p->flush_barriers_only();
    } else if(external_work) {
        p->last_was_blas = false;
        p->mark_work();
    }
}
void state::flush_copy_buffer(ID3D12Resource *dst, ID3D12Resource *src) {
    if(!p->pending.empty() || !p->held_post_anim.empty()) flush_internal("CopyBufferRegion", false);
    p->last_was_safe_dispatch = false;
    p->last_was_blas = false;
    p->flush_barriers_keep_rt_enter(dst, src, true);
    p->has_work = true;
}
void state::flush_copy_texture(ID3D12Resource *dst, ID3D12Resource *src) {
    if(!p->pending.empty() || !p->held_post_anim.empty()) flush_internal("CopyTextureRegion", false);
    p->last_was_safe_dispatch = false;
    p->last_was_blas = false;
    if(barrier_opt.load(std::memory_order_relaxed) >= 2) p->flush_barriers_keep_rt_enter(dst, src, false);
    else p->flush_barriers_only();
    p->has_work = true;
}
void state::disable(const char*reason){p->flush_barriers_only();flush_internal(reason, true);p->disabled=true;p->has_work=true;}
void state::dispatch(){
    trace(p->id,"dispatch",p->safe_shader);
    p->last_was_blas = false;
    if(p->changed_aliases())flush_internal("alias", false);
    if(!p->safe_shader || (mode.load(std::memory_order_relaxed)!=p->pending_mode && !p->pending.empty()))flush_internal("dispatch", false);
    if(p->safe_shader) p->anim_dispatch = true;
    else p->rt_consumer = true; // Unverified compute may read an acceleration structure (RayQuery).
    p->last_was_safe_dispatch = p->safe_shader;
    if(barrier_opt.load(std::memory_order_relaxed) >= 2) p->flush_barriers_keep_rt_enter(nullptr, nullptr, false);
    else p->flush_barriers_only();
    p->has_work = true;
    // Verified pre-RayQuery vegetation animation cannot read an acceleration
    // structure. Writing a queued input buffer would require a state change,
    // which the native pre-barrier path observes and flushes beforehand.
}
bool state::barrier(UINT count,const D3D12_RESOURCE_BARRIER*b) {
    if(p->changed_aliases())flush_internal("alias", false);
    if(!p->pending.empty() && mode.load(std::memory_order_relaxed)!=p->pending_mode)flush_internal("mode", false);
    // Lightweight UAV barrier telemetry (replaces ReShade addon_event::barrier conversion loop).
    for(UINT i = 0; i < count; ++i) {
        if(b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
            uav_barriers_seen.fetch_add(1, std::memory_order_relaxed);
            if(p->last_was_blas) uav_after_blas_seen.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const unsigned ao_mode = anim_overlap.load(std::memory_order_relaxed);
    const bool ao = (ao_mode != 0) && (mode.load(std::memory_order_relaxed) == 2) && !p->disabled;
    const bool in_anim_run = ao && (!p->pending.empty() || !p->held_post_anim.empty());
    // Fast-path animation overlap handling inside a verified batched animation run:
    // 1) Drop UAV barriers that only order deferred BLAS dest or game's scratch.
    // 2) Hold post-animation UAV -> read transitions until flush().
    // 3) In mode 2, issue Enhanced Barriers (SyncBefore=NONE, AccessBefore=NO_ACCESS)
    //    for per-object read -> UAV transitions on objects #2..#N within the same run
    //    (object #1 already drained all non-compute readers).
    if(ao && count > 0) {
        auto is_read_state = [](D3D12_RESOURCE_STATES s) {
            constexpr D3D12_RESOURCE_STATES read_mask =
                D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER |
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_COPY_SOURCE;
            return s != 0 && (s & ~read_mask) == 0;
        };
        auto touches_pending = [&](ID3D12Resource *r) {
            for(const auto &rec : p->pending) {
                if(rec.write.resource == r) return true;
                const auto *rd = rec.reads_data();
                for(uint32_t k = 0; k < rec.read_count; ++k) if(rd[k].resource == r) return true;
            }
            return p->is_held_post_anim(r);
        };
        bool all_uav_deferred = in_anim_run;
        bool all_post_anim = p->last_was_safe_dispatch;
        bool all_pre_anim = in_anim_run && (ao_mode == 2);
        for(UINT i = 0; i < count; ++i) {
            const auto &bar = b[i];
            if(all_uav_deferred) {
                bool match = false;
                if(bar.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV && bar.UAV.pResource != nullptr) {
                    for(const auto &rec : p->pending) {
                        if(rec.write.resource == bar.UAV.pResource || rec.game_scratch == bar.UAV.pResource) { match = true; break; }
                    }
                }
                if(!match) all_uav_deferred = false;
            }
            if(all_post_anim) {
                const bool ok = bar.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION &&
                    bar.Flags == D3D12_RESOURCE_BARRIER_FLAG_NONE &&
                    bar.Transition.StateBefore == D3D12_RESOURCE_STATE_UNORDERED_ACCESS &&
                    is_read_state(bar.Transition.StateAfter) &&
                    bar.Transition.pResource &&
                    bar.Transition.pResource->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                    !touches_pending(bar.Transition.pResource);
                if(!ok) all_post_anim = false;
            }
            if(all_pre_anim) {
                const bool ok = bar.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION &&
                    bar.Flags == D3D12_RESOURCE_BARRIER_FLAG_NONE &&
                    is_read_state(bar.Transition.StateBefore) &&
                    bar.Transition.StateAfter == D3D12_RESOURCE_STATE_UNORDERED_ACCESS &&
                    bar.Transition.pResource &&
                    bar.Transition.pResource->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                    !touches_pending(bar.Transition.pResource);
                if(!ok) all_pre_anim = false;
            }
        }
        if(all_uav_deferred) {
            anim_elided_uav += count;
            return true;
        }
        if(all_post_anim) {
            for(UINT i = 0; i < count; ++i) p->held_post_anim.push_back(b[i]);
            anim_held_post += count;
            p->last_was_safe_dispatch = false;
            return true;
        }
        if(all_pre_anim) {
            if(!p->cl7_checked) {
                p->cl7_checked = true;
                p->enhanced_barriers_ok = false;
                if(p->device) {
                    auto *dev = reinterpret_cast<ID3D12Device*>(p->device->get_native());
                    D3D12_FEATURE_DATA_D3D12_OPTIONS12 opt12 = {};
                    if(dev && SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &opt12, sizeof(opt12))) &&
                       opt12.EnhancedBarriersSupported &&
                       SUCCEEDED(p->native->QueryInterface(IID_PPV_ARGS(&p->cl7)))) {
                        p->enhanced_barriers_ok = true;
                    }
                }
            }
            if(p->enhanced_barriers_ok && p->cl7 && count <= 16) {
                D3D12_BUFFER_BARRIER bbs[16];
                for(UINT i = 0; i < count; ++i) {
                    bbs[i].SyncBefore = D3D12_BARRIER_SYNC_NONE;
                    bbs[i].SyncAfter = D3D12_BARRIER_SYNC_COMPUTE_SHADING;
                    bbs[i].AccessBefore = D3D12_BARRIER_ACCESS_NO_ACCESS;
                    bbs[i].AccessAfter = D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
                    bbs[i].pResource = b[i].Transition.pResource;
                    bbs[i].Offset = 0;
                    bbs[i].Size = UINT64_MAX;
                }
                D3D12_BARRIER_GROUP grp = {};
                grp.Type = D3D12_BARRIER_TYPE_BUFFER;
                grp.NumBarriers = count;
                grp.pBufferBarriers = bbs;
                p->cl7->Barrier(1, &grp);
                anim_elided_pre += count;
                return true;
            }
            // Enhanced barriers unavailable or count > 16: preserve original barrier.
        }
    }
    bool has_non_plain_trans = false;
    for(UINT i=0;i<count;++i){
        const auto&bar=b[i];
        if(bar.Type==D3D12_RESOURCE_BARRIER_TYPE_ALIASING){has_non_plain_trans=true;trace(p->id,"alias");flush_internal("alias", false);}
        else if(bar.Type==D3D12_RESOURCE_BARRIER_TYPE_TRANSITION){
            if(bar.Flags!=D3D12_RESOURCE_BARRIER_FLAG_NONE) has_non_plain_trans=true;
            trace(p->id,"transition",reinterpret_cast<uint64_t>(bar.Transition.pResource),bar.Transition.StateBefore,bar.Transition.StateAfter);
            bool hit = p->is_held_post_anim(bar.Transition.pResource);
            for(auto&r:p->pending){
                hit|=r.write.resource==bar.Transition.pResource;
                const auto *rd = r.reads_data();
                for(uint32_t k=0;k<r.read_count;++k) hit|=rd[k].resource==bar.Transition.pResource;
                if(hit)break;
            }
            if(hit)flush_internal("transition", false);
        } else {
            has_non_plain_trans=true;trace(p->id,"uav",reinterpret_cast<uint64_t>(bar.UAV.pResource));
            if(bar.UAV.pResource && p->is_held_post_anim(bar.UAV.pResource)) flush_internal("transition", false);
        }
    }
    if(barrier_opt.load(std::memory_order_relaxed)==0 || p->disabled) {
        p->flush_barriers_only();
        p->has_work = true;
        return false;
    }
    if(has_non_plain_trans) {
        // Combine any buffered barriers with this call into a single ResourceBarrier call.
        // In BarrierOpt=2, keep pure SRV -> RTV/DEPTH_WRITE barriers deferred across pure UAV barriers on other resources!
        const unsigned bopt = barrier_opt.load(std::memory_order_relaxed);
        if(bopt >= 2 && !p->pending_barriers.empty()) {
            bool all_uav = true;
            for(UINT i = 0; i < count; ++i) {
                if(b[i].Type != D3D12_RESOURCE_BARRIER_TYPE_UAV) { all_uav = false; break; }
            }
            if(all_uav) {
                auto uav_touches = [&](ID3D12Resource *r) {
                    for(UINT i = 0; i < count; ++i) if(b[i].UAV.pResource == r) return true;
                    return false;
                };
                D3D12_RESOURCE_BARRIER emit_stack[64];
                D3D12_RESOURCE_BARRIER kept_stack[32];
                uint32_t n_emit = 0, n_kept = 0;
                if(p->pending_barriers.size() + count <= 64 && p->pending_barriers.size() <= 32) {
                    for(const auto &bar : p->pending_barriers) {
                        const auto sb = bar.Transition.StateBefore, sa = bar.Transition.StateAfter;
                        const bool sa_rt_dw = (sa == D3D12_RESOURCE_STATE_RENDER_TARGET || sa == D3D12_RESOURCE_STATE_DEPTH_WRITE);
                        const bool sb_rt_dw = (sb == D3D12_RESOURCE_STATE_RENDER_TARGET || sb == D3D12_RESOURCE_STATE_DEPTH_WRITE);
                        if(sa_rt_dw && !sb_rt_dw && !uav_touches(bar.Transition.pResource)) kept_stack[n_kept++] = bar;
                        else emit_stack[n_emit++] = bar;
                    }
                    if(n_emit > 0) merged_barrier_calls += p->pending_barrier_calls;
                    for(UINT i = 0; i < count; ++i) emit_stack[n_emit++] = b[i];
                    p->pending_barriers.assign(kept_stack, kept_stack + n_kept);
                    p->pending_barrier_calls = n_kept ? 1 : 0;
                    p->native->ResourceBarrier(n_emit, emit_stack);
                    p->has_work = true;
                    return true;
                }
            }
        }
        if(!p->pending_barriers.empty()) {
            const size_t total = p->pending_barriers.size() + count;
            merged_barrier_calls += p->pending_barrier_calls;
            if(total <= 64) {
                D3D12_RESOURCE_BARRIER combined[64];
                std::memcpy(combined, p->pending_barriers.data(), p->pending_barriers.size() * sizeof(D3D12_RESOURCE_BARRIER));
                std::memcpy(combined + p->pending_barriers.size(), b, count * sizeof(D3D12_RESOURCE_BARRIER));
                p->pending_barriers.clear(); p->pending_barrier_calls = 0;
                p->native->ResourceBarrier(static_cast<UINT>(total), combined);
            } else {
                std::vector<D3D12_RESOURCE_BARRIER> combined;
                combined.reserve(total);
                combined.insert(combined.end(), p->pending_barriers.begin(), p->pending_barriers.end());
                combined.insert(combined.end(), b, b + count);
                p->pending_barriers.clear(); p->pending_barrier_calls = 0;
                p->native->ResourceBarrier(static_cast<UINT>(total), combined.data());
            }
            p->has_work = true;
            return true;
        }
        p->has_work = true;
        return false;
    }
    ++p->pending_barrier_calls;
    for(UINT i=0;i<count;++i){
        const auto& nb = b[i];
        if(nb.Transition.StateBefore == nb.Transition.StateAfter) { ++elided_barriers; continue; }
        bool conflict_sub = false;
        size_t match_idx = SIZE_MAX;
        for(size_t j=0;j<p->pending_barriers.size();++j){
            const auto& ob = p->pending_barriers[j];
            if(ob.Transition.pResource == nb.Transition.pResource){
                if(ob.Transition.Subresource == nb.Transition.Subresource){
                    match_idx = j; break;
                } else if(ob.Transition.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ||
                          nb.Transition.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES){
                    conflict_sub = true; break;
                }
            }
        }
        if(conflict_sub){
            p->flush_barriers_only();
            p->pending_barriers.push_back(nb);
            p->pending_barrier_calls = 1;
        } else if(match_idx != SIZE_MAX){
            auto& ob = p->pending_barriers[match_idx];
            const bool round_trip = ob.Transition.StateAfter == nb.Transition.StateBefore &&
                                    ob.Transition.StateBefore == nb.Transition.StateAfter;
            if(round_trip && (ob.Transition.StateBefore & D3D12_RESOURCE_STATE_UNORDERED_ACCESS)){
                // UAV -> B -> UAV also makes the next dispatch wait for the writes of the last one. Keep both.
                p->flush_barriers_only();
                p->pending_barriers.push_back(nb);
                p->pending_barrier_calls = 1;
                ++kept_uav_pairs;
            } else if(ob.Transition.StateAfter == nb.Transition.StateBefore){
                if(round_trip){
                    // Exact A -> B -> A with zero work in between: cancel both!
                    p->pending_barriers.erase(p->pending_barriers.begin() + match_idx);
                    elided_barriers += 2;
                } else {
                    // Collapse A -> B -> C into A -> C!
                    ob.Transition.StateAfter = nb.Transition.StateAfter;
                    elided_barriers += 1;
                }
            } else {
                p->flush_barriers_only();
                p->pending_barriers.push_back(nb);
                p->pending_barrier_calls = 1;
            }
        } else {
            p->pending_barriers.push_back(nb);
        }
    }
    if(p->pending_barriers.empty()) p->pending_barrier_calls = 0;
    return true;
}
bool state::build(const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC*d,UINT post_count) {
    if(barrier_opt.load(std::memory_order_relaxed) >= 2) p->flush_barriers_keep_rt_enter(nullptr, nullptr, false);
    else p->flush_barriers_only();
    p->has_work = true;
    p->last_was_blas = (d && d->Inputs.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL);
    if(p->last_was_blas && d->DestAccelerationStructureData) {
        invalidate_compact_va(d->DestAccelerationStructureData);
    }
    if(p->changed_aliases())flush_internal("alias", false);
    const unsigned current=mode.load(std::memory_order_relaxed);const bool eligible=p->eligible;p->eligible=false;
    if(current!=p->pending_mode)flush_internal("mode", false);
    if(!current){ p->rt_consumer = true; return false; }
    if(!d || !eligible || p->disabled || p->native->GetType()!=D3D12_COMMAND_LIST_TYPE_DIRECT ||
       d->Inputs.Type!=D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL ||
       !(d->Inputs.Flags&D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE) ||
       !d->SourceAccelerationStructureData || d->SourceAccelerationStructureData!=d->DestAccelerationStructureData) {
        ++reject_mode;flush_internal("noncandidate", false);
        p->rt_consumer = true;
        // In-place static BLAS compaction hook (outside refit batching):
        if(d && !p->disabled && p->native->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT) {
            auto *dev = reinterpret_cast<ID3D12Device*>(p->device->get_native());
            if(d->Inputs.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL) {
                if(compact_static.load(std::memory_order_relaxed) != 0 && compact_pending_count.load(std::memory_order_relaxed) > 0) {
                // Safe sync point right before TLAS build: process up to 4 ready static BLAS compactions!
                std::lock_guard lk(compact_mutex);
                const uint64_t now = live_frame.load(std::memory_order_relaxed);
                if(!compact_pending.empty() && compact_size_uav && compact_size_rb && compact_device == dev) {
                    // Step 1: Copy completed postbuild sizes from UAV -> Readback (once build_frame + 4 <= now)
                    bool need_copy = false;
                    for(auto &e : compact_pending) {
                        if(!e.copy_size_issued && now >= e.build_frame + 4) { need_copy = true; break; }
                    }
                    if(need_copy) {
                        D3D12_RESOURCE_BARRIER b1 = {};
                        b1.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        b1.Transition.pResource = compact_size_uav.Get();
                        b1.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                        b1.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                        b1.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                        p->native->ResourceBarrier(1, &b1);
                        for(auto &e : compact_pending) {
                            if(!e.copy_size_issued && now >= e.build_frame + 4) {
                                const uint64_t off = uint64_t(e.slot) * sizeof(uint64_t);
                                p->native->CopyBufferRegion(compact_size_rb.Get(), off, compact_size_uav.Get(), off, sizeof(uint64_t));
                                e.copy_size_issued = true;
                                e.copy_size_frame = now;
                            }
                        }
                        std::swap(b1.Transition.StateBefore, b1.Transition.StateAfter);
                        p->native->ResourceBarrier(1, &b1);
                    }
                    // Step 2: Compact up to 4 BLASes whose readback size is ready (copy_size_frame + 4 <= now)
                    void *mapped = nullptr;
                    D3D12_RANGE rr = {0, uint64_t(kCompactSlots) * sizeof(uint64_t)};
                    uint32_t did = 0;
                    if(SUCCEEDED(compact_size_rb->Map(0, &rr, &mapped)) && mapped) {
                        const auto *sizes_arr = static_cast<const uint64_t*>(mapped);
                        auto *cl4 = static_cast<ID3D12GraphicsCommandList4*>(p->native);
                        D3D12_RESOURCE_BARRIER uav = {}; uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                        for(auto it = compact_pending.begin(); it != compact_pending.end() && did < 4; ) {
                            if(it->copy_size_issued && now >= it->copy_size_frame + 4) {
                                const uint64_t csz = sizes_arr[it->slot];
                                if(csz > 0 && csz < it->orig_bytes && ensure_compact_temp(dev, csz)) {
                                    const uint64_t tmp_va = compact_temp_as->GetGPUVirtualAddress();
                                    cl4->ResourceBarrier(1, &uav);
                                    cl4->CopyRaytracingAccelerationStructure(tmp_va, it->dest_va, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT);
                                    cl4->ResourceBarrier(1, &uav);
                                    cl4->CopyRaytracingAccelerationStructure(it->dest_va, tmp_va, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_CLONE);
                                    cl4->ResourceBarrier(1, &uav);
                                    ++compact_done;
                                    compact_orig_kib += it->orig_bytes / 1024;
                                    compact_new_kib += csz / 1024;
                                    ++did;
                                }
                                it = compact_pending.erase(it);
                            } else {
                                ++it;
                            }
                        }
                        compact_pending_count.store(static_cast<uint32_t>(compact_pending.size()), std::memory_order_relaxed);
                        D3D12_RANGE wr = {0, 0};
                        compact_size_rb->Unmap(0, &wr);
                    }
                }
                } // end compact_static
            } else if(compact_static.load(std::memory_order_relaxed) != 0 && post_count == 0 && is_compactable_static_blas(d->Inputs) && d->DestAccelerationStructureData && d->ScratchAccelerationStructureData) {
                reshade::api::resource dr{}, sr{}; uint64_t doff = 0, soff = 0;
                if(p->device->resolve_gpu_address(d->DestAccelerationStructureData, &dr, &doff) &&
                   p->device->resolve_gpu_address(d->ScratchAccelerationStructureData, &sr, &soff)) {
                    if(!p->dxr) dev->QueryInterface(IID_PPV_ARGS(&p->dxr));
                    std::lock_guard lk(compact_mutex);
                    if(p->dxr && ensure_compact_buffers(dev) && compact_pending.size() < kCompactSlots - 16) {
                        auto mod = *d;
                        mod.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION;
                        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
                        p->dxr->GetRaytracingAccelerationStructurePrebuildInfo(&mod.Inputs, &info);
                        auto *res = reinterpret_cast<ID3D12Resource*>(dr.handle);
                        auto *sres = reinterpret_cast<ID3D12Resource*>(sr.handle);
                        if(info.ResultDataMaxSizeInBytes > 0 &&
                           doff + info.ResultDataMaxSizeInBytes <= res->GetDesc().Width &&
                           soff + info.ScratchDataSizeInBytes <= sres->GetDesc().Width) {
                            const uint32_t slot = compact_next_slot++ % kCompactSlots;
                            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC pb = {};
                            pb.DestBuffer = compact_size_uav->GetGPUVirtualAddress() + uint64_t(slot) * sizeof(uint64_t);
                            pb.InfoType = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE;
                            static_cast<ID3D12GraphicsCommandList4*>(p->native)->BuildRaytracingAccelerationStructure(&mod, 1, &pb);
                            compact_pending.push_back({res, d->DestAccelerationStructureData, info.ResultDataMaxSizeInBytes, slot, live_frame.load(std::memory_order_relaxed), false, 0});
                            compact_pending_count.store(static_cast<uint32_t>(compact_pending.size()), std::memory_order_relaxed);
                            ++compact_queued;
                            return true;
                        }
                    }
                }
            }
        }
        return false;
    }
    ++candidates;
    if(post_count){++reject_post;flush_internal("postbuild", false);return false;}
    if(!d->Inputs.NumDescs || d->Inputs.NumDescs>256){++reject_input;flush_internal("inputs", false);return false;}
    impl::build_record record;record.desc=*d;
    {
        reshade::api::resource sr{}; uint64_t soff = 0;
        if(d->ScratchAccelerationStructureData && p->device->resolve_gpu_address(d->ScratchAccelerationStructureData, &sr, &soff))
            record.game_scratch = reinterpret_cast<ID3D12Resource*>(sr.handle);
    }
    for(UINT i=0;i<d->Inputs.NumDescs;++i){
        if(d->Inputs.DescsLayout!=D3D12_ELEMENTS_LAYOUT_ARRAY && d->Inputs.DescsLayout!=D3D12_ELEMENTS_LAYOUT_ARRAY_OF_POINTERS){++reject_input;flush_internal("layout", false);return false;}
        auto g=d->Inputs.DescsLayout==D3D12_ELEMENTS_LAYOUT_ARRAY?d->Inputs.pGeometryDescs[i]:*d->Inputs.ppGeometryDescs[i];
        if(g.Type!=D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES){++reject_input;flush_internal("geometry", false);return false;}
        const auto&t=g.Triangles;
        if(t.VertexFormat!=DXGI_FORMAT_R32G32B32_FLOAT || !t.VertexCount || t.VertexBuffer.StrideInBytes<12 || t.VertexBuffer.StrideInBytes>(1ull<<20) ||
           (t.IndexCount && t.IndexFormat!=DXGI_FORMAT_R16_UINT && t.IndexFormat!=DXGI_FORMAT_R32_UINT)) {++reject_input;flush_internal("format", false);return false;}
        region read;
        if(!p->resolve(t.VertexBuffer.StartAddress,uint64_t(t.VertexCount-1)*t.VertexBuffer.StrideInBytes+12,read)){
            ++reject_resource;trace(p->id,"reject_vertex",t.VertexBuffer.StartAddress);flush_internal("resource", false);return false;}
        record.add_read(read);
        if(t.IndexCount){
            if(!p->resolve(t.IndexBuffer,uint64_t(t.IndexCount)*(t.IndexFormat==DXGI_FORMAT_R16_UINT?2:4),read)){
                ++reject_resource;trace(p->id,"reject_index",t.IndexBuffer);flush_internal("resource", false);return false;}
            record.add_read(read);
        }
        if(t.Transform3x4){if(!p->resolve(t.Transform3x4,48,read)){++reject_resource;flush_internal("transform", false);return false;}record.add_read(read);}
        record.add_geom(g);
    }
    if(!p->dxr && FAILED(reinterpret_cast<ID3D12Device*>(p->device->get_native())->QueryInterface(IID_PPV_ARGS(&p->dxr)))){
        ++reject_scratch;flush_internal("no_dxr", false);return false;}
    auto inputs=d->Inputs;inputs.DescsLayout=D3D12_ELEMENTS_LAYOUT_ARRAY;inputs.pGeometryDescs=record.geom_data();
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO sizes={};
    if(record.geom_count == 1) {
        single_geom_key k{inputs.Flags, record.geom_inline[0]};
        auto it = p->sizes1.find(k);
        if(it != p->sizes1.end()) sizes = it->second;
        else { p->dxr->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &sizes); if(p->sizes1.size() > 4096) p->sizes1.clear(); p->sizes1.emplace(k, sizes); }
    } else {
        std::string key(reinterpret_cast<const char*>(&inputs.Flags),sizeof(inputs.Flags));
        key.append(reinterpret_cast<const char*>(record.geom_data()),record.geom_count*sizeof(D3D12_RAYTRACING_GEOMETRY_DESC));
        auto it=p->sizes.find(key);
        if(it!=p->sizes.end())sizes=it->second;
        else {p->dxr->GetRaytracingAccelerationStructurePrebuildInfo(&inputs,&sizes);if(p->sizes.size()>4096)p->sizes.clear();p->sizes.emplace(std::move(key),sizes);}
    }
    const auto needed=align256(sizes.UpdateScratchDataSizeInBytes);
    if(!needed || needed>max_arena || !sizes.ResultDataMaxSizeInBytes){++reject_scratch;flush_internal("size", false);return false;}
    if(!p->resolve(d->DestAccelerationStructureData,sizes.ResultDataMaxSizeInBytes,record.write)){
        ++reject_resource;trace(p->id,"reject_destination",d->DestAccelerationStructureData);flush_internal("resource", false);return false;}
    {
        const auto *rd = record.reads_data();
        for(uint32_t k=0;k<record.read_count;++k)if(overlap(record.write,rd[k])){++reject_input;flush_internal("self_overlap", false);return false;}
    }
    bool conflict=false;
    const auto *rec_rd = record.reads_data();
    for(auto&other:p->pending){
        conflict|=overlap(other.write,record.write);
        const auto *ord = other.reads_data();
        for(uint32_t k=0;k<other.read_count;++k)conflict|=overlap(ord[k],record.write);
        for(uint32_t k=0;k<record.read_count;++k)conflict|=overlap(rec_rd[k],other.write);
    }
    if(conflict)flush_internal("conflict", false);
    if(p->pending.size()>=64)flush_internal("capacity", false);
    // Both modes follow the same sizing policy; audit mode only simulates the
    // arena, so its batch boundaries match batch mode when allocation succeeds.
    const uint64_t held=current==2?(p->scratch?p->scratch->size:0):p->simulated;
    uint64_t want=scratch_policy::arena_for(held,p->offset,needed);
    if(!want){flush_internal("capacity", false);want=scratch_policy::arena_for(held,0,needed);}
    if(!want){++reject_scratch;flush_internal("size", false);return false;}
    if(current!=2)p->simulated=want;
    else if(want!=held){
        auto next=acquire(reinterpret_cast<ID3D12Device*>(p->device->get_native()),want);
        // Could not grow: start a new batch in the current arena if the build fits.
        if(!next && !p->pending.empty()){flush_internal("capacity", false);if(held>=needed)want=held;}
        if(want!=held){
            if(!next){++reject_scratch;flush_internal("allocation", false);return false;}
            // Queued builds keep their offsets in the larger arena. An arena
            // already used by a flushed batch stays with the list until reset.
            if(p->scratch && p->scratch_recorded)p->retired.push_back(std::move(p->scratch));
            p->scratch=std::move(next);p->scratch_recorded=false;
        }
    }
    record.scratch_offset=p->offset;record.scratch_bytes=needed;p->offset+=needed;p->pending_mode=current;
    trace(p->id,"accepted",d->DestAccelerationStructureData,needed,record.read_count);
    p->pending.push_back(std::move(record));++accepted;
    return current==2;
}
struct async_access {
    using build_record = state::impl::build_record;
    static void take_builds(state *st, std::vector<build_record> &out) {
        if(!st || st->p->async_pending.empty()) return;
        for(auto &r : st->p->async_pending) out.push_back(std::move(r));
        st->p->async_pending.clear();
    }
};
bool scratch_idle(const std::shared_ptr<arena>&a){
    if(!a)return false;
    std::lock_guard lock(pool_mutex);
    if(a->poisoned)return false;
    for(auto&r:a->receipts)if(r.fence->GetCompletedValue()<r.value)return false;
    return true;
}
void wait_async_on_queue(ID3D12CommandQueue *q) {
    std::lock_guard lk(async_mutex);
    if(async_inflight_val > 0 && async_done_fence) {
        auto &waited = async_queue_waited[q];
        if(waited < async_inflight_val) {
            q->Wait(async_done_fence.Get(), async_inflight_val);
            waited = async_inflight_val;
            ++async_blas_waits;
        }
    }
}
void submit_async_blas_batch(ID3D12CommandQueue *q, std::vector<async_access::build_record> &mega) {
    if(mega.empty()) return;
    std::lock_guard lk(async_mutex);
    ComPtr<ID3D12Device> dev;
    if(FAILED(q->GetDevice(IID_PPV_ARGS(&dev))) || !dev) { ++async_blas_dropped; return; }
    uint64_t total_scratch = 0, max_single = 0;
    for(const auto &r : mega) { total_scratch += r.scratch_bytes; if(r.scratch_bytes > max_single) max_single = r.scratch_bytes; }
    if(!ensure_async_compute(dev.Get(), total_scratch, max_single)) { ++async_blas_dropped; return; }
    const uint64_t aval = ++anim_fence_val;
    if(FAILED(q->Signal(anim_done_fence.Get(), aval))) { ++async_blas_dropped; return; }
    auto &slot = async_slots[async_slot_cursor++ % kAsyncSlots];
    if(slot.fence_val > 0) wait_async_fence(slot.fence_val);
    if(FAILED(slot.alloc->Reset()) || FAILED(slot.cl4->Reset(slot.alloc.Get(), nullptr))) { ++async_blas_dropped; return; }
    D3D12_RESOURCE_BARRIER uav = {}; uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    const uint64_t scratch_base = async_scratch_buf->GetGPUVirtualAddress();
    uint64_t cur_off = 0;
    size_t chunk_start = 0;
    for(size_t i = 0; i < mega.size(); ++i) {
        auto &r = mega[i];
        bool conflict = (cur_off + r.scratch_bytes > async_scratch_bytes);
        if(!conflict) {
            const auto *rrd = r.reads_data();
            for(size_t j = chunk_start; j < i; ++j) {
                const auto &o = mega[j];
                if(overlap(o.write, r.write)) { conflict = true; break; }
                const auto *ord = o.reads_data();
                for(uint32_t k = 0; k < o.read_count; ++k) if(overlap(ord[k], r.write)) { conflict = true; break; }
                if(conflict) break;
                for(uint32_t k = 0; k < r.read_count; ++k) if(overlap(rrd[k], o.write)) { conflict = true; break; }
                if(conflict) break;
            }
        }
        if(conflict && i > chunk_start) {
            slot.cl4->ResourceBarrier(1, &uav);
            cur_off = 0;
            chunk_start = i;
        }
        auto desc = r.desc;
        desc.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        desc.Inputs.pGeometryDescs = r.geom_data();
        desc.ScratchAccelerationStructureData = scratch_base + cur_off;
        slot.cl4->BuildRaytracingAccelerationStructure(&desc, 0, nullptr);
        cur_off += r.scratch_bytes;
    }
    slot.cl4->ResourceBarrier(1, &uav);
    if(FAILED(slot.cl4->Close())) { ++async_blas_dropped; return; }
    async_queue->Wait(anim_done_fence.Get(), aval);
    ID3D12CommandList *cls[1] = { slot.cl4.Get() };
    async_queue->ExecuteCommandLists(1, cls);
    const uint64_t bval = ++async_fence_val;
    if(SUCCEEDED(async_queue->Signal(async_done_fence.Get(), bval))) {
        slot.fence_val = bval;
        async_inflight_val = bval;
        async_queue_waited.clear();
        async_inflight_atomic.store(bval, std::memory_order_release);
        ++async_blas_batches;
        async_blas_builds += mega.size();
    } else {
        ++async_blas_dropped;
    }
}
void flush_queue_locked(ID3D12CommandQueue *q, pending_submit &ps) {
    if(ps.lists.empty()) {
        if(!ps.arenas.empty()) { submitted(q, ps.arenas); ps.arenas.clear(); }
        ps.call_count = 0;
        ps.has_async = false;
        return;
    }
    std::vector<async_access::build_record> mega;
    if(ps.has_async) {
        for(auto *st : ps.states) {
            async_access::take_builds(st, mega);
        }
    }
    if(ps.call_count > 1) coalesced_submits += (ps.call_count - 1);
    ++emitted_submits;
    q->ExecuteCommandLists(static_cast<UINT>(ps.lists.size()), ps.lists.data());
    submitted(q, ps.arenas);
    for(auto *st : ps.states) {
        if(st) st->track_queued(-1);
    }
    ps.lists.clear();
    ps.states.clear();
    ps.arenas.clear();
    ps.call_count = 0;
    ps.has_async = false;
    if(!mega.empty()) {
        submit_async_blas_batch(q, mega);
    }
}
void flush_queue(ID3D12CommandQueue *q) {
    std::lock_guard lock(submit_mutex);
    auto it = pending_submits.find(q);
    if(it != pending_submits.end()) flush_queue_locked(q, it->second);
}
void flush_all_queues() {
    std::lock_guard lock(submit_mutex);
    for(auto &[q, ps] : pending_submits) flush_queue_locked(q, ps);
}
void execute_lists(ID3D12CommandQueue *q, UINT count, ID3D12CommandList *const *orig_lists, state *const *states,
                   const std::vector<std::shared_ptr<arena>> &arenas) {
    const unsigned cm = coalesce_mode.load(std::memory_order_relaxed);
    const bool skip_empty = (cm >= 1) && !profiling_active.load(std::memory_order_relaxed);
    ID3D12CommandList *stack_lists[128];
    state *stack_states[128];
    std::vector<ID3D12CommandList*> heap_lists;
    std::vector<state*> heap_states;
    ID3D12CommandList **filtered = stack_lists;
    state **filtered_states = stack_states;
    if(count > 128) {
        heap_lists.resize(count);
        heap_states.resize(count);
        filtered = heap_lists.data();
        filtered_states = heap_states.data();
    }
    size_t n_filtered = 0;
    for(UINT i = 0; i < count; ++i) {
        if(skip_empty && states && states[i] && states[i]->empty()) {
            ++skipped_empty_cls;
            continue;
        }
        filtered[n_filtered] = orig_lists[i];
        filtered_states[n_filtered] = states ? states[i] : nullptr;
        ++n_filtered;
    }
    std::lock_guard lock(submit_mutex);
    auto &ps = pending_submits[q];
    if(n_filtered == 0 && arenas.empty()) {
        if(cm < 2) flush_queue_locked(q, ps);
        return;
    }
    for(size_t i = 0; i < n_filtered; ++i) {
        state *st = filtered_states[i];
        const bool is_async = st && st->has_async_builds();
        // Proxy-less lists (st == nullptr), RT consumers, unverified compute, and animation lists wait for in-flight async BLAS.
        const bool needs_async_done = !st || st->has_rt_consumer() || st->has_anim_dispatch() || is_async;
        // Once consecutive animation lists finish and a non-async list arrives, flush now to kick off Async Compute.
        if(ps.has_async && !is_async) {
            flush_queue_locked(q, ps);
        }
        if(needs_async_done && async_inflight_atomic.load(std::memory_order_acquire) > 0) {
            bool need_wait = false;
            {
                std::lock_guard lk(async_mutex);
                need_wait = (async_inflight_val > 0 && async_queue_waited[q] < async_inflight_val);
            }
            if(need_wait) {
                if(!ps.lists.empty()) flush_queue_locked(q, ps);
                wait_async_on_queue(q);
            }
        }
        if(!ps.lists.empty() && ps.lists.size() >= 128) {
            flush_queue_locked(q, ps);
        }
        ps.lists.push_back(filtered[i]);
        ps.states.push_back(st);
        if(st) st->track_queued(1);
        if(is_async) ps.has_async = true;
    }
    for(const auto &a : arenas) ps.arenas.push_back(a);
    ++ps.call_count;
    if(cm < 2) {
        flush_queue_locked(q, ps);
    }
}
void submitted(ID3D12CommandQueue*q,const std::vector<std::shared_ptr<arena>>&arenas){
    if(arenas.empty())return;
    std::lock_guard lock(pool_mutex);auto&state=queues[q];
    if(!state.fence){ComPtr<ID3D12Device> device;q->GetDevice(IID_PPV_ARGS(&device));
        if(!device || FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&state.fence)))){
            for(auto&a:arenas)a->poisoned=true;return;}}
    const auto value=++state.next;
    if(FAILED(q->Signal(state.fence.Get(),value))){for(auto&a:arenas)a->poisoned=true;return;}
    for(auto&a:arenas){
        auto it=std::find_if(a->receipts.begin(),a->receipts.end(),[&](const receipt&r){return r.fence.Get()==state.fence.Get();});
        if(it==a->receipts.end())a->receipts.push_back({state.fence,value});else it->value=value;
    }
}
}
#ifndef ER_BATCH_STANDALONE
extern "C" __declspec(dllexport) void ERBatchTag(reshade::api::command_list*list,unsigned flags){
    static_cast<D3D12GraphicsCommandList*>(list)->_er_batch.tag(flags);
}
#endif
extern "C" __declspec(dllexport) unsigned ERBatchControl(unsigned value){
    if(value<=2)er_batch::mode=value;return er_batch::mode.load();
}
extern "C" __declspec(dllexport) unsigned ERBatchBarrierOpt(unsigned value){
    if(value<=2)er_batch::barrier_opt=value;return er_batch::barrier_opt.load();
}
extern "C" __declspec(dllexport) unsigned ERBatchCoalesce(unsigned value){
    if(value<=2){er_batch::coalesce_mode=value;if(value<2)er_batch::flush_all_queues();}
    return er_batch::coalesce_mode.load();
}
extern "C" __declspec(dllexport) unsigned ERBatchAnimOverlap(unsigned value){
    if(value<=2)er_batch::anim_overlap=value;return er_batch::anim_overlap.load();
}
extern "C" __declspec(dllexport) unsigned ERBatchCompactStatic(unsigned value){
    if(value<=1)er_batch::compact_static=value;return er_batch::compact_static.load();
}
extern "C" __declspec(dllexport) unsigned ERBatchAsyncBlas(unsigned value){
    if(value<=1)er_batch::async_blas=value;return er_batch::async_blas.load();
}
extern "C" __declspec(dllexport) void ERBatchUavStats(uint64_t *uav, uint64_t *after_blas){
    if(uav) *uav = er_batch::uav_barriers_seen.load(std::memory_order_relaxed);
    if(after_blas) *after_blas = er_batch::uav_after_blas_seen.load(std::memory_order_relaxed);
}
extern "C" __declspec(dllexport) void ERBatchProfiling(unsigned active){
    er_batch::profiling_active=(active!=0);
    if(active)er_batch::flush_all_queues();
}
extern "C" __declspec(dllexport) void ERBatchTick(uint64_t frame){
    using namespace er_batch;live_frame=frame;
    if(trace_frame.load() && frame>trace_frame.load()+4){
        std::lock_guard lock(trace_mutex);std::ofstream out(trace_path);
        out<<"frame,list,event,a,b,c\n";for(auto&s:trace_rows)out<<s<<'\n';trace_rows.clear();trace_frame=0;
    }
}
extern "C" __declspec(dllexport) bool ERBatchTrace(const char*path){
    using namespace er_batch;std::lock_guard lock(trace_mutex);if(trace_frame.load() || !path)return false;
    trace_path=path;trace_rows.clear();trace_frame=live_frame.load()+3;return true;
}
extern "C" __declspec(dllexport) void ERBatchStatus(char*buffer,unsigned capacity){
    using namespace er_batch;std::ostringstream s;
    s<<"batch_mode="<<mode<<" candidates="<<candidates<<" accepted="<<accepted<<" batches="<<batches
     <<" multi_batches="<<multi_batches<<" batched_builds="<<batched_builds<<" max_batch="<<max_batch
     <<" reject_post="<<reject_post<<" reject_resource="<<reject_resource<<" reject_input="<<reject_input
     <<" reject_scratch="<<reject_scratch<<" reject_mode="<<reject_mode
     <<" flush_transition="<<flush_transition<<" flush_alias="<<flush_alias<<" flush_dispatch="<<flush_dispatch
     <<" flush_work="<<flush_work<<" flush_conflict="<<flush_conflict
     <<" barrier_opt="<<barrier_opt<<" elided_barriers="<<elided_barriers<<" kept_uav_pairs="<<kept_uav_pairs<<" merged_barriers="<<merged_barrier_calls
     <<" coalesce="<<coalesce_mode<<" skipped_empty_cls="<<skipped_empty_cls
     <<" coalesced_submits="<<coalesced_submits<<" emitted_submits="<<emitted_submits
     <<" anim_overlap="<<anim_overlap<<" anim_held_post="<<anim_held_post
     <<" anim_elided_pre="<<anim_elided_pre<<" anim_elided_uav="<<anim_elided_uav
     <<" compact_static="<<compact_static<<" compact_q="<<compact_queued<<" compact_done="<<compact_done
     <<" compact_orig_kib="<<compact_orig_kib<<" compact_new_kib="<<compact_new_kib
     <<" async_blas="<<async_blas<<" async_batches="<<async_blas_batches
     <<" async_builds="<<async_blas_builds<<" async_waits="<<async_blas_waits
     <<" async_dropped="<<async_blas_dropped;
    {std::lock_guard lock(pool_mutex);s<<" scratch_kib="<<pool_bytes/1024<<" scratch_arenas="<<pool.size();}
    if(capacity){const auto text=s.str();const auto n=std::min<size_t>(text.size(),capacity-1);std::memcpy(buffer,text.data(),n);buffer[n]=0;}
}
