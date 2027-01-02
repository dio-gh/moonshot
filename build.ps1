# Builds the Moonshot player, build\Moonshot.exe, with Clang on Windows.
#
# Requirements: PowerShell, Git, Go (to build the Wuffs code generator) and
# LLVM/Clang (clang, clang++, llvm-rc) targeting the Windows SDK.
#
# The Wuffs compiler and base library come from google/wuffs at the commit
# pinned below. The first build clones it into third_party\wuffs.
param(
    [string] $OutputDirectory = (Join-Path $PSScriptRoot 'build'),
    [string] $WuffsDirectory = (Join-Path $PSScriptRoot 'third_party\wuffs')
)

$ErrorActionPreference = 'Stop'
$WuffsRepository = 'https://github.com/google/wuffs.git'
$WuffsCommit = '1580465ff7ccf53d93b80b363f02b5425df48fad'

if ([Environment]::OSVersion.Platform -ne [PlatformID]::Win32NT) { throw 'Moonshot builds on Windows only.' }
$out = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutputDirectory)
$wuffs = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($WuffsDirectory)
$null = New-Item -ItemType Directory -Force -Path $out
$utf8 = [Text.UTF8Encoding]::new($false)

function Invoke-Checked([string] $What, [scriptblock] $Command) {
    & $Command
    if ($LASTEXITCODE -ne 0) { throw "$What failed with exit code $LASTEXITCODE." }
}

# Fetch the pinned Wuffs commit.
if (-not (Test-Path -LiteralPath (Join-Path $wuffs 'wuffs-root-directory.txt'))) {
    $null = New-Item -ItemType Directory -Force -Path $wuffs
    Invoke-Checked 'git init' { git -C $wuffs init --quiet }
    Invoke-Checked 'git remote add' { git -C $wuffs remote add origin $WuffsRepository }
    Invoke-Checked 'Fetching Wuffs' { git -C $wuffs fetch --quiet --depth 1 origin $WuffsCommit }
    Invoke-Checked 'Checking out Wuffs' { git -C $wuffs -c advice.detachedHead=false checkout --quiet FETCH_HEAD }
}
$head = (git -C $wuffs rev-parse HEAD).Trim()
if ($head -ne $WuffsCommit) { throw "$wuffs is at $head, not the pinned Wuffs commit $WuffsCommit." }

$generator = Join-Path $out 'wuffs-c.exe'
$tool = Join-Path $out 'wuffs.exe'

# Runs wuffs-c and saves its stdout as UTF-8, independent of the console code page.
function Write-Generated([string] $Name, [string] $Package, [string[]] $Sources) {
    $info = [Diagnostics.ProcessStartInfo]::new($generator)
    $info.Arguments = (@('gen', '-package_name', $Package) + $Sources | ForEach-Object { '"' + $_ + '"' }) -join ' '
    $info.WorkingDirectory = (Get-Location).Path
    $info.UseShellExecute = $false
    $info.RedirectStandardOutput = $true
    $info.StandardOutputEncoding = $utf8
    $process = [Diagnostics.Process]::Start($info)
    $text = $process.StandardOutput.ReadToEnd()
    $process.WaitForExit()
    if ($process.ExitCode -ne 0) { throw "Generating Wuffs $Package C failed with exit code $($process.ExitCode)." }
    [IO.File]::WriteAllText((Join-Path $out $Name), $text, $utf8)
}

function Get-WuffsSources([string] $Directory, [scriptblock] $Filter = { $true }) {
    $sources = @(Get-ChildItem -LiteralPath (Join-Path $PSScriptRoot $Directory) -Filter '*.wuffs' -File |
        Where-Object $Filter | Sort-Object Name | ForEach-Object FullName)
    if (-not $sources) { throw "No Wuffs sources were found in $Directory." }
    $sources
}

