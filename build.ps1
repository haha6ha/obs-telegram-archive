# 编译程序，结果在 deps\build\Release。先运行一次 setup-deps.ps1
# Build the program into deps\build\Release. Run setup-deps.ps1 once first.
param([string]$Target = 'obs-archive')
$cmake = (Get-ChildItem "$PSScriptRoot\deps\downloads\tools" -Recurse -Filter cmake.exe | Select-Object -First 1).FullName
$env:TEMP = $env:TMP = "$PSScriptRoot\deps\tmp"
& $cmake -S $PSScriptRoot -B "$PSScriptRoot\deps\build" -A x64 `
    "-DCMAKE_TOOLCHAIN_FILE=$PSScriptRoot\deps\vcpkg\scripts\buildsystems\vcpkg.cmake" `
    "-DVCPKG_OVERLAY_TRIPLETS=$PSScriptRoot\triplets" `
    -DVCPKG_TARGET_TRIPLET=x64-windows-static-release
if ($LASTEXITCODE) { exit 1 }
& $cmake --build "$PSScriptRoot\deps\build" --config Release --target $Target
exit $LASTEXITCODE
