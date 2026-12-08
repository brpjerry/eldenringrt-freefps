// SPDX-License-Identifier: BSD-3-Clause
// Exercise real DLL loading and the built-in add-on using the software D3D12 adapter.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>
using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;
void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}
void check(HRESULT result, const char* operation) {
    if (FAILED(result)) throw std::runtime_error(std::string(operation) + " failed: " + std::to_string(static_cast<unsigned>(result)));
}
fs::path module_path(HMODULE module) {
    std::wstring path(32768, L'\0');
    const DWORD length = GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
    require(length && length < path.size(), "Cannot identify module path");
    path.resize(length);
    return path;
}
std::string read_text(const fs::path& path) {
    std::ifstream file(path);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}
// Bugs caught: 0, False positives: 0
int wmain(int argc, wchar_t** argv) {
    try {
        require(argc == 2, "Pass the absolute runtime DLL path");
        const fs::path runtime_path = fs::absolute(argv[1]);
        require(!fs::equivalent(runtime_path.parent_path(), module_path(nullptr).parent_path()),
                "Test host must live outside the package folder");
        require(!fs::exists(module_path(nullptr).parent_path() / "ReShade.ini"),
                "Host folder must not contain a ReShade config");
        SetEnvironmentVariableW(L"RESHADE_BASE_PATH_OVERRIDE", nullptr);
        SetEnvironmentVariableW(L"RESHADE_DISABLE_LOADING_CHECK", nullptr);
        SetEnvironmentVariableW(L"RESHADE_DISABLE_GRAPHICS_HOOK", nullptr);
        SetEnvironmentVariableW(L"RESHADE_DISABLE_LOGGING", nullptr);
        const HMODULE runtime = LoadLibraryW(runtime_path.c_str());
        require(runtime != nullptr, "Runtime DLL failed to load");
        for (const char* name : {"ERBatchTag", "ERBatchControl", "ERBatchBarrierOpt", "ERBatchCoalesce", "ERBatchAnimOverlap", "ERBatchCompactStatic", "ERBatchAsyncBlas", "ERBatchUavStats", "ERBatchStatus", "ERBatchTick", "ERBatchTrace"})
            require(GetProcAddress(runtime, name) != nullptr, "Missing native batching export");
        const auto base_path = reinterpret_cast<void(*)(char*, size_t*)>(GetProcAddress(runtime, "ReShadeGetBasePath"));
        require(base_path != nullptr, "Missing ReShade base-path API");
        size_t length = 0;
        base_path(nullptr, &length);
        require(length > 1 && length < 32768, "Invalid runtime base path");
        std::vector<char> base(length);
        base_path(base.data(), &length);
        require(fs::equivalent(fs::u8path(base.data()), runtime_path.parent_path()),
                "Runtime searched the host directory instead of its package directory");
        const auto config_value = reinterpret_cast<bool(*)(void*, void*, const char*, const char*, char*, size_t*)>(
            GetProcAddress(runtime, "ReShadeGetConfigValue"));
        require(config_value != nullptr, "Missing ReShade configuration API");
        char value[32] = {}; size_t value_size = sizeof(value);
        require(config_value(nullptr, nullptr, "GENERAL", "PerformanceMode", value, &value_size) && std::string(value) == "1",
                "ReShade.ini was not read from the package");

        ComPtr<IDXGIFactory4> factory;
        check(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "CreateDXGIFactory2");
        ComPtr<IDXGIAdapter> adapter;
        check(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)), "EnumWarpAdapter");
        ComPtr<ID3D12Device> device;
        check(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), "D3D12CreateDevice(WARP)");
        // The build places a placeholder RT-Pass-Probe.addon64 beside the runtime, as an old package would leave.
        require(GetModuleHandleW(L"RT-Pass-Probe.addon64") == nullptr, "A separate RT Pass Probe add-on was loaded");
        const std::string reshade_log = read_text(runtime_path.parent_path() / "ReShade.log");
        require(reshade_log.find("because RT Pass Probe is built into this runtime") != std::string::npos,
                "Leftover RT-Pass-Probe.addon64 was not skipped");
        const auto control = reinterpret_cast<unsigned(*)(unsigned)>(GetProcAddress(runtime, "ERBatchControl"));
        require(control(99) == 2, "Built-in add-on did not read BatchMode=2");
        // Bugs caught: 0, False positives: 0
        // Verify new optimization toggles load their validated defaults from RTVegetation.ini.
        auto check_export = [&](const char* sym, unsigned expected, const char* msg) {
            const auto fn = reinterpret_cast<unsigned(*)(unsigned)>(GetProcAddress(runtime, sym));
            require(fn != nullptr && fn(99) == expected, msg);
        };
        check_export("ERBatchBarrierOpt", 2, "Built-in add-on did not read BarrierOpt=2");
        check_export("ERBatchCoalesce", 1, "Built-in add-on did not read CoalesceSubmits=1");
        check_export("ERBatchAnimOverlap", 2, "Built-in add-on did not read AnimOverlap=2");
        check_export("ERBatchCompactStatic", 1, "Built-in add-on did not read CompactStaticBLAS=1");
        check_export("ERBatchAsyncBlas", 1, "Built-in add-on did not read AsyncBLAS=1");
        const std::string messages = read_text(runtime_path.parent_path() / "probe.log");
        require(messages.find("native bridge=1") != std::string::npos, "Built-in add-on did not report loading");
        require(messages.find("D3D12 device registered") != std::string::npos, "Built-in add-on did not receive the device callback");
        device.Reset(); adapter.Reset(); factory.Reset();
        require(FreeLibrary(runtime) != FALSE, "Runtime failed to unload");
        std::cout << "PASS: portable DLL base path, settings, all bridge exports, built-in add-on, leftover add-on skipped and WARP device callback.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << "\n";
        return 1;
    }
}