$previousGoCache = $env:GOCACHE
$previousPath = $env:PATH
if (-not $env:GOCACHE) { $env:GOCACHE = Join-Path $out 'go-cache' }
Push-Location -LiteralPath $wuffs
try {
    Invoke-Checked 'Building wuffs-c' { go build -buildvcs=false -o $generator ./cmd/wuffs-c }
    Invoke-Checked 'Building wuffs' { go build -buildvcs=false -o $tool ./cmd/wuffs }

    Write-Generated 'wuffs-base.c' 'base' @()
    Write-Generated 'wuffs-ebml.c' 'ebml' @((Join-Path $PSScriptRoot 'ebml\decoder.wuffs'), (Join-Path $PSScriptRoot 'ebml\block.wuffs'), (Join-Path $PSScriptRoot 'ebml\chapters.wuffs'))
    Write-Generated 'wuffs-lzo1x.c' 'lzo1x' @(Join-Path $PSScriptRoot 'ebml\lzo1x.wuffs')

    # Opus: the native decoder's packages, without the RFC-only CELT variants.
    $opusCore = @('decoder', 'opus-loss', 'opus-fec', 'head', 'multistream', 'multistream-projection', 'packet', 'range') |
        ForEach-Object { "$_.wuffs" }
    Write-Generated 'wuffs-opus-native.c' 'opus' (Get-WuffsSources 'opus' {
        ($_.Name -in $opusCore) -or ($_.Name -like 'silk-*.wuffs') -or
        (($_.Name -like 'celt-*.wuffs') -and ($_.Name -notlike 'celt-rfc-*.wuffs')) })

    $vp9First = @('bool-reader.wuffs', 'headers.wuffs', 'tile.wuffs')
    Write-Generated 'wuffs-vp9first.c' 'vp9first' (@($vp9First | ForEach-Object { Join-Path $PSScriptRoot "vp9\$_" }) +
        (Get-WuffsSources 'vp9' { $_.Name -match '^(lossy|sequence)-.*\.wuffs$' }))
    Write-Generated 'wuffs-av1.c' 'av1' (Get-WuffsSources 'av1')
    foreach ($package in @('delivery', 'av2', 'aac', 'aacframe', 'mp4', 'h264', 'hevc', 'flac', 'mp3', 'ac3', 'subtitle', 'truehd', 'vorbis', 'adpcm', 'alac', 'ogg', 'hdr', 'sniff',
                           'avi', 'mpeg4', 'mpeg2', 'mv8', 'jpeg', 'amr', 'amrwb', 'utvideo', 'wavetally', 'wave', 'asf', 'vc1', 'wma', 'bink', 'binka', 'ape', 'real', 'cook', 'vp6', 'ivf')) {
        if ($package -eq 'av2') {
            # AV2 is one package spread across several directories.
            $av2 = Join-Path $PSScriptRoot 'av2'
            $parts = @{}
            foreach ($part in Get-ChildItem -LiteralPath $av2 -Recurse -Filter '*.wuffs' -File) {
                $parts.Add($part.Name, $part.FullName)
            }
            if (!$parts.Count) { throw 'No AV2 Wuffs sources were found.' }
            [string[]] $names = @($parts.Keys)
            [Array]::Sort($names, [StringComparer]::Ordinal)
            $sources = @(foreach ($name in $names) { $parts[$name] })
        } elseif ($package -eq 'mv8') {
            $sources = Get-WuffsSources 'vp8'
        } elseif ($package -eq 'jpeg') {
            $sources = @(Get-ChildItem -LiteralPath (Join-Path $wuffs 'std\jpeg') -Filter '*.wuffs' -File |
                Sort-Object Name | ForEach-Object FullName) + @(Get-WuffsSources 'mjpeg')
        } else {
            $sources = @(Get-WuffsSources $package)
        }
        if ($package -eq 'mpeg2') { $sources += (Join-Path $PSScriptRoot 'mpeg4\dsp.wuffs') }
        # Vorbis shares the AAC package's wide_math.
        if ($package -eq 'vorbis') { $sources += (Join-Path $PSScriptRoot 'aac\wide.wuffs') }
        Write-Generated "wuffs-$package.c" $package $sources
    }
    Write-Generated 'wuffs-sha256.c' 'sha256' @(Join-Path $wuffs 'std\sha256\common_sha256.wuffs')

    # Matroska ContentCompression uses the Wuffs standard library's zlib and
    # bzip2 decoders. std/zlib depends on std/adler32 and std/deflate, which
    # "wuffs gen" resolves through the interface files it writes under gen/.
    # It runs in a private copy of those packages so the checkout stays clean.
    $root = Join-Path $out 'wuffs-content-root'
    if (Test-Path -LiteralPath $root) { Remove-Item -LiteralPath $root -Recurse -Force }
    $null = New-Item -ItemType Directory -Force -Path (Join-Path $root 'std')
    Copy-Item -LiteralPath (Join-Path $wuffs 'wuffs-root-directory.txt') -Destination $root
    $contentPackages = 'adler32', 'bzip2', 'deflate', 'zlib'
    foreach ($package in $contentPackages) {
        Copy-Item -LiteralPath (Join-Path $wuffs "std\$package") -Destination (Join-Path $root 'std') -Recurse
    }
    Set-Location -LiteralPath $root
    $env:PATH = $out + [IO.Path]::PathSeparator + $env:PATH
    Invoke-Checked 'Generating Wuffs std/zlib and std/bzip2' { $null = & $tool gen -langs c std/zlib std/bzip2 }
    foreach ($package in $contentPackages) {
        Copy-Item -LiteralPath (Join-Path $root "gen\c\wuffs-std-$package.c") -Destination $out -Force
    }
} finally {
    Pop-Location
    $env:PATH = $previousPath
    $env:GOCACHE = $previousGoCache
}

