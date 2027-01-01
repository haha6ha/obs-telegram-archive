# 下载并编译依赖库（FFmpeg、TDLib）到 deps 文件夹，只需运行一次
# Download and build the dependencies (FFmpeg, TDLib) into .\deps. Run once.
$ErrorActionPreference = 'Stop'
$commit = 'e9adee4ffe1961b5fcb1376b7c330f996067612b'  # vcpkg version this project was built with
$deps = "$PSScriptRoot\deps"
foreach ($dir in 'downloads', 'cache', 'tmp') { New-Item -ItemType Directory -Force "$deps\$dir" | Out-Null }

if (-not (Test-Path "$deps\vcpkg\.git")) {
    git init -q "$deps\vcpkg"
    git -C "$deps\vcpkg" fetch --depth 1 https://github.com/microsoft/vcpkg.git $commit
    git -C "$deps\vcpkg" checkout -q FETCH_HEAD
    if ($LASTEXITCODE) { throw 'Could not download vcpkg' }
}

# FFmpeg 不能在带空格的路径里编译，所以临时把 deps 映射成一个盘符
# FFmpeg cannot be built in a path with spaces, so map deps to a drive letter for now
$used = (Get-PSDrive -PSProvider FileSystem).Name
$drive = [string]('V', 'W', 'X', 'Y', 'T', 'S' | Where-Object { $_ -notin $used } | Select-Object -First 1) + ':'
subst $drive $deps
try {
    $env:VCPKG_ROOT = "$drive\vcpkg"
    $env:VCPKG_DOWNLOADS = "$drive\downloads"
    $env:VCPKG_DEFAULT_BINARY_CACHE = "$drive\cache"
    $env:TEMP = $env:TMP = "$drive\tmp"
    if (-not (Test-Path "$drive\vcpkg\vcpkg.exe")) { & "$drive\vcpkg\bootstrap-vcpkg.bat" -disableMetrics }
    & "$drive\vcpkg\vcpkg.exe" install 'ffmpeg[core,avcodec,avformat,swscale,network]' tdlib `
        --triplet x64-windows-static-release --host-triplet x64-windows-static-release `
        "--overlay-triplets=$PSScriptRoot\triplets" --clean-after-build --disable-metrics
    if ($LASTEXITCODE) { throw 'Could not build the dependencies' }
} finally {
    subst $drive /D
}
