// SPDX-License-Identifier: BSD-3-Clause
// Experimental Elden Ring vegetation BLAS batcher. Local modification, 2026-11-07.
#pragma once
#include <d3d12.h>
#include <memory>
#include <vector>
namespace reshade::d3d12 { class device_impl; }
namespace er_batch {
struct arena;
// Committed buffers and verified nonaliasing placed buffers are admitted.
// Reserved, shared, aliased and unknown allocations retain the original path.
void committed_resource(ID3D12Resource *, D3D12_HEAP_FLAGS);
void placed_resource(ID3D12Resource *, ID3D12Heap *, uint64_t offset);
void forget_resource(ID3D12Resource *);
void adjust_prebuild_info(D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS &inputs);
class state {
public:
    state(); ~state();
    state(const state &) = delete;
    void init(reshade::d3d12::device_impl *, ID3D12GraphicsCommandList *);
    void tag(unsigned flags);
    void reset();
    void dispatch();
    bool barrier(UINT, const D3D12_RESOURCE_BARRIER *);
    void flush(const char *reason);
    void flush_copy_buffer(ID3D12Resource *dst, ID3D12Resource *src);
    void flush_copy_texture(ID3D12Resource *dst, ID3D12Resource *src);
    void disable(const char *reason);
    bool build(const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC *, UINT post_count);
    void on_dispatch_rays();
    bool empty() const;
    bool has_rt_consumer() const;
    bool has_async_builds() const;
    bool has_anim_dispatch() const;
    void track_queued(int delta);
    // Every arena this recording references, for submission receipts.
    std::vector<std::shared_ptr<arena>> scratch() const;
private:
    struct impl;
    std::unique_ptr<impl> p;
    void flush_internal(const char *reason, bool external_work);
    friend struct async_access;
};
void execute_lists(ID3D12CommandQueue *, UINT count, ID3D12CommandList *const *orig_lists, state *const *states,
                   const std::vector<std::shared_ptr<arena>> &arenas);
void flush_queue(ID3D12CommandQueue *);
void flush_all_queues();
void submitted(ID3D12CommandQueue *, const std::vector<std::shared_ptr<arena>> &);
// True when every recorded submission using the arena has completed (diagnostics/tests).
bool scratch_idle(const std::shared_ptr<arena> &);
}