$vp9 = Join-Path $PSScriptRoot 'vp9'
$viewer = Join-Path $vp9 'viewer'
$av1 = Join-Path $PSScriptRoot 'av1'
$defines = @('MOONSHOT_TRACE', 'WUFFS_VIEWER_AV2', 'WUFFS_VIEWER_AV2_PARALLEL', 'MP4_INDEX_AV2', 'MP4_INDEX_ISO_TIMING',
    'WUFFS_VP9_VIEWER', 'WUFFS_VP9_VIEWER_NATIVE_AUDIO', 'WUFFS_VIEWER_WAVE', 'WUFFS_VIEWER_WAVE_FFT', 'OPUS_WEBM_SHARED_WUFFS', 'WUFFS_VIEWER_AV1',
    'WUFFS_VIEWER_MP4_AUDIO', 'WUFFS_VIEWER_MKV_AUDIO', 'WUFFS_VIEWER_FLAC_AUDIO', 'WUFFS_VIEWER_MP3_AUDIO',
    'WUFFS_VIEWER_AAC_AUDIO', 'WUFFS_VIEWER_OGG_AUDIO', 'WUFFS_VIEWER_MP4_VIDEO', 'WUFFS_VIEWER_IVF', 'WUFFS_VIEWER_AVC',
    'H264_HOST_SHARED_WUFFS', 'WUFFS_VIEWER_SUBTITLES', 'VIDEO_CONTENT_ENCODINGS', 'OPUS_WEBM_CONTENT_ENCODINGS', 'WUFFS_VIEWER_CLASSIC',
        'WUFFS_VIEWER_PS', 'WUFFS_VIEWER_UTVIDEO', 'WUFFS_VIEWER_WAVE_AUDIO', 'WUFFS_VIEWER_ASF',
        'WUFFS_VIEWER_TS', 'WUFFS_VIEWER_VC1', 'WUFFS_VIEWER_AC3_AUDIO', 'WUFFS_VIEWER_WMA', 'WUFFS_VIEWER_WMA_PRO', 'WUFFS_VIEWER_FLV', 'WUFFS_VIEWER_BINK', 'WUFFS_VIEWER_APE_AUDIO', 'WUFFS_VIEWER_REAL', 'WUFFS_VIEWER_COOK', 'WUFFS_VIEWER_RV20', 'WUFFS_VIEWER_VP6', 'WUFFS_VIEWER_AMR_AUDIO', 'WUFFS_VIEWER_AMR_WB')
$cOptions = @('-std=c99', '-O2', '-Wall', '-Wextra', '-isystem', $out, '-I', $viewer, '-I', $av1,
    '-I', $av2, '-I', (Join-Path $PSScriptRoot 'mp4'), '-I', (Join-Path $PSScriptRoot 'ebml')) +
    @($defines | ForEach-Object { "-D$_" })
