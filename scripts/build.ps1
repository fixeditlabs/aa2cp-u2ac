param(
    [string]$ToolsDir = ""
)
$ErrorActionPreference = "Stop"
$proj = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
if (-not $ToolsDir) { $ToolsDir = Join-Path $proj "tools" }
New-Item -ItemType Directory -Force -Path $ToolsDir | Out-Null

# 1. Locate Zig (PATH or ToolsDir)
$zig = (Get-Command zig -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Source -First 1)
if (-not $zig) {
    $zig = (Get-ChildItem -Path $ToolsDir -Recurse -Filter "zig.exe" -ErrorAction SilentlyContinue | Select-Object -First 1).FullName
}
if (-not $zig) {
    throw "Zig 0.13.0 not found in PATH or $ToolsDir. Download from https://ziglang.org/download/ and add to PATH or unpack into tools/."
}

# 2. Fetch mbedTLS 2.28.9 + apply UTCTime patch if missing
$mbDir = Join-Path $ToolsDir "mbedtls"
if (-not (Test-Path "$mbDir\library\x509.c")) {
    Write-Host "Cloning mbedTLS v2.28.9 into $mbDir..."
    & git clone --depth 1 --branch v2.28.9 https://github.com/Mbed-TLS/mbedtls.git $mbDir
    if ($LASTEXITCODE -ne 0) { throw "Failed to clone mbedTLS" }
    Push-Location $mbDir
    & git apply (Join-Path $proj "patches\mbedtls-utctime.patch")
    if ($LASTEXITCODE -ne 0) { Pop-Location; throw "Failed to apply mbedtls-utctime.patch" }
    Pop-Location
}

# 3. Fetch fdk-aac 2.0.3 (for local user compilation only; NOT redistributed)
$fdkDir = Join-Path $ToolsDir "fdk-aac"
if (-not (Test-Path "$fdkDir\libAACenc\src")) {
    Write-Host "Cloning fdk-aac v2.0.3 into $fdkDir (local build only)..."
    & git clone --depth 1 --branch v2.0.3 https://github.com/mstorsjo/fdk-aac.git $fdkDir
    if ($LASTEXITCODE -ne 0) { throw "Failed to clone fdk-aac" }
}

$outDir = Join-Path $proj "build"
$fdkLib = Join-Path $outDir "libfdk_full.a"
New-Item -ItemType Directory -Force -Path "$outDir\fdk_obj" | Out-Null
$outBin = Join-Path $outDir "aa2cp-u2ac"

# 4. Build fdk-aac static library (cached per .o)
if (-not (Test-Path $fdkLib)) {
    Write-Host "Building libfdk_full.a (arm-linux-musleabi)..."
    $fdkSubdirs = @(
        "libAACenc\src", "libAACdec\src",
        "libFDK\src",
        "libMpegTPEnc\src", "libMpegTPDec\src",
        "libSBRenc\src", "libSBRdec\src",
        "libSACenc\src", "libSACdec\src",
        "libArithCoding\src", "libDRCdec\src",
        "libSYS\src", "libPCMutils\src"
    )
    $fdkIncs = @(
        "-I$fdkDir\libAACenc\include", "-I$fdkDir\libAACdec\include",
        "-I$fdkDir\libFDK\include",
        "-I$fdkDir\libMpegTPEnc\include", "-I$fdkDir\libMpegTPDec\include",
        "-I$fdkDir\libSBRenc\include", "-I$fdkDir\libSBRdec\include",
        "-I$fdkDir\libSACenc\include", "-I$fdkDir\libSACdec\include",
        "-I$fdkDir\libArithCoding\include", "-I$fdkDir\libDRCdec\include",
        "-I$fdkDir\libSYS\include", "-I$fdkDir\libPCMutils\include"
    )
    $objs = @()
    foreach ($sd in $fdkSubdirs) {
        foreach ($src in (Get-ChildItem (Join-Path $fdkDir $sd) -Filter "*.cpp" | Select-Object -ExpandProperty FullName)) {
            $name = [System.IO.Path]::GetFileNameWithoutExtension($src)
            $parent = Split-Path (Split-Path $src -Parent) -Leaf
            $obj = Join-Path "$outDir\fdk_obj" "${parent}_${name}.o"
            $objs += $obj
            if (-not (Test-Path $obj)) {
                & $zig c++ -target arm-linux-musleabi -mcpu=cortex_a7 -Os -fno-exceptions -fno-rtti `
                    -ffunction-sections -fdata-sections -Wno-narrowing -Wno-unused-value -Wno-deprecated-declarations `
                    @fdkIncs -c $src -o $obj
                if ($LASTEXITCODE -ne 0) { throw "Failed compiling $src" }
            }
        }
    }
    & $zig ar rcs $fdkLib @objs
    if ($LASTEXITCODE -ne 0) { throw "ar failed" }
}

# 5. Compile and link aa2cp-u2ac
$carplayCore = @(
    "cp_aac_fdk.c", "cp_audio.c", "cp_crypto.c", "cp_frame.c",
    "cp_pair.c", "cp_plist.c", "cp_rtsp.c", "cp_screen.c",
    "cp_session.c", "cp_srp.c", "cp_tlv.c",
    "third_party/monocypher/monocypher.c",
    "third_party/monocypher/monocypher-ed25519.c"
) | ForEach-Object { Join-Path "$proj\carplay" $_ }

$libtommath = Get-ChildItem "$proj\carplay\third_party\libtommath" -Filter "*.c" | Select-Object -ExpandProperty FullName
$mbedtls = Get-ChildItem "$mbDir\library" -Filter "*.c" | Select-Object -ExpandProperty FullName
$appSrcs = @(
    "$proj\src\iap2_link.c",
    "$proj\src\aap_tls.c",
    "$proj\src\aap_hu.c",
    "$proj\src\bt_hfp_dbus.c",
    "$proj\src\bt_rfcomm.c",
    "$proj\src\hid_touch.c",
    "$proj\src\main_aa2cp.c"
)

$allSrcs = @() + $carplayCore + $libtommath + $mbedtls + $appSrcs
$flags = @(
    "c++", "-target", "arm-linux-musleabi", "-mcpu=cortex_a7", "-static", "-Os",
    "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections", "-Wl,-s",
    "-x", "c", "-Wall", "-Wno-unused-function", "-Wno-unused-parameter", "-Wno-unused-result",
    "-D_GNU_SOURCE",
    "-I$proj\carplay", "-I$proj\carplay\third_party\libtommath", "-I$proj\carplay\third_party\monocypher",
    "-I$mbDir\include", "-I$fdkDir\libAACenc\include", "-I$fdkDir\libAACdec\include", "-I$fdkDir\libSYS\include",
    "-I$proj\src", "-o", $outBin
) + $allSrcs + @("-x", "none", $fdkLib, "-lpthread", "-lm")

Write-Host "Linking $outBin ($($allSrcs.Count) C files + libfdk_full.a)..."
& $zig @flags
if ($LASTEXITCODE -ne 0) { throw "Build failed with exit code $LASTEXITCODE" }
Get-Item $outBin | Select-Object FullName, Length
