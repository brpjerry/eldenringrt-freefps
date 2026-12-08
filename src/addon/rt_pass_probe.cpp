// SPDX-License-Identifier: BSD-3-Clause
// GPU pass logger and refit batching tagger, built into EldenRingRT.dll as a
// ReShade built-in add-on (see register_addon_rt_pass_probe).
// Uses Mason Petrosky's MIT-licensed GpuProfiler; see licenses/Mason-Petrosky-MIT.txt.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <reshade.hpp>
#include "gpu_profiler.hpp"
#include "vegetation_policy.hpp"
#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <shared_mutex>
#include <sstream>
#include <unordered_map>
#include <vector>
using namespace reshade::api;
namespace fs=std::filesystem;
// Native batching entry points, defined in er_batch.cpp in this same DLL.
extern "C" void ERBatchTag(command_list*,unsigned);
extern "C" unsigned ERBatchControl(unsigned);
extern "C" unsigned ERBatchBarrierOpt(unsigned);
extern "C" unsigned ERBatchCoalesce(unsigned);
extern "C" unsigned ERBatchAnimOverlap(unsigned);
extern "C" unsigned ERBatchCompactStatic(unsigned);
extern "C" unsigned ERBatchAsyncBlas(unsigned);
extern "C" void ERBatchUavStats(uint64_t*,uint64_t*);
extern "C" void ERBatchProfiling(unsigned);
extern "C" void ERBatchTick(uint64_t);
extern "C" bool ERBatchTrace(const char*);
extern "C" void ERBatchStatus(char*,unsigned);
extern HMODULE g_module_handle;
namespace {
fs::path folder;
erdlss::GpuProfiler profiler;
device* active_device=nullptr;
std::atomic<uint64_t> frame{0}, builds{0}, updates{0}, vegetation{0}, other_animation{0}, skipped{0}, rays{0};
std::atomic<uint32_t> interval{1};
// Also batch refits after other pre-RayQuery animation compute (skinned
// characters and other animated meshes), not only recognized vegetation.
std::atomic<bool> all_animation{false};
bool draw_hooks_registered=false;
struct PipelineMeta {
    std::string name;
    bool is_legacy=false;
    bool is_anim=false;
    bool is_veg=false;
};
std::shared_mutex names_mutex;
std::unordered_map<uint64_t,PipelineMeta> pipeline_meta;
bool LegacyBytecode(const shader_desc& shader) {
    // DXBC SHDR/SHEX shader-model <=5 compute cannot read acceleration structures.
    const auto* b=static_cast<const unsigned char*>(shader.code);
    if(!b || shader.code_size<32 || memcmp(b,"DXBC",4)!=0)return false;
    auto word=[&](size_t n){uint32_t v;memcpy(&v,b+n,4);return v;};
    const uint32_t chunks=word(28);
    if(chunks>64 || 32ull+4ull*chunks>shader.code_size)return false;
    for(uint32_t i=0;i<chunks;++i){
        const auto offset=word(32+4*i);
        if(uint64_t(offset)+12>shader.code_size)continue;
        if(memcmp(b+offset,"SHDR",4)!=0 && memcmp(b+offset,"SHEX",4)!=0 && memcmp(b+offset,"DXIL",4)!=0)continue;
        const auto token=word(offset+8);
        const auto major=(token>>4)&15,minor=token&15;
        return (token>>16)==5 && (major<=5 || (major==6 && minor<=4));
    }
    return false;
}
std::mutex vegetation_mutex;
std::unordered_map<uint64_t,uint64_t> vegetation_seen;
std::atomic<uint64_t> audit_frame{0};
std::mutex audit_mutex;
std::vector<std::string> audit_rows;
std::string audit_label;
struct __declspec(uuid("4f39e81a-0139-4dda-9fa1-4513eeb98c61")) ListData {
    uint64_t compute=0,graphics=0,anim_pipeline=0;
    std::string last_label;
    bool compute_legacy=false,compute_anim=false,compute_veg=false;
    bool saw_animation=false,only_vegetation=true,only_true_vegetation=true;
};
void Log(const std::string& s) {
    reshade::log::message(reshade::log::level::info,s.c_str());
    std::ofstream(folder/"probe.log",std::ios::app)<<s<<'\n';
}
std::string Name(uint64_t p) {std::shared_lock lock(names_mutex);auto i=pipeline_meta.find(p);return i==pipeline_meta.end()?"unknown":i->second.name;}
bool IsVegetation(const std::string& s) {
    return s.find("_Animation")!=std::string::npos && s.find("_Skin")==std::string::npos &&
        (s.starts_with("SpeedTree_") || s.find("Vesitation")!=std::string::npos || s.find("Grass")!=std::string::npos);
}
void Boundary(command_list* list,const std::string& label,bool force=true) {
    const uint64_t f=frame.load(std::memory_order_relaxed);
    if(!profiler.capturing(f)) return;
    auto* data=list->get_private_data<ListData>();
    if(!data) return;
    if(force || data->last_label!=label) {
        profiler.Boundary(reinterpret_cast<ID3D12GraphicsCommandList*>(list->get_native()),f,label,1);
        data->last_label=label;
    }
}
void InitDevice(device* dev) {
    if(dev->get_api()!=device_api::d3d12 || active_device) return;
    active_device=dev;Log("D3D12 device registered; timestamps allocated only on capture request");
}
void DestroyDevice(device* dev) {if(dev==active_device) {profiler.Shutdown();active_device=nullptr;std::lock_guard lock(vegetation_mutex);vegetation_seen.clear();}}
void InitList(command_list* list) {list->create_private_data<ListData>();}
void DestroyList(command_list* list) {list->destroy_private_data<ListData>();}
void ResetList(command_list* list) {
    if(auto* d=list->get_private_data<ListData>()) *d=ListData{};
    if(profiler.armed()) profiler.ListStart(reinterpret_cast<ID3D12GraphicsCommandList*>(list->get_native()));
}
void CloseList(command_list* list) {
    if(profiler.armed()) profiler.ListEnd(reinterpret_cast<ID3D12GraphicsCommandList*>(list->get_native()),frame.load(),1);
}
void InitPipeline(device*,pipeline_layout,uint32_t count,const pipeline_subobject* subs,pipeline p) {
    std::string name;
    bool legacy=false;
    for(uint32_t i=0;i<count;++i) {
        const char* suffix=nullptr;
        if(subs[i].type==pipeline_subobject_type::compute_shader) suffix=".cpo.pdb";
        else if(subs[i].type==pipeline_subobject_type::pixel_shader) suffix=".ppo.pdb";
        else if(subs[i].type==pipeline_subobject_type::vertex_shader && name.empty()) suffix=".vpo.pdb";
        if(!suffix || !subs[i].data) continue;
        const auto* shader=static_cast<const shader_desc*>(subs[i].data);
        if(!shader->code) continue;
        if(subs[i].type==pipeline_subobject_type::compute_shader)legacy=LegacyBytecode(*shader);
        std::string_view bytes(static_cast<const char*>(shader->code),shader->code_size);
        auto end=bytes.find(suffix);
        if(end==std::string_view::npos) continue;
        auto start=bytes.find_last_of("\\/",end);
        if(start==std::string_view::npos || end-start>512) continue;
        name=bytes.substr(start+1,end-start-1);
        if(subs[i].type==pipeline_subobject_type::compute_shader && IsVegetation(name)) {
            static std::mutex dump_mutex;static unsigned dumped=0;
            std::lock_guard dump_lock(dump_mutex);
            if(dumped<8){
                std::error_code ec;fs::create_directories(folder/"shaders",ec);
                std::ofstream out(folder/"shaders"/("animation-"+std::to_string(dumped++)+".dxbc"),std::ios::binary);
                out.write(static_cast<const char*>(shader->code),shader->code_size);
                Log("Animation shader "+name+" pre-RayQuery model="+std::to_string(legacy));
            }
        }
    }
    if(!name.empty()) {
        const bool is_anim = name.find("_Animation")!=std::string::npos;
        const bool is_veg = is_anim && IsVegetation(name);
        std::unique_lock lock(names_mutex);
        pipeline_meta[p.handle]={std::move(name),legacy,is_anim,is_veg};
    }
}
void DestroyPipeline(device*,pipeline p) {std::unique_lock lock(names_mutex);pipeline_meta.erase(p.handle);}
void BindPipeline(command_list* list,pipeline_stage stages,pipeline p) {
    auto* d=list->get_private_data<ListData>();if(!d)return;
    if((stages&pipeline_stage::compute_shader)!=0) {
        if(d->compute != p.handle) {
            d->compute=p.handle;
            std::shared_lock lock(names_mutex);
            auto it=pipeline_meta.find(p.handle);
            if(it!=pipeline_meta.end()) {
                d->compute_legacy=it->second.is_legacy;
                d->compute_anim=it->second.is_anim;
                d->compute_veg=it->second.is_veg;
            } else {
                d->compute_legacy=false;d->compute_anim=false;d->compute_veg=false;
            }
        }
    }
    if((stages&pipeline_stage::all_graphics)!=0) d->graphics=p.handle;
}
bool Dispatch(command_list* list,uint32_t x,uint32_t y,uint32_t z) {
    auto* d=list->get_private_data<ListData>();if(!d)return false;
    const bool safe=d->compute_legacy && (d->compute_veg || (all_animation.load(std::memory_order_relaxed) && d->compute_anim));
    ERBatchTag(list,safe?1:0);
    const uint64_t f=frame.load(std::memory_order_relaxed);
    if(profiler.capturing(f)) {
        Boundary(list,"CS "+Name(d->compute)+" ["+std::to_string(x)+"x"+std::to_string(y)+"x"+std::to_string(z)+"]");
    }
    if(d->compute_anim) {
        d->saw_animation=true;d->only_vegetation &= safe;d->only_true_vegetation &= d->compute_veg;d->anim_pipeline=d->compute;
    } else if(d->saw_animation) d->only_vegetation=false; // Unknown intervening compute: preserve the update.
    return false;
}
bool Draw(command_list* list,uint32_t,uint32_t,uint32_t,uint32_t) {
    const uint64_t f=frame.load(std::memory_order_relaxed);
    if(!profiler.capturing(f)) return false;
    if(auto* d=list->get_private_data<ListData>()) Boundary(list,"Graphics "+Name(d->graphics),false);
    return false;
}
bool DrawIndexed(command_list* list,uint32_t a,uint32_t b,uint32_t c,int32_t,uint32_t d) {return Draw(list,a,b,c,d);}
void SetDrawHooks(bool enable) {
    if(enable == draw_hooks_registered) return;
    if(enable) {
        reshade::register_event<reshade::addon_event::draw>(Draw);
        reshade::register_event<reshade::addon_event::draw_indexed>(DrawIndexed);
    } else {
        reshade::unregister_event<reshade::addon_event::draw>(Draw);
        reshade::unregister_event<reshade::addon_event::draw_indexed>(DrawIndexed);
    }
    draw_hooks_registered = enable;
}
bool BuildAS(command_list* list,acceleration_structure_type type,acceleration_structure_build_flags flags,
             uint32_t input_count,const acceleration_structure_build_input* inputs,resource scratch,uint64_t scratch_offset,resource_view source,
             resource_view dest,acceleration_structure_build_mode mode) {
    builds.fetch_add(1,std::memory_order_relaxed);
    const bool top=type==acceleration_structure_type::top_level;
    const bool update=mode==acceleration_structure_build_mode::update;
    auto* d=list->get_private_data<ListData>();
    const bool eligible=!top && update && d && d->saw_animation && d->only_vegetation && source.handle!=0 && source.handle==dest.handle
        && reinterpret_cast<ID3D12GraphicsCommandList*>(list->get_native())->GetType()==D3D12_COMMAND_LIST_TYPE_DIRECT;
    if(update) updates.fetch_add(1,std::memory_order_relaxed);
    // vegetation counts refits eligible for vegetation-only cadence; other
    // batched animation (characters, animated meshes) is counted separately.
    if(eligible) (d->only_true_vegetation?vegetation:other_animation).fetch_add(1,std::memory_order_relaxed);
    ERBatchTag(list,0x100|(eligible?1:0));
    bool omit=false;
    const uint32_t iv=interval.load(std::memory_order_relaxed);
    const uint64_t f=frame.load(std::memory_order_relaxed);
    if(iv > 1) {
        std::lock_guard lock(vegetation_mutex);
        // Reduced cadence stays vegetation-only, even when other animation is batched.
        if(eligible && d->only_true_vegetation) {
            auto& last_seen=vegetation_seen[dest.handle];
            omit=SkipVegetationRefit(f,last_seen,dest.handle,iv);
            last_seen=f;
        } else if(!top) vegetation_seen.erase(dest.handle);
    }
    if(profiler.capturing(f)) {
        std::string label=top?"TLAS build":update?"BLAS update":"BLAS build";
        label+=" flags="+std::to_string(static_cast<uint32_t>(flags));
        if(d && d->saw_animation) label+=" after "+Name(d->anim_pipeline);
        if(omit) label="SKIPPED "+label;
        Boundary(list,label);
    }
    if(audit_frame.load(std::memory_order_relaxed)!=0 && f==audit_frame.load(std::memory_order_relaxed) && inputs && input_count<4096) {
        std::lock_guard lock(audit_mutex);
        const std::string anim_name = (d && d->anim_pipeline) ? Name(d->anim_pipeline) : std::string{};
        for(uint32_t i=0;i<input_count && audit_rows.size()<32768;++i) {
            const auto& in=inputs[i];
            std::ostringstream row;
            row<<f<<','<<(top?"TLAS":"BLAS")<<','<<update<<','<<eligible<<','<<omit<<','
               <<dest.handle<<','<<source.handle<<','<<scratch.handle<<','<<scratch_offset<<','<<i<<','<<static_cast<unsigned>(in.type);
            if(in.type==acceleration_structure_build_input_type::triangles) {
                const auto& t=in.triangles;
                row<<','<<t.vertex_buffer.handle<<','<<t.vertex_offset<<','<<t.vertex_count<<','<<t.vertex_stride
                   <<','<<t.index_buffer.handle<<','<<t.index_offset<<','<<t.index_count;
            } else row<<",0,0,0,0,0,0,0";
            auto animation=anim_name;std::replace(animation.begin(),animation.end(),',',';');
            row<<','<<animation;audit_rows.push_back(row.str());
        }
    }
    if(d) {d->saw_animation=false;d->only_vegetation=true;d->only_true_vegetation=true;d->anim_pipeline=0;}
    if(omit) skipped.fetch_add(1,std::memory_order_relaxed);
    return omit;
}
bool Rays(command_list* list,resource,uint64_t,uint64_t,resource,uint64_t,uint64_t,uint64_t,
          resource,uint64_t,uint64_t,uint64_t,resource,uint64_t,uint64_t,uint64_t,uint32_t w,uint32_t h,uint32_t depth) {
    rays.fetch_add(1,std::memory_order_relaxed);
    const uint64_t f=frame.load(std::memory_order_relaxed);
    if(profiler.capturing(f)) Boundary(list,"DispatchRays "+std::to_string(w)+"x"+std::to_string(h)+"x"+std::to_string(depth));
    return false;
}
void Present(command_queue* queue,swapchain*,const rect*,const rect*,uint32_t,const rect*) {
    if(queue->get_device()->get_api()!=device_api::d3d12)return;
    const uint64_t now=++frame;
    ERBatchTick(now);
    if(audit_frame.load()!=0 && now>audit_frame.load()+3) {
        std::lock_guard lock(audit_mutex);
        std::error_code ec;fs::create_directories(folder/"captures",ec);
        std::ofstream out(folder/"captures"/("geometry_"+audit_label+".csv"));
        out<<"frame,type,update,eligible,skipped,dest,source,scratch_resource,scratch_offset,input_index,input_type,vertex_resource,vertex_offset,vertex_count,vertex_stride,index_resource,index_offset,index_count,animation\n";
        for(const auto& row:audit_rows)out<<row<<'\n';
        out.close();audit_frame=0;Log("Geometry audit written: "+audit_label);audit_rows.clear();
    }
    if(profiler.armed() && now>profiler.end()+8) {
        queue->wait_idle();
        if(const auto n=profiler.used();n) {
            queue->get_immediate_command_list()->copy_query_heap_results(
                {reinterpret_cast<uint64_t>(profiler.heap())},query_type::timestamp,0,n,
                {reinterpret_cast<uint64_t>(profiler.readback())},0,sizeof(uint64_t));
            queue->flush_immediate_command_list();queue->wait_idle();
        }
        auto status=profiler.Write(folder/"captures");SetDrawHooks(false);ERBatchProfiling(0);Log(status);std::ofstream(folder/"command.done")<<status;
    }
    static ULONGLONG last_poll=0;
    if(GetTickCount64()-last_poll<200)return;
    last_poll=GetTickCount64();
    std::ifstream in(folder/"command.txt");if(!in)return;
    std::string command;std::getline(in,command);in.close();
    std::error_code ec;fs::remove(folder/"command.txt",ec);
    std::istringstream input(command);std::string verb;input>>verb;
    std::string reply;
    if(verb=="capture") {
        unsigned count=0;std::string label;input>>count>>label;
        bool safe=!label.empty() && label.size()<64 && label.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_")==std::string::npos;
        if(safe && count>=1 && count<=24 && !profiler.armed() && !profiler.ready() && active_device)
            profiler.Init(reinterpret_cast<ID3D12Device*>(active_device->get_native()));
        if(!safe || count<1 || count>24 || !profiler.ready() || profiler.armed())reply="Capture rejected: invalid parameters, heap unavailable, or capture in progress";
        else {
            UINT64 frequency=0;
            HRESULT hr=reinterpret_cast<ID3D12CommandQueue*>(queue->get_native())->GetTimestampFrequency(&frequency);
            if(FAILED(hr)||!frequency)reply="No timestamp frequency";
            else {ERBatchProfiling(1);SetDrawHooks(true);profiler.set_frequency(frequency);profiler.Arm(now+3,count,label);reply="Capture armed: "+label;}
        }
    } else if(verb=="audit") {
        std::string label;input>>label;
        if(label.empty() || label.size()>63 || label.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_")!=std::string::npos || audit_frame.load()!=0) reply="Audit rejected";
        else {std::lock_guard lock(audit_mutex);audit_rows.clear();audit_label=label;audit_frame=now+3;reply="Audit armed: "+label;}
    } else if(verb=="batch") {
        unsigned value=99;input>>value;
        if(value>2 || profiler.armed())reply="Batch mode rejected";
        else {ERBatchControl(value);reply="Batch mode="+std::to_string(value);}
    } else if(verb=="barrieropt") {
        unsigned value=99;input>>value;
        if(value>2 || profiler.armed())reply="BarrierOpt rejected";
        else {ERBatchBarrierOpt(value);reply="BarrierOpt="+std::to_string(value);}
    } else if(verb=="coalesce") {
        unsigned value=99;input>>value;
        if(value>2 || profiler.armed())reply="Coalesce rejected";
        else {ERBatchCoalesce(value);reply="Coalesce="+std::to_string(value);}
    } else if(verb=="animoverlap") {
        unsigned value=99;input>>value;
        if(value>2 || profiler.armed())reply="AnimOverlap rejected";
        else {ERBatchAnimOverlap(value);reply="AnimOverlap="+std::to_string(value);}
    } else if(verb=="compact") {
        unsigned value=99;input>>value;
        if(value>1 || profiler.armed())reply="Compact rejected";
        else {ERBatchCompactStatic(value);reply="CompactStatic="+std::to_string(value);}
    } else if(verb=="asyncblas") {
        unsigned value=99;input>>value;
        if(value>1 || profiler.armed())reply="AsyncBlas rejected";
        else {ERBatchAsyncBlas(value);reply="AsyncBlas="+std::to_string(value);}
    } else if(verb=="animation") {
        unsigned value=99;input>>value;
        if(value>1 || profiler.armed())reply="Animation scope rejected";
        else {all_animation=value==1;reply="Batch all animation="+std::to_string(value);}
    } else if(verb=="batchstatus") {
        char buffer[2048]={};ERBatchStatus(buffer,sizeof(buffer));reply=buffer;
    } else if(verb=="batchaudit") {
        std::string label;input>>label;
        bool safe=!label.empty() && label.size()<64 && label.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_")==std::string::npos;
        std::error_code ec;fs::create_directories(folder/"captures",ec);
        if(safe && ERBatchTrace((folder/"captures"/("native_"+label+".csv")).string().c_str()))reply="Native audit armed";
        else reply="Native audit rejected";
    } else if(verb=="interval") {
        unsigned n=0;input>>n;
        if(n<1 || n>4 || profiler.armed())reply="Interval rejected";
        else {interval=n;reply="Vegetation in-place update interval="+std::to_string(n);}
    } else if(verb=="status") {
        uint64_t ub=0, uab=0; ERBatchUavStats(&ub, &uab);
        std::ostringstream s;s<<"frame="<<frame<<" interval="<<interval<<" builds="<<builds<<" updates="<<updates
            <<" vegetation="<<vegetation<<" other_animation="<<other_animation<<" skipped="<<skipped<<" rays="<<rays
            <<" uav_barriers="<<ub<<" uav_after_blas="<<uab;reply=s.str();
    } else reply="Unknown command";
    Log(reply);std::ofstream(folder/"command.done")<<reply;
}
}
#define RT_PASS_PROBE_EVENTS(X) \
    X(init_device,InitDevice) X(destroy_device,DestroyDevice) X(init_command_list,InitList) \
    X(destroy_command_list,DestroyList) X(reset_command_list,ResetList) X(close_command_list,CloseList) \
    X(init_pipeline,InitPipeline) X(destroy_pipeline,DestroyPipeline) X(bind_pipeline,BindPipeline) \
    X(dispatch,Dispatch) X(build_acceleration_structure,BuildAS) \
    X(dispatch_rays,Rays) X(present,Present)
// Called from ReShade's add-on manager, like its other built-in add-ons.
void register_addon_rt_pass_probe() {
    std::wstring path(32768,L'\0');
    const auto length=GetModuleFileNameW(g_module_handle,path.data(),static_cast<DWORD>(path.size()));
    path.resize(length);folder=fs::path(path).parent_path();
    const auto settings=(folder/L"RTVegetation.ini");
    const auto bm = ERBatchControl(GetPrivateProfileIntW(L"Settings",L"BatchMode",2,settings.c_str()));
    const auto bopt = ERBatchBarrierOpt(GetPrivateProfileIntW(L"Settings",L"BarrierOpt",2,settings.c_str()));
    const auto coal = ERBatchCoalesce(GetPrivateProfileIntW(L"Settings",L"CoalesceSubmits",2,settings.c_str()));
    const auto aov = ERBatchAnimOverlap(GetPrivateProfileIntW(L"Settings",L"AnimOverlap",2,settings.c_str()));
    const auto comp = ERBatchCompactStatic(GetPrivateProfileIntW(L"Settings",L"CompactStaticBLAS",1,settings.c_str()));
    const auto ablas = ERBatchAsyncBlas(GetPrivateProfileIntW(L"Settings",L"AsyncBLAS",1,settings.c_str()));
    const auto configured=GetPrivateProfileIntW(L"Settings",L"UpdateInterval",1,settings.c_str());
    interval=configured>=1 && configured<=4?configured:1;
    all_animation=GetPrivateProfileIntW(L"Settings",L"BatchAllAnimation",1,settings.c_str())==1;
    // "native bridge=1" is kept for log compatibility; the bridge is now always linked in.
    Log("RT batch experiment loaded; interval="+std::to_string(interval.load())+" native bridge=1"
        " all_animation="+std::to_string(all_animation.load())+
        " batch="+std::to_string(bm)+" barrier_opt="+std::to_string(bopt)+
        " coalesce="+std::to_string(coal)+" anim_overlap="+std::to_string(aov)+
        " compact_static="+std::to_string(comp)+" async_blas="+std::to_string(ablas));
#define ON(event,fn) reshade::register_event<reshade::addon_event::event>(fn);
    RT_PASS_PROBE_EVENTS(ON)
#undef ON
}
void unregister_addon_rt_pass_probe() {
    SetDrawHooks(false);
#define OFF(event,fn) reshade::unregister_event<reshade::addon_event::event>(fn);
    RT_PASS_PROBE_EVENTS(OFF)
#undef OFF
}