$av1Sources = @('vp9/viewer/av1-play.c', 'av1/av1_frame_frontier.c', 'av1/av1_frame_decode_job.c')
$cSources = @('vp9/viewer/vp9viewer.c', 'vp9/viewer/av2-play.c', 'vp9/viewer/vp9window.c', 'vp9/viewer/file-picker.c', 'vp9/viewer/vp9diagnostics.c',
    'vp9/viewer/vp9display.c', 'vp9/viewer/vp9seek.c', 'vp9/viewer/video-play.c', 'vp9/viewer/av1-pixels.c',
    'vp9/viewer/chapter-play.c', 'ebml/matroska_chapters.c', 'ebml/matroska_resolver.c',
    'vp9/viewer/wave.c', 'vp9/viewer/wave-fft.c', 'vp9/viewer/audio-output.c', 'vp9/viewer/audio-speed.c', 'vp9/viewer/native-audio.c',
    'vp9/viewer/mp4-audio.c', 'mp4/mp4_index.c', 'vp9/viewer/mkv-audio.c', 'vp9/viewer/flac-audio.c',
    'vp9/viewer/mp3-audio.c', 'vp9/viewer/aac-audio.c', 'vp9/viewer/ogg-audio.c',
    'ebml/matroska_avc_aac.c', 'ebml/matroska_content.c', 'vp9/viewer/mp4-video.c',
    'ivf/ivf.c', 'ivf/i420.c', 'vp9/vp9sequence.c',
    'ebml/vp9extract.c', 'opus/native_opus.c', 'opus/opuswebm.c', 'vp9/viewer/avc-play.c', 'mp4/mp4_avc.c',
    'h264/h264_host.c', 'vp9/viewer/hdr-video.c', 'hevc/hevc_host.c', 'hevc/hevc_framing.c', 'vp9/viewer/subtitle-index.c', 'subtitle/subtitle_track.c',
    'classic/play.c', 'classic/iso.c', 'classic/mkv.c', 'classic/program.c',
    'avi/avi.c', 'vp9/viewer/avi-audio.c', 'vp9/viewer/wave-audio.c', 'utvideo/utvideo.c',
    'bink/bink.c', 'bink/bink_demux.c', 'bink/bink_audio.c', 'vp9/viewer/ape-audio.c', 'vp9/viewer/amr-audio.c',
    'classic/real.c', 'cook/cook_audio.c',
    'classic/flv.c', 'classic/asf.c', 'classic/transport.c', 'vc1/vc1.c', 'vp9/viewer/ac3-audio.c', 'vp9/viewer/wma-audio.c',
    'mpeg4/mpeg4.c', 'mpeg4/h263.c', 'mpeg2/mpeg2.c', 'vp8/vp8.c', 'vp6/vp6.c', 'mjpeg/mjpeg.c') + $av1Sources

$objects = @()
foreach ($source in $cSources) {
    $object = Join-Path $out "viewer-$([IO.Path]::GetFileNameWithoutExtension($source)).obj"
    # AV1, AV2, HEVC and MPEG video use intrinsics behind runtime dispatch. Never
    # raise the minimum instruction set for the whole viewer.
    $arch = @()
    if (($source -in $av1Sources) -or ($source -eq 'vp9/viewer/av2-play.c')) {
        $arch = @('-O3', '-include', (Join-Path $av1 'av1_arch.h'))
    }
    elseif ($source -in @('hevc/hevc_host.c', 'mpeg2/mpeg2.c', 'mpeg4/mpeg4.c')) { $arch = @('-O3') }
    Invoke-Checked "Compiling $source" { clang @cOptions @arch -c (Join-Path $PSScriptRoot $source) -o $object }
    $objects += $object
}
foreach ($source in @('vp9render', 'vp9desktop', 'subtitle-render')) {
    $object = Join-Path $out "viewer-$source.obj"
    Invoke-Checked "Compiling $source.cpp" {
        clang++ -std=c++17 -O2 -Wall -Wextra -DWUFFS_VIEWER_AV1 -DMOONSHOT_TRACE -c (Join-Path $viewer "$source.cpp") -o $object }
    $objects += $object
}
$resources = Join-Path $out 'viewer-vp9viewer.res'
Invoke-Checked 'Compiling the Windows resources' { llvm-rc /I $viewer /fo $resources (Join-Path $viewer 'vp9viewer.rc') }
$exe = Join-Path $out 'Moonshot.exe'
Invoke-Checked 'Linking Moonshot.exe' {
    clang++ @objects $resources -luser32 -lusp10 -lgdi32 -lcomdlg32 -lshell32 -lgdiplus -ldxgi -ldwmapi `
        -lruntimeobject -lole32 -luuid -lavrt '-Wl,/SUBSYSTEM:WINDOWS' '-Wl,/ENTRY:wmainCRTStartup' '-Wl,/MANIFEST:NO' -o $exe
}
# Refuse direct network and legacy URL-capable picker imports. This check
# complements runtime tests because COM can also initiate shell operations.
$imports = @(& llvm-readobj.exe --coff-imports $exe)
if ($LASTEXITCODE -ne 0 -or !($imports -match '^\s*Name:\s+KERNEL32\.dll\s*$')) {
    throw 'Unable to verify viewer imports.'
}
$forbidden = @($imports -match '^\s*Name:\s+(?:(?:wininet|winhttp|urlmon|webio|webservices|ws2_32|wsock32|mswsock|dnsapi|wldap32|rasapi32|davclnt|webclnt|bitsproxy|httpapi|mpr|netapi32|libcurl[^.]*)\.dll|(?:api|ext)-ms-win-(?:net-|http-|winhttp-|wininet-|web-))')
$forbidden += @($imports -match '^\s*Symbol:\s+(?:GetOpenFileName[AW]|GetSaveFileName[AW]|ShellExecute(?:Ex)?[AW])\b')
if ($forbidden.Count) { throw "Forbidden viewer import $($forbidden -join ', ')" }
Write-Output $exe
