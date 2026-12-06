# SPDX-License-Identifier: BSD-3-Clause
param(
    [ValidateSet('All','Native','Test')][string]$Target='All',
    [switch]$RunGpuTests,
    [string]$SdkVersion='10.0.26100.0',
    [ValidateRange(1,32)][int]$Jobs=1
)
$ErrorActionPreference='Stop'
$repo=(Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..')).Path
$vswhere=Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if(!(Test-Path -LiteralPath $vswhere)){throw 'Install Visual Studio 2022 or Build Tools with Desktop development with C++.'}
$vsInstall=& $vswhere -latest -products '*' -version '[17.0,18.0)' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if(!$vsInstall){throw 'VS 2022 with the x64 C++ toolchain was not found.'}
& (Join-Path $vsInstall 'Common7\Tools\Launch-VsDevShell.ps1') -VsInstallationPath $vsInstall -Arch amd64 -HostArch amd64 -SkipAutomaticLocation
$cl=(Get-Command cl.exe -ErrorAction Stop).Source
$msbuild=Join-Path $vsInstall 'MSBuild\Current\Bin\MSBuild.exe'
$build=Join-Path $repo 'build'
$bin=Join-Path $build 'bin'
$tests=Join-Path $build 'tests'
$null=New-Item -ItemType Directory -Force -Path $bin,$tests
$upstream=Join-Path $repo 'external\reshade'
function Invoke-Logged([string]$Executable,[string[]]$Arguments,[string]$Log) {
    & $Executable @Arguments *> $Log
    if($LASTEXITCODE -ne 0){
        Get-Content -LiteralPath $Log -Tail 50
        throw "Build/test command failed. See $Log"
    }
}
if($Target -in 'All','Native'){
    if(!(Test-Path -LiteralPath (Join-Path $upstream 'source\d3d12\er_batch.cpp'))){throw 'Run python scripts/prepare.py first.'}
    # Keep in sync with CANONICAL_SOURCES in scripts/prepare.py.
    $canonical=@('er_batch.cpp','er_batch.hpp','er_scratch_policy.hpp' | ForEach-Object {@("src\native\$_","source\d3d12\$_")}) +
        @('rt_pass_probe.cpp','gpu_profiler.cpp','gpu_profiler.hpp','vegetation_policy.hpp','d3d12_util.hpp' | ForEach-Object {@("src\addon\$_","source\er_probe\$_")})
    for($i=0;$i -lt $canonical.Count;$i+=2){
        $copy=Join-Path $upstream $canonical[$i+1]
        if(!(Test-Path -LiteralPath $copy) -or (Get-FileHash -LiteralPath (Join-Path $repo $canonical[$i])).Hash -ne (Get-FileHash -LiteralPath $copy).Hash){
            throw 'Runtime source copy is stale. Rerun scripts/prepare.py.'
        }
    }
}
if($Target -in 'All','Native'){
    $pythonDir=Join-Path $repo '.venv\Scripts'
    if(!(Test-Path -LiteralPath (Join-Path $pythonDir 'python.exe'))){throw 'Create .venv and install requirements-build.txt first.'}
    $savedPath=$env:PATH
    $env:PATH=$pythonDir+';'+$env:PATH
    Push-Location $upstream
    try {
        Invoke-Logged $msbuild @('ReShade.vcxproj','/m:1','/nr:false',"/p:CL_MPCount=$Jobs",
            '/p:Configuration=Release','/p:Platform=x64','/p:PlatformToolset=v143',
            "/p:WindowsTargetPlatformVersion=$SdkVersion",'/p:GladReproducible=true',
            "/p:SolutionDir=$upstream\",'/verbosity:minimal') (Join-Path $build 'native-build.log')
        Copy-Item -LiteralPath (Join-Path $upstream 'bin\x64\Release\ReShade64.dll') -Destination (Join-Path $bin 'EldenRingRT.dll')
    } finally {Pop-Location; $env:PATH=$savedPath}
}
if($Target -in 'All','Test'){
    Push-Location $tests
    try {
        Invoke-Logged $cl @('/nologo','/std:c++20','/EHsc','/W4','/MT','/O2',
            '/DER_BATCH_STANDALONE','/DNOMINMAX','/DWIN32_LEAN_AND_MEAN',
            "/I$repo\src\native","/I$repo\tests",
            (Join-Path $repo 'tests\native_batch_test.cpp'),
            (Join-Path $repo 'src\native\er_batch.cpp'),'/Fenative_batch_test.exe',
            '/link','user32.lib','d3d12.lib','dxgi.lib') (Join-Path $build 'test-build.log')
        Invoke-Logged $cl @('/nologo','/std:c++20','/EHsc','/W4','/MT','/O2',
            "/I$repo\src\addon",(Join-Path $repo 'tests\vegetation_policy_test.cpp'),
            '/Fevegetation_policy_test.exe') (Join-Path $build 'policy-build.log')
        Invoke-Logged (Join-Path $tests 'vegetation_policy_test.exe') @() (Join-Path $build 'policy-test-results.txt')
        Get-Content -LiteralPath (Join-Path $build 'policy-test-results.txt')
        Invoke-Logged $cl @('/nologo','/std:c++20','/EHsc','/W4','/MT','/O2',
            "/I$repo\src\native",(Join-Path $repo 'tests\scratch_policy_test.cpp'),
            '/Fescratch_policy_test.exe') (Join-Path $build 'scratch-policy-build.log')
        Invoke-Logged (Join-Path $tests 'scratch_policy_test.exe') @() (Join-Path $build 'scratch-policy-test-results.txt')
        Get-Content -LiteralPath (Join-Path $build 'scratch-policy-test-results.txt')
        Invoke-Logged $cl @('/nologo','/std:c++20','/EHsc','/W4','/MT','/O2',
            (Join-Path $repo 'tests\runtime_load_test.cpp'),'/Feruntime_load_test.exe',
            '/link','user32.lib','d3d12.lib','dxgi.lib') (Join-Path $build 'runtime-load-build.log')
        if($RunGpuTests){
            Invoke-Logged (Join-Path $tests 'native_batch_test.exe') @() (Join-Path $build 'gpu-test-results.txt')
            Get-Content -LiteralPath (Join-Path $build 'gpu-test-results.txt')
        }
    } finally {Pop-Location}
}
if($Target -eq 'All'){
    $smoke=Join-Path $build 'runtime-load-smoke'
    $null=New-Item -ItemType Directory -Force -Path $smoke
    Copy-Item -LiteralPath (Join-Path $bin 'EldenRingRT.dll') -Destination (Join-Path $smoke 'EldenRingRT.dll')
    # A leftover add-on from an older package must be skipped, not loaded beside the built-in copy.
    Set-Content -LiteralPath (Join-Path $smoke 'RT-Pass-Probe.addon64') -Value 'stale add-on placeholder' -Encoding ASCII
    foreach($name in @('ReShade.ini','RTVegetation.ini')){
        Copy-Item -LiteralPath (Join-Path $repo ('package\'+$name)) -Destination (Join-Path $smoke $name)
    }
    Invoke-Logged (Join-Path $tests 'runtime_load_test.exe') @((Join-Path $smoke 'EldenRingRT.dll')) (Join-Path $build 'runtime-load-test-results.txt')
    Get-Content -LiteralPath (Join-Path $build 'runtime-load-test-results.txt')
}
$sourceCommit=(& git -C $repo rev-parse HEAD).Trim()
if($LASTEXITCODE -ne 0){throw 'Cannot identify source commit.'}
[ordered]@{
    source_commit=$sourceCommit
    target=$Target
    visual_studio_version=(& $vswhere -latest -products '*' -version '[17.0,18.0)' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationVersion)
    msvc_toolset=$env:VCToolsVersion
    native_sdk=$SdkVersion
    compiler_workers=$Jobs
    cpu_policy_test_run=($Target -in 'All','Test')
    runtime_load_test_run=($Target -eq 'All')
    gpu_test_run=([bool]$RunGpuTests -and $Target -in 'All','Test')
} | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $build 'build-info.json') -Encoding UTF8
Write-Output "Built $Target. Outputs are under build/. No game files were changed."
