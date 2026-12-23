#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Fast local Windows x64 cross-build of EldenRingRT.dll using clang-cl + lld-link + xwin + ninja.

Run scripts/prepare.py first, and use a Python that has requirements-build.txt installed.
For quick experiments only: published numbers come from the MSVC build that CI makes."""
import argparse, json, shutil, struct, subprocess, sys
import xml.etree.ElementTree as ET
from pathlib import Path

from bench_common import REPO, settings

sys.path.insert(0, str(REPO / "scripts"))
from prepare import CANONICAL_SOURCES

SETTINGS = settings()
RESHADE = REPO / "external" / "reshade"
OUT = REPO / "build" / "local"
XWIN = Path(SETTINGS["ER_XWIN_DIR"])
MOD_DLL = Path(SETTINGS["ER_MOD_DIR"]) / "EldenRingRT.dll"

CSO_RESOURCES = {
    101: "copy_ps.cso",
    102: "fullscreen_vs.cso",
    103: "imgui_ps_3_0.cso",
    104: "imgui_ps_4_0.cso",
    107: "imgui_vs_3_0.cso",
    108: "imgui_vs_4_0.cso",
    111: "mipmap_cs_5_0.cso",
}

def write_if_changed(path: Path, data: bytes):
    """Keep the time stamp of unchanged files, so that ninja rebuilds only what depends on a change."""
    if not path.exists() or path.read_bytes() != data:
        path.write_bytes(data)

def extract_csos_from_pe(pe_path: Path, out_dir: Path):
    data = pe_path.read_bytes()
    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    nsects = struct.unpack_from("<H", data, pe_off + 6)[0]
    opt_sz = struct.unpack_from("<H", data, pe_off + 20)[0]
    sect_off = pe_off + 24 + opt_sz
    rsrc = None
    for i in range(nsects):
        off = sect_off + i * 40
        name = data[off:off+8].rstrip(b"\x00")
        vsize, vaddr, rsize, rptr = struct.unpack_from("<IIII", data, off + 8)
        if name == b".rsrc":
            rsrc = (vaddr, rptr, rsize)
            break
    assert rsrc, "No .rsrc section found"
    rvaddr, rrptr, _ = rsrc

    def read_dir(dir_off):
        nnamed, nid = struct.unpack_from("<HH", data, rrptr + dir_off + 12)
        entries = []
        p = rrptr + dir_off + 16
        for _ in range(nnamed + nid):
            eid, eoff = struct.unpack_from("<II", data, p)
            p += 8
            entries.append((eid, eoff))
        return entries

    # Type 10 = RT_RCDATA
    for tid, toff in read_dir(0):
        if tid == 10 and (toff & 0x80000000):
            for rid, roff in read_dir(toff & 0x7FFFFFFF):
                if rid in CSO_RESOURCES and (roff & 0x80000000):
                    langs = read_dir(roff & 0x7FFFFFFF)
                    _, doff = langs[0]
                    data_rva, data_sz = struct.unpack_from("<II", data, rrptr + doff)
                    file_off = rrptr + (data_rva - rvaddr)
                    write_if_changed(out_dir / CSO_RESOURCES[rid], data[file_off:file_off + data_sz])
    for name in CSO_RESOURCES.values():
        assert (out_dir / name).exists(), f"Failed to extract {name}"

def ensure_glad():
    target = RESHADE / "deps" / "glad" / "target" / "src" / "vulkan.c"
    if target.exists():
        return
    glad_dir = RESHADE / "deps" / "glad"
    khronos = RESHADE / "deps" / "khronos"
    copied = []
    for xml in khronos.glob("*.xml"):
        dst = glad_dir / xml.name
        shutil.copyfile(xml, dst)
        copied.append(dst)
    try:
        apis = "gl:compatibility=4.6,wgl=1.0,vulkan=1.4"
        exts = ",".join([
            "GL_ARB_texture_compression_bptc", "GL_EXT_texture", "GL_EXT_texture_compression_s3tc",
            "GL_EXT_texture_storage", "GL_EXT_memory_object", "GL_EXT_memory_object_win32",
            "GL_EXT_semaphore", "GL_EXT_semaphore_win32",
            "WGL_ARB_create_context", "WGL_ARB_create_context_profile", "WGL_ARB_framebuffer_sRGB",
            "WGL_ARB_multisample", "WGL_ARB_pbuffer", "WGL_ARB_pixel_format", "WGL_ARB_render_texture",
            "WGL_EXT_swap_control",
            "VK_EXT_conservative_rasterization", "VK_EXT_custom_border_color", "VK_EXT_debug_utils",
            "VK_EXT_descriptor_indexing", "VK_EXT_extended_dynamic_state", "VK_EXT_extended_dynamic_state2",
            "VK_EXT_extended_dynamic_state3", "VK_EXT_full_screen_exclusive", "VK_EXT_graphics_pipeline_library",
            "VK_EXT_host_image_copy", "VK_EXT_host_query_reset", "VK_EXT_index_type_uint8",
            "VK_EXT_load_store_op_none", "VK_EXT_mesh_shader", "VK_EXT_multi_draw", "VK_EXT_private_data",
            "VK_EXT_swapchain_colorspace", "VK_EXT_tooling_info", "VK_EXT_transform_feedback",
            "VK_KHR_acceleration_structure", "VK_KHR_bind_memory2", "VK_KHR_buffer_device_address",
            "VK_KHR_copy_commands2", "VK_KHR_create_renderpass2", "VK_KHR_dedicated_allocation",
            "VK_KHR_depth_stencil_resolve", "VK_KHR_descriptor_update_template", "VK_KHR_device_group",
            "VK_KHR_display_swapchain", "VK_KHR_draw_indirect_count", "VK_KHR_dynamic_rendering",
            "VK_KHR_external_memory_capabilities", "VK_KHR_external_memory_win32", "VK_KHR_external_semaphore_win32",
            "VK_KHR_format_feature_flags2", "VK_KHR_get_memory_requirements2", "VK_KHR_get_physical_device_properties2",
            "VK_KHR_image_format_list", "VK_KHR_incremental_present", "VK_KHR_maintenance4",
            "VK_KHR_maintenance5", "VK_KHR_maintenance9", "VK_KHR_pipeline_library", "VK_KHR_push_descriptor",
            "VK_KHR_ray_tracing_maintenance1", "VK_KHR_ray_tracing_pipeline", "VK_KHR_surface",
            "VK_KHR_swapchain", "VK_KHR_swapchain_mutable_format", "VK_KHR_synchronization2",
            "VK_KHR_timeline_semaphore", "VK_KHR_win32_surface",
        ])
        subprocess.run([
            sys.executable, "-m", "glad", "--out-path", "./target", "--quiet", "--reproducible",
            "--api", apis, "--extensions", exts, "c", "--mx"
        ], cwd=glad_dir, check=True)
    finally:
        for dst in copied:
            dst.unlink(missing_ok=True)

def ensure_version_h():
    vh = RESHADE / "res" / "version.h"
    if vh.exists():
        return
    vh.write_text(
        '#pragma once\n'
        '#define VERSION_FULL 6.8.0.1\n'
        '#define VERSION_MAJOR 6\n'
        '#define VERSION_MINOR 8\n'
        '#define VERSION_REVISION 0\n'
        '#define VERSION_BUILD 1\n'
        '#define VERSION_STRING_FILE "6.8.0.1"\n'
        '#define VERSION_STRING_PRODUCT "6.8.0 UNOFFICIAL"\n',
        encoding="ascii",
    )

def sync_canonical():
    for src, dst in CANONICAL_SOURCES:
        s = REPO / src
        d = RESHADE / dst
        d.parent.mkdir(parents=True, exist_ok=True)
        if not d.exists() or s.read_bytes() != d.read_bytes():
            shutil.copyfile(s, d)

def parse_sources(proj_rel: str):
    ns = {"m": "http://schemas.microsoft.com/developer/msbuild/2003"}
    proj_path = RESHADE / proj_rel
    root = ET.parse(proj_path).getroot()
    base = proj_path.parent
    result = []
    for cl in root.findall(".//m:ClCompile", ns):
        inc = cl.attrib.get("Include")
        if not inc:
            continue
        # Check if excluded from Release|x64
        excluded = False
        for ch in cl:
            tag = ch.tag.split("}")[-1]
            cond = ch.attrib.get("Condition", "")
            if tag == "ExcludedFromBuild" and ch.text and ch.text.strip().lower() == "true":
                if not cond or ("Release" in cond and "x64" in cond and "App" not in cond and "Signed" not in cond):
                    excluded = True
        if excluded:
            continue
        extra_defs = []
        extra_opts = []
        std = None
        fi = []
        for ch in cl:
            tag = ch.tag.split("}")[-1]
            cond = ch.attrib.get("Condition", "")
            if cond and ("Debug" in cond or "Win32" in cond or "App" in cond or "Signed" in cond or "v141" in cond or "v142" in cond):
                continue
            txt = (ch.text or "").strip()
            if tag == "PreprocessorDefinitions":
                for d in txt.split(";"):
                    if d and not d.startswith("%("):
                        extra_defs.append(d)
            elif tag == "LanguageStandard":
                std = txt
            elif tag == "ForcedIncludeFiles":
                for f in txt.split(";"):
                    if f and not f.startswith("%("):
                        fi.append(f)
            elif tag == "AdditionalOptions":
                for o in txt.split():
                    if o and not o.startswith("%("):
                        extra_opts.append(o)
        src_path = (base / inc.replace("\\", "/")).resolve()
        result.append((src_path, extra_defs, std, fi, extra_opts))
    return result

def ensure_vfs_overlay() -> Path:
    vfs = OUT / "xwin-vfs.yaml"
    roots = []
    for base in (XWIN / "crt/include", XWIN / "sdk/include/ucrt", XWIN / "sdk/include/um", XWIN / "sdk/include/shared", XWIN / "sdk/include/winrt", XWIN / "sdk/include/cppwinrt"):
        def walk_dir(d: Path):
            entries = []
            for p in sorted(d.iterdir()):
                if p.is_dir():
                    entries.append({"name": p.name, "type": "directory", "contents": walk_dir(p)})
                else:
                    entries.append({"name": p.name, "type": "file", "external-contents": str(p)})
            return entries
        roots.append({"name": str(base), "type": "directory", "contents": walk_dir(base)})
    write_if_changed(vfs, json.dumps({"version": 0, "case-sensitive": False, "roots": roots}).encode())
    return vfs

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--install", action="store_true", help="Copy built EldenRingRT.dll to ER_MOD_DIR")
    ap.add_argument("--tests", action="store_true", help="Also build native_batch_test.exe and runtime_load_test.exe")
    ap.add_argument("--jobs", type=int, help="Parallel compiler jobs (default: ninja's choice)")
    ap.add_argument("--reference-dll", type=Path, default=MOD_DLL,
                    help="Released or CI-built EldenRingRT.dll to take ReShade's compiled shaders from (default: the one in ER_MOD_DIR)")
    args = ap.parse_args()
    if not (RESHADE / "source").is_dir():
        raise SystemExit("external/reshade is missing. Run scripts/prepare.py first.")
    if not (XWIN / "sdk").is_dir():
        raise SystemExit(f"No Windows SDK in {XWIN}. Unpack one with xwin and set ER_XWIN_DIR.")
    if not args.reference_dll.is_file():
        raise SystemExit(f"Reference DLL not found: {args.reference_dll}. Pass --reference-dll with one from a release ZIP.")

    OUT.mkdir(parents=True, exist_ok=True)
    sync_canonical()
    ensure_glad()
    ensure_version_h()
    vfs = ensure_vfs_overlay()

    extract_csos_from_pe(args.reference_dll, RESHADE / "res" / "shaders")

    imsvc = [
        XWIN / "crt/include",
        XWIN / "sdk/include/ucrt",
        XWIN / "sdk/include/um",
        XWIN / "sdk/include/shared",
        XWIN / "sdk/include/winrt",
        XWIN / "sdk/include/cppwinrt",
    ]
    libpaths = [
        XWIN / "crt/lib/x86_64",
        XWIN / "sdk/lib/ucrt/x86_64",
        XWIN / "sdk/lib/um/x86_64",
    ]
    common_inc = [
        RESHADE / "res",
        RESHADE / "source",
        RESHADE / "include",
        RESHADE / "deps/d3d12/include/directx",
        RESHADE / "deps/d3d911on12/include",
        RESHADE / "deps/d3d12on7/include",
        RESHADE / "deps/imgui",
        RESHADE / "deps/minhook/include",
        RESHADE / "deps/openvr/headers",
        RESHADE / "deps/openvr/src",
        RESHADE / "deps/openxr/include",
        RESHADE / "deps/openxr/src",
        RESHADE / "deps/spirv/include/spirv/unified1",
        RESHADE / "deps/vma/include",
        RESHADE / "deps/fpng/src",
        RESHADE / "deps/glad/target/include",
        RESHADE / "deps/jxl_simple_lossless",
        RESHADE / "deps/stb",
        RESHADE / "deps/stb_image",
        RESHADE / "deps/utfcpp/source",
    ]

    common_defs = [
        "WIN32_LEAN_AND_MEAN", "NOGDICAPMASKS", "NOMENUS", "NOICONS", "NOKEYSTATES", "NOSYSCOMMANDS",
        "NORASTEROPS", "NOATOM", "NOCOLOR", "NODRAWTEXT", "NOMEMMGR", "NOMETAFILE", "NOMINMAX",
        "NOOPENFILE", "NOSCROLL", "NOSERVICE", "NOSOUND", "NOTEXTMETRIC", "NOCOMM", "NOKANJI",
        "NOHELP", "NOPROFILER", "NODEFERWINDOWPOS", "NOMCX",
        "ImTextureID=ImU64", 'IMGUI_USER_CONFIG=\\"../imgui_config.hpp\\"',
        "IMGUI_DEFINE_MATH_OPERATORS", "IMGUI_DISABLE_OBSOLETE_FUNCTIONS",
        "IMGUI_DISABLE_FILE_FUNCTIONS", "IMGUI_DISABLE_WIN32_DEFAULT_IME_FUNCTIONS",
        "OPENVR_BUILD_STATIC", "OPENVR_NO_STL", "XR_USE_PLATFORM_WIN32",
        "VMA_STATIC_VULKAN_FUNCTIONS=0", "VMA_DYNAMIC_VULKAN_FUNCTIONS=0", "VMA_STATS_STRING_ENABLED=0",
        "FPNG_NO_STDIO", "VK_USE_PLATFORM_WIN32_KHR",
        "STBI_NO_STDIO", "STBI_WRITE_NO_STDIO", "_CRT_SECURE_NO_WARNINGS",
        "UTF_CPP_CPLUSPLUS=201703L",
        "UNICODE", "_UNICODE", "NDEBUG", "_SILENCE_ALL_CXX17_DEPRECATION_WARNINGS",
    ]

    # Project-specific extra defs
    proj_defs = {
        "ReShade.vcxproj": ["_GDI32_", "WINSOCK_API_LINKAGE=", "RESHADE_GUI", "RESHADE_API_LIBRARY_EXPORT", "RESHADE_ADDON=2", "RESHADE_LOCALIZATION", "_HAS_EXCEPTIONS=0"],
        "ReShadeFX.vcxproj": ["_HAS_EXCEPTIONS=0"],
        "deps/fpng.vcxproj": ["_HAS_EXCEPTIONS=0"],
        "deps/glad.vcxproj": ["_GDI32_"],
        "deps/ImGui.vcxproj": ["IMGUI_DISABLE_DEMO_WINDOWS", "IMGUI_DISABLE_DEBUG_TOOLS", "IMGUI_DEBUG_PRINTF=((void)0)"],
        "deps/jxl_simple_lossless.vcxproj": ["_HAS_EXCEPTIONS=0", "main=simple_lossless"],
        "deps/MinHook.vcxproj": [],
        "deps/stb.vcxproj": [],
    }

    base_flags = (
        f"clang-cl -m64 --target=x86_64-pc-windows-msvc -msse4.2 -mf16c -mpclmul -Xclang -ivfsoverlay -Xclang {vfs} "
        "/nologo /showIncludes:user /c /O2 /MT /GF /Gy /Gw /GR- "
        "-Wno-everything "
        + " ".join(f"-imsvc {p}" for p in imsvc) + " "
        + " ".join(f"-I{p}" for p in common_inc) + " "
        + " ".join(f'/D{d}' for d in common_defs)
    )

    lines = [
        "ninja_required_version = 1.5",
        "",
        "rule cc",
        f"  command = {base_flags} $extra /Fo$out $in",
        "  deps = msvc",
        "  description = CC $out",
        "",
        "rule rc",
        f"  command = sh -c 'cd {RESHADE}/res && sed \"s|\\\\\\\\|/|g\" resource.rc > {OUT}/resource_posix.rc && llvm-rc /C 65001 /DRESHADE_LOCALIZATION /I{RESHADE}/res /I{XWIN}/sdk/include/um /I{XWIN}/sdk/include/shared /I{XWIN}/sdk/include/ucrt /FO {OUT}/$out {OUT}/resource_posix.rc'",
        "  description = RC $out",
        "",
        "rule link_dll",
        "  command = lld-link /nologo /DLL /OPT:REF /OPT:ICF /LTCG:OFF /MACHINE:X64 "
        + " ".join(f"/LIBPATH:{p}" for p in libpaths)
        + f" /DEF:{RESHADE}/res/exports.def /OUT:$out @$out.rsp "
        "kernel32.lib user32.lib gdi32.lib advapi32.lib shell32.lib ole32.lib oleaut32.lib uuid.lib comdlg32.lib "
        "d3dcompiler.lib dxguid.lib shlwapi.lib version.lib wininet.lib winmm.lib ws2_32.lib xinput9_1_0.lib",
        "  rspfile = $out.rsp",
        "  rspfile_content = $in",
        "  description = LINK $out",
        "",
    ]

    objs = []
    seen_objs = set()
    for proj, pdefs in proj_defs.items():
        for src_path, edefs, std, fi, eopts in parse_sources(proj):
            rel = src_path.relative_to(RESHADE)
            if rel.name == "dll_main_test_app.cpp":
                continue
            obj = Path("obj") / (str(rel).replace("/", "__").replace(".", "_") + ".obj")
            if str(obj) in seen_objs:
                continue
            seen_objs.add(str(obj))
            is_c = src_path.suffix.lower() == ".c"
            extra = []
            if not is_c:
                if std == "stdcpp20":
                    extra.append("/std:c++20")
                else:
                    extra.append("/std:c++17")
                if proj == "ReShade.vcxproj" and ("er_probe" in str(rel) or "er_batch" in str(rel)):
                    extra.append("/EHsc")
                    # er_probe uses std::filesystem/exceptions
                    pdefs_use = [d for d in pdefs if d != "_HAS_EXCEPTIONS=0"]
                else:
                    pdefs_use = pdefs
            else:
                pdefs_use = [d for d in pdefs if d != "_HAS_EXCEPTIONS=0"]
            for d in pdefs_use + edefs:
                extra.append(f"'/D{d}'" if ("(" in d or " " in d or '"' in d) else f"/D{d}")
            for f in fi:
                extra.append(f"/FI{f}")
            for o in eopts:
                extra.append(o)
            lines.append(f"build {obj}: cc {src_path}")
            lines.append(f"  extra = {' '.join(extra)}")
            objs.append(str(obj))

    # Small Clang-MSVC linkage compat shim (only for local clang-cl builds; never touches repo)
    compat_src = OUT / "clang_compat.cpp"
    write_if_changed(compat_src, (
        '#include <filesystem>\n'
        '#include <cstring>\n'
        '#include "lockfree_linear_map.hpp"\n'
        'namespace reshade::opengl { class device_context_impl; }\n'
        'namespace reshade::vulkan { class device_impl; }\n'
        'extern std::filesystem::path get_system_path();\n'
        'extern "C" std::filesystem::path get_system_path_c() asm("get_system_path");\n'
        'extern "C" std::filesystem::path get_system_path_c() { return get_system_path(); }\n'
        'namespace reshade::openvr {\n'
        '  reshade::opengl::device_context_impl *g_opengl_context = nullptr;\n'
        '  lockfree_linear_map<void *, reshade::vulkan::device_impl *, 8> g_vulkan_devices;\n'
        '}\n'
        'extern "C" void __movsb(unsigned char *dst, const unsigned char *src, size_t n) { std::memcpy(dst, src, n); }\n'
    ).encode())
    lines.append(f"build obj/clang_compat.obj: cc {compat_src}")
    lines.append("  extra = /std:c++17 /D_HAS_EXCEPTIONS=0")
    objs.append("obj/clang_compat.obj")

    # Resource file
    res_obj = "obj/resource.res"
    shaders = " ".join(f"{RESHADE}/res/shaders/{name}" for name in CSO_RESOURCES.values())
    lines.append(f"build {res_obj}: rc {RESHADE}/res/resource.rc | {shaders}")
    objs.append(res_obj)

    lines.append(f"build EldenRingRT.dll: link_dll {' '.join(objs)}")
    lines.append("default EldenRingRT.dll")

    (OUT / "obj").mkdir(parents=True, exist_ok=True)
    ninja_file = OUT / "build.ninja"
    new_content = "\n".join(lines) + "\n"
    if not ninja_file.exists() or ninja_file.read_text() != new_content:
        ninja_file.write_text(new_content)

    subprocess.run(["ninja", "-C", str(OUT), *(["-j", str(args.jobs)] if args.jobs else [])], check=True)
    dll = OUT / "EldenRingRT.dll"
    print(f"Built {dll} ({dll.stat().st_size:,} bytes)")

    if args.tests:
        common_test = [
            "clang-cl", "-m64", "--target=x86_64-pc-windows-msvc", "/nologo", "/std:c++20", "/EHsc", "/O2", "/MT",
            "-Wno-everything",
            *[x for p in imsvc for x in ("-imsvc", str(p))],
            "-fuse-ld=lld-link",
        ]
        link_tail = ["/link", *[f"/LIBPATH:{p}" for p in libpaths], "user32.lib", "d3d12.lib", "dxgi.lib"]
        subprocess.run([
            *common_test, "/DER_BATCH_STANDALONE", "/DNOMINMAX", "/DWIN32_LEAN_AND_MEAN",
            f"-I{REPO}/src/native", f"-I{REPO}/tests",
            str(REPO / "tests/native_batch_test.cpp"), str(REPO / "src/native/er_batch.cpp"),
            *link_tail, f"/OUT:{OUT}/native_batch_test.exe",
        ], check=True)
        subprocess.run([
            *common_test, str(REPO / "tests/runtime_load_test.cpp"),
            *link_tail, f"/OUT:{OUT}/runtime_load_test.exe",
        ], check=True)
        print("Built native_batch_test.exe and runtime_load_test.exe")

    if args.install:
        shutil.copyfile(dll, MOD_DLL)
        (MOD_DLL.parent / "manifest.json").unlink(missing_ok=True)  # describes the build this replaces
        print(f"Installed -> {MOD_DLL}")

if __name__ == "__main__":
    main()
