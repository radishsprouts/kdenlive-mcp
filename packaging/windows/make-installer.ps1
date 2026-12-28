# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
#
# Kdenlive（MCP 対応版）のインストーラーを作る。リポジトリの make-installer.bat をダブルクリックすると動く。
#   1. Craft でビルドしてパッケージ（.7z）を作る（-SkipBuild で、前に作ったパッケージを使う）
#      Craft の FFmpeg が再配布できない設定なら、先に build-ffmpeg.ps1 で作り直す（初回だけ）
#   2. 中継サーバー・Java の実行環境・文字起こしの道具・接続の設定・ライセンスとソースを足す
#   3. Craft の場所を PATH から外して起動し、AI の窓口が答えることと、日本語のフォルダでも素材を読めることを確かめる（-SkipCheck で省く）
#   4. NSIS でインストーラーにする
# 場所はすべて引数か環境変数で変えられる。PC ごとの設定は make-installer.local.bat に書く（git の対象外）。
# GitHub Actions（.github/workflows/windows-installer.yml）も、同じこのスクリプトでインストーラーを作る。
param(
    [string]$CraftRoot = $(if ($env:KDENLIVE_CRAFT_ROOT) { $env:KDENLIVE_CRAFT_ROOT } else { 'C:\CraftRoot' }),
    # 再配布できる OpenJDK 25 以降（Eclipse Temurin など）。空なら、Gradle が入れた Temurin と標準の場所から探す
    [string]$JdkHome = $env:KDENLIVE_INSTALLER_JDK,
    # mcp-debugbridge-relay.jar と mcp-debugbridge-relay-impl.jar のあるフォルダ。
    # 空なら、リポジトリ同梱の packaging\windows\relay を使う（無ければ ~/.mcp-debugbridge\relay）
    [string]$RelayDir = $env:KDENLIVE_INSTALLER_RELAY,
    # whisper.cpp（Vulkan）の実行ファイルのフォルダ。無ければ、文字起こしの道具なしで作る
    [string]$WhisperDir = $env:KDENLIVE_INSTALLER_WHISPER,
    # whisper.cpp のバージョン表示（同梱物の一覧に書く。例 v1.9.3）
    [string]$WhisperVersion = $env:KDENLIVE_INSTALLER_WHISPER_VERSION,
    # できたインストーラーの置き場所（/build*/ は git の対象外）
    [string]$OutputDir = '',
    # 使うパッケージ（.7z）を直接指定する。指定するとビルドしない
    [string]$Package = '',
    # Craft へ渡す --options（; 区切り。CI で srcDir やパッケージ形式を指定する）
    [string]$CraftOptions = $env:KDENLIVE_INSTALLER_CRAFT_OPTIONS,
    # Craft のパッケージ（.7z）の置き場所が tmp 以外の時（CI の packageDestinationDir）
    [string]$PackageDir = $env:KDENLIVE_INSTALLER_PACKAGE_DIR,
    # リリースのタグ（例 v26.08.3-ai1）。指定すると、インストーラーの名前と表示に使う
    [string]$ReleaseTag = $env:KDENLIVE_INSTALLER_TAG,
    # CraftMaster の場所。指定すると craftenv.ps1 ではなく CraftMaster 経由で craft を呼ぶ
    # （craftenv.ps1 は CI の環境で失敗する。CI ではこちらを使う）
    [string]$CraftMasterDir = $env:KDENLIVE_INSTALLER_CRAFTMASTER,
    # Craft のキャッシュのパッケージを使わない（CI で、このチェックアウトから作ることを保証する）
    [switch]$NoCache,
    # whisper.cpp が無い時に、警告ではなく失敗にする（配る物では道具の欠けを見逃さない）
    [switch]$RequireWhisper,
    # 作業ツリーに未コミットの変更がある時に失敗にする（配る物のソースを特定できるようにする）
    [switch]$RequireClean,
    [switch]$SkipBuild,
    [switch]$SkipCheck
)

$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$payload = Join-Path $PSScriptRoot 'payload'
if (-not $OutputDir) { $OutputDir = Join-Path $repo 'build-installer' }
$work = Join-Path $OutputDir 'work'
$stage = Join-Path $work 'stage'

# 中継サーバーの jar は、指定が無ければリポジトリ同梱の物を使う。手元でも CI でも同じ物が入る
if (-not $RelayDir) {
    $vendored = Join-Path $PSScriptRoot 'relay'
    if (Test-Path -LiteralPath (Join-Path $vendored 'mcp-debugbridge-relay-impl.jar')) {
        $RelayDir = $vendored
    } else {
        $RelayDir = Join-Path $env:USERPROFILE '.mcp-debugbridge\relay'
    }
}

# 7-Zip と NSIS は Craft の dev-utils にあるのが通常。無い環境（CI など）では標準の場所も探す
function Find-Tool([string[]]$candidates, [string]$what) {
    foreach ($candidate in $candidates) {
        if ($candidate -and (Test-Path -LiteralPath $candidate)) { return $candidate }
    }
    throw "$what がありません: $($candidates -join ' / ')"
}
$sevenZip = Find-Tool @(
    (Join-Path $CraftRoot 'dev-utils\bin\7za.exe'),
    (Join-Path $CraftRoot 'bin\7za.exe'),
    "$env:ProgramFiles\7-Zip\7z.exe"
) '7-Zip'
$makensis = Find-Tool @(
    (Join-Path $CraftRoot 'dev-utils\nsis\makensis.exe'),
    (Join-Path $CraftRoot 'bin\makensis.exe'),
    "${env:ProgramFiles(x86)}\NSIS\makensis.exe",
    "$env:ProgramFiles\NSIS\makensis.exe"
) 'NSIS'

function Write-Step([string]$text) { Write-Host ''; Write-Host "== $text" -ForegroundColor Cyan }

function Assert-Exists([string]$path, [string]$what) {
    if (-not (Test-Path -LiteralPath $path)) { throw "$what がありません: $path" }
}

# 外部のプログラムを実行し、失敗したら止める
function Invoke-Tool([string]$what, [string]$exe, [string[]]$arguments) {
    & $exe @arguments | Out-Host
    if ($LASTEXITCODE -ne 0) { throw "$what に失敗しました（終了コード $LASTEXITCODE）" }
}

function Get-ProcessesUnder([string]$folder) {
    $prefix = $folder.TrimEnd('\') + '\'
    return @(Get-Process | Where-Object { $_.Path -and $_.Path.StartsWith($prefix, [StringComparison]::OrdinalIgnoreCase) })
}

function Remove-Folder([string]$path) {
    if (Test-Path -LiteralPath $path) { Remove-Item -LiteralPath $path -Recurse -Force }
}

function Get-SourceVersion {
    $cmake = [IO.File]::ReadAllText((Join-Path $repo 'CMakeLists.txt'))
    $parts = foreach ($key in 'MAJOR', 'MINOR', 'MICRO') {
        if ($cmake -notmatch "RELEASE_SERVICE_VERSION_$key `"(\d+)`"") { throw "CMakeLists.txt からバージョンを読めません（$key）" }
        $Matches[1]
    }
    return $parts
}

# Craft の環境（python・git など）でコマンドを動かす。craftenv.ps1 は環境変数を大きく変えるので、別のプロセスにする
function Invoke-InCraft([string]$what, [string]$command) {
    if ($CraftMasterDir -and $command -notmatch '^craft\s') {
        # craft 以外（craft-sources.py など）は CraftMaster に渡せない（blueprint 名として扱われる）。
        # Craft の場所を環境変数で示して直接実行する
        # Craft は環境変数 craftRoot が craftenv.ps1 のあるフォルダ（craft）を指す前提で設定を探す
        $env:craftRoot = Join-Path $CraftRoot 'craft'
        $env:KDEROOT = $CraftRoot
        Invoke-Tool $what 'powershell.exe' @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-Command', "$command; exit `$LASTEXITCODE")
        return
    }
    if ($CraftMasterDir) {
        $craftArgs = [regex]::Matches(($command -replace '^craft\s+', ''), "'[^']*'|\S+") |
            ForEach-Object { $_.Value.Trim("'") }
        $config = Join-Path $repo '.github\craftmaster\CraftConfig.ini'
        Invoke-Tool $what 'python' (@((Join-Path $CraftMasterDir 'CraftMaster.py'),
            '--config', $config, '--variables', "Python=$env:pythonLocation",
            '--targets', 'windows-mingw_64-gcc', '-c') + $craftArgs)
        return
    }
    $craftEnv = Join-Path $CraftRoot 'craft\craftenv.ps1'
    Assert-Exists $craftEnv 'Craft'
    Invoke-Tool $what 'powershell.exe' @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-Command', "& '$craftEnv'; $command; exit `$LASTEXITCODE")
}

function Invoke-CraftBuild {
    if ((Get-ProcessesUnder (Join-Path $CraftRoot 'bin') | Where-Object { $_.ProcessName -eq 'kdenlive' })) {
        throw 'Kdenlive が動いています。終了してから、もう一度実行してください。'
    }
    Invoke-Tool 'FFmpeg の用意' 'powershell.exe' @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File',
        (Join-Path $PSScriptRoot 'build-ffmpeg.ps1'), '-CraftRoot', $CraftRoot)
    # CI では srcDir（このチェックアウト）やパッケージ形式（7z）を --options で渡す
    $options = ''
    if ($CraftOptions) {
        $options = ' ' + (($CraftOptions -split ';' | Where-Object { $_.Trim() }) |
            ForEach-Object { "--options '$($_.Trim() -replace "'", "''")'" }) -join ' '
    }
    $noCache = if ($NoCache) { ' --no-cache' } else { '' }
    foreach ($arguments in "--configure --make --install --qmerge$noCache$options kdenlive", "--package$options kdenlive") {
        Write-Host "craft $arguments"
        Invoke-InCraft "craft $arguments" "craft $arguments"
    }
}

function Find-Package([datetime]$since) {
    $roots = @((Join-Path $CraftRoot 'tmp'), $PackageDir) | Where-Object { $_ -and (Test-Path -LiteralPath $_) } | Select-Object -Unique
    $found = foreach ($root in $roots) {
        Get-ChildItem -LiteralPath $root -Filter 'kdenlive-*.7z' -Recurse -File -ErrorAction SilentlyContinue
    }
    $found = $found |
        Where-Object { $_.Name -notmatch '-(dbg|logs)\.7z$' -and $_.LastWriteTime -ge $since } |
        Sort-Object LastWriteTime -Descending | Select-Object -First 1
    if (-not $found) { throw "Craft のパッケージ（kdenlive-*.7z）が $($roots -join ' / ') にできていません" }
    Write-Host "Craft のパッケージ: $($found.FullName)"
    return $found.FullName
}

# 依存ライブラリの分まで入ったパッケージかを確かめる。Craft の PackageType を SevenZipPackager にすると、
# Kdenlive 単体だけの書庫になり、MLT・Qt のプラグイン・データがまとめて抜ける。足りない物は、後から足さずにここで止める
function Assert-CompletePackage {
    $required = 'bin\kdenlive.exe', 'bin\kdenlive_render.exe', 'bin\melt.exe', 'bin\melt.exe.manifest', 'bin\ffmpeg.exe', 'bin\ffprobe.exe',
        'bin\platforms\qwindows.dll', 'bin\QtQuick', 'bin\data\kdenlive', 'lib\mlt\libmltcore.dll', 'lib\mlt\libmltavformat.dll',
        'lib\frei0r-1', 'share\mlt'
    $lacking = @($required | Where-Object { -not (Test-Path -LiteralPath (Join-Path $stage $_)) })
    if ($lacking.Count -gt 0) {
        throw "Craft のパッケージに、起動に要る物が入っていません（PackageType は PortablePackager にする）: $($lacking -join ', ')"
    }
}

# Craft のパッケージは、依存の登録漏れがあると DLL が欠ける（例: aubio が使う libfftw3f.dll）。
# ビルドした PC では Craft の bin にあるので動き、相手の PC でだけ起動しなくなる。読み込む DLL をたどって、欠けた分を足す
function Add-MissingDlls {
    $objdump = Join-Path $CraftRoot 'mingw64\bin\objdump.exe'
    Assert-Exists $objdump 'objdump（Craft の mingw64）'
    $bin = Join-Path $stage 'bin'
    $queue = @(Get-ChildItem -LiteralPath $stage -Recurse -File | Where-Object { $_.Extension -in '.exe', '.dll' } |
            ForEach-Object { $_.FullName.Substring($stage.Length + 1) })
    Push-Location $stage
    try {
        while ($queue.Count -gt 0) {
            $needed = for ($i = 0; $i -lt $queue.Count; $i += 40) {
                $files = ($queue[$i..([Math]::Min($i + 39, $queue.Count - 1))] | ForEach-Object { "`"$_`"" }) -join ' '
                & cmd.exe /d /c "`"$objdump`" -p $files 2>nul | findstr /C:`"DLL Name:`""
            }
            if (-not $needed) { throw '読み込む DLL の一覧を読めません（objdump）' }
            $queue = @()
            foreach ($name in $needed | ForEach-Object { ($_ -replace '^.*DLL Name:\s*', '').Trim() } | Sort-Object -Unique) {
                $source = Join-Path $CraftRoot "bin\$name"
                if (-not (Test-Path -LiteralPath (Join-Path $bin $name)) -and (Test-Path -LiteralPath $source)) {
                    Copy-Item -LiteralPath $source -Destination $bin
                    Write-Host "パッケージに無かった DLL を足しました: $name"
                    $queue += "bin\$name"
                }
            }
        }
    } finally { Pop-Location }
}

# 再配布できない部品（nonfree）が入った FFmpeg を配らない
function Assert-Redistributable {
    $ffmpeg = Join-Path $stage 'bin\ffmpeg.exe'
    $text = (& $ffmpeg -hide_banner -L) -join "`n"
    if ($LASTEXITCODE -ne 0 -or $text -notmatch 'GNU General Public License' -or $text -match 'nonfree') {
        throw 'パッケージの FFmpeg が、再配布できない設定です。-SkipBuild を付けずに実行してください（FFmpeg から作り直します）'
    }
    # ライセンスの文面だけでなく、実際の configure でも nonfree が無いことを確かめる。
    # configure は同梱物の一覧（THIRD-PARTY.txt）に記録する
    $buildconf = (& $ffmpeg -hide_banner -buildconf) -join ' '
    if ($LASTEXITCODE -ne 0 -or $buildconf -match '--enable-nonfree') {
        throw 'パッケージの FFmpeg が --enable-nonfree で作られています。-SkipBuild を付けずに実行してください（FFmpeg から作り直します）'
    }
    $script:FfmpegConfigure = ($buildconf -replace '\s+', ' ').Trim()
}

function Find-Jdk {
    if ($JdkHome) { $found = $JdkHome } else {
        $found = Get-ChildItem -Path (Join-Path $env:USERPROFILE '.gradle\jdks\eclipse_adoptium-*'), 'C:\Program Files\Eclipse Adoptium\jdk-*' -Directory -ErrorAction SilentlyContinue |
            Where-Object { (Test-Path -LiteralPath (Join-Path $_.FullName 'bin\jlink.exe')) -and $_.Name -match '-(\d+)' -and [int]$Matches[1] -ge 25 } |
            Select-Object -First 1 -ExpandProperty FullName
        if (-not $found) { throw 'Java 25 以降の Eclipse Temurin が見つかりません。https://adoptium.net/ から入れるか、KDENLIVE_INSTALLER_JDK で場所を指定してください' }
    }
    Assert-Exists (Join-Path $found 'bin\jlink.exe') 'JDK'
    # 同梱するのは Eclipse Temurin だけにする。ほかの JDK は配布の条件が違うことがある
    $release = [IO.File]::ReadAllText((Join-Path $found 'release'))
    if ($release -notmatch 'IMPLEMENTOR="(Eclipse Adoptium|Temurin)') {
        throw "同梱に使う JDK は Eclipse Temurin だけです。KDENLIVE_INSTALLER_JDK で Temurin を指定してください: $found"
    }
    if ($release -match 'JAVA_VERSION="([^"]+)"') { $script:JdkVersion = $Matches[1] }
    return $found
}

# Visual C++ の再配布用の DLL のフォルダ（VC\Redist。System32 の物は再配布用ではない）
function Find-VcRedist {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    Assert-Exists $vswhere 'Visual Studio'
    $folders = foreach ($root in & $vswhere -all -products '*' -property installationPath) {
        Get-ChildItem -Path (Join-Path $root 'VC\Redist\MSVC\*\x64\Microsoft.VC*.CRT') -Directory -ErrorAction SilentlyContinue
    }
    $newest = $folders | Sort-Object { [version]$_.Parent.Parent.Name } | Select-Object -Last 1
    if (-not $newest) { throw 'Visual Studio の再配布用の DLL（VC\Redist\MSVC）が見つかりません' }
    $script:VcRedistVersion = $newest.Parent.Parent.Name
    return $newest.Parent.FullName
}

# ライセンスの文、同梱物の一覧とソースの入手先、このソフトのソース一式を入れる
function Add-Licenses {
    $dest = Join-Path $stage 'licenses'
    [void](New-Item -ItemType Directory -Force -Path $dest)
    $list = Join-Path $work 'files.txt'
    $json = Join-Path $work 'sources.json'
    [IO.File]::WriteAllLines($list, [string[]](Get-ChildItem -LiteralPath $stage -Recurse -File | ForEach-Object { $_.FullName.Substring($stage.Length + 1) } |
                Where-Object { $_ -notlike 'mcp\*' }))
    $unmappedFile = Join-Path $work 'unmapped.txt'
    Invoke-InCraft '同梱物の一覧' "python '$(Join-Path $PSScriptRoot 'craft-sources.py')' '$CraftRoot' '$list' '$json' '$unmappedFile'"
    # どのパッケージの物か分からない exe/dll は、ライセンス文もソースの入手先も無いまま配ることになる
    $unmapped = @([IO.File]::ReadAllLines($unmappedFile) | Where-Object { $_.Trim() })
    if ($unmapped.Count -gt 0) {
        throw "Craft のパッケージに対応付けできない exe/dll があります。ライセンス文とソースの入手先を用意してから配ってください:`n$($unmapped -join "`n")"
    }
    # mcp フォルダの中身は手書きの一覧（THIRD-PARTY.txt）で覆われている物だけにする
    $knownMcp = @('README.txt', 'setup-claude.ps1', 'voicevox-characters.md',
        'mcp-debugbridge-relay.jar', 'mcp-debugbridge-relay-impl.jar', 'jre', 'whisper')
    $unknownMcp = @(Get-ChildItem -LiteralPath (Join-Path $stage 'mcp') | Where-Object { $knownMcp -notcontains $_.Name })
    if ($unknownMcp.Count -gt 0) {
        throw "mcp フォルダに、同梱物の一覧に無い物があります: $($unknownMcp.Name -join ', ')"
    }
    $packages = [IO.File]::ReadAllText($json) | ConvertFrom-Json

    $collected = Join-Path $PSScriptRoot 'licenses'
    $missing = @()
    $lines = foreach ($package in $packages) {
        $name = $package.package.Split('/')[-1]
        if ($name -ne 'kdenlive') {
            $from = Join-Path $collected $name
            if (Test-Path -LiteralPath $from) { Copy-Item -LiteralPath $from -Destination $dest -Recurse } else { $missing += $package.package }
            if (-not $package.url) { throw "ソースの入手先が分かりません: $($package.package)" }
            "$name $($package.version)`r`n    $($package.url -replace '\|\|', '  commit/tag: ')"
        }
    }
    if ($missing.Count -gt 0) {
        $keep = Join-Path $OutputDir 'sources.json'
        Copy-Item -LiteralPath $json -Destination $keep -Force
        throw "ライセンスの文がまだ無いライブラリがあります: $($missing -join ', ')`n次のコマンドで集めてから、もう一度実行してください:`npython `"$(Join-Path $PSScriptRoot 'collect-licenses.py')`" `"$keep`" `"$(Join-Path $OutputDir 'license-sources')`""
    }
    foreach ($name in 'mcp-relay', '7-zip', 'nsis') { Copy-Item -LiteralPath (Join-Path $collected $name) -Destination $dest -Recurse }
    Copy-Item -LiteralPath (Join-Path $repo 'LICENSES') -Destination (Join-Path $dest 'kdenlive') -Recurse
    Copy-Item -LiteralPath (Join-Path $repo 'COPYING') -Destination $dest
    if (Test-Path -LiteralPath (Join-Path $stage 'mcp\whisper')) { Copy-Item -LiteralPath (Join-Path $collected 'whisper.cpp') -Destination $dest -Recurse }

    $blueprints = & git -C (Join-Path $CraftRoot 'etc\blueprints\locations\craft-blueprints-kde') rev-parse HEAD
    if ($LASTEXITCODE -ne 0) { throw 'Craft の blueprint のコミットを読めません' }
    $text = [IO.File]::ReadAllText((Join-Path $payload 'THIRD-PARTY.txt'))
    # whisper を入れていない時は、その行を一覧から外す（入っていない物を書かない）
    if (-not (Test-Path -LiteralPath (Join-Path $stage 'mcp\whisper'))) {
        $text = (($text -split "`r?`n") | Where-Object { $_ -notmatch 'whisper\.cpp|ggml-org/whisper|Visual C\+\+.*の実行時ライブラリ|Visual Studio の再配布' }) -join "`r`n"
    }
    $text = $text.Replace('@BLUEPRINTS@', $blueprints).Replace('@PACKAGES@', ($lines -join "`r`n")).
        Replace('@VERSION@', $script:DisplayVersion).Replace('@DATE@', (Get-Date -Format 'yyyy-MM-dd')).
        Replace('@WHISPER_VERSION@', $(if ($WhisperVersion) { " $WhisperVersion" } else { '' })).
        Replace('@JDK_VERSION@', $(if ($script:JdkVersion) { " $($script:JdkVersion)" } else { '' })).
        Replace('@VCREDIST_VERSION@', $(if ($script:VcRedistVersion) { " $($script:VcRedistVersion)" } else { '' })).
        Replace('@FFMPEG_CONFIGURE@', $script:FfmpegConfigure)
    [IO.File]::WriteAllText((Join-Path $dest 'THIRD-PARTY.txt'), $text, (New-Object Text.UTF8Encoding($true)))

    # 作った時のソースそのもの（コミットしていない変更を含む）を同梱し、入手先が無くなっても渡せるようにする。
    # 中継サーバーの jar は実行ファイルそのものなので、ソースには入れない（mcp フォルダに同じ物がある）
    $source = Join-Path $stage 'source'
    [void](New-Item -ItemType Directory -Path $source)
    $sourceList = Join-Path $work 'source-files.txt'
    # 配る物（-RequireClean）では追跡ファイルだけにする。未追跡の私的ファイルを混ぜない
    $lsFiles = @(if ($RequireClean) { 'ls-files' } else { 'ls-files'; '-co'; '--exclude-standard' })
    $files = & git -C $repo -c core.quotepath=off @lsFiles |
        Where-Object { $_ -notlike 'packaging/windows/relay/*.jar' -and (Test-Path -LiteralPath (Join-Path $repo $_)) }
    [IO.File]::WriteAllLines($sourceList, [string[]]$files, (New-Object Text.UTF8Encoding($false)))
    Push-Location $repo
    try { Invoke-Tool 'ソースの圧縮' $sevenZip @('a', '-tzip', '-mx=7', '-scsUTF-8', '-bso0', '-bsp0', (Join-Path $source 'kdenlive-mcp-source.zip'), "@$sourceList") } finally { Pop-Location }
}

# exe のマニフェストに「文字コードは UTF-8」を足す。Windows の言語の文字コードで表せない文字を含むフォルダでも動くようにする
function Set-Utf8CodePage([string]$exe) {
    if (-not ('ManifestEditor' -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
public static class ManifestEditor {
    [DllImport("kernel32", CharSet = CharSet.Unicode, SetLastError = true)] static extern IntPtr LoadLibraryEx(string f, IntPtr r, uint flags);
    [DllImport("kernel32")] static extern bool FreeLibrary(IntPtr m);
    [DllImport("kernel32", SetLastError = true)] static extern IntPtr FindResourceEx(IntPtr m, IntPtr type, IntPtr name, ushort lang);
    [DllImport("kernel32")] static extern IntPtr LoadResource(IntPtr m, IntPtr r);
    [DllImport("kernel32")] static extern IntPtr LockResource(IntPtr r);
    [DllImport("kernel32")] static extern int SizeofResource(IntPtr m, IntPtr r);
    [DllImport("kernel32", CharSet = CharSet.Unicode, SetLastError = true)] static extern IntPtr BeginUpdateResource(string f, bool delete);
    [DllImport("kernel32", SetLastError = true)] static extern bool UpdateResource(IntPtr h, IntPtr type, IntPtr name, ushort lang, byte[] data, int size);
    [DllImport("kernel32", SetLastError = true)] static extern bool EndUpdateResource(IntPtr h, bool discard);
    [DllImport("imagehlp", SetLastError = true)] static extern bool ImageRemoveCertificate(IntPtr file, int index);
    static readonly ushort[] Languages = { 1033, 0 };
    public static string Read(string exe, out ushort language) {
        IntPtr m = LoadLibraryEx(exe, IntPtr.Zero, 2);
        if (m == IntPtr.Zero) throw new Win32Exception();
        try {
            foreach (ushort l in Languages) {
                IntPtr r = FindResourceEx(m, (IntPtr)24, (IntPtr)1, l);
                if (r == IntPtr.Zero) continue;
                byte[] b = new byte[SizeofResource(m, r)];
                Marshal.Copy(LockResource(LoadResource(m, r)), b, 0, b.Length);
                language = l;
                return Encoding.UTF8.GetString(b);
            }
        } finally { FreeLibrary(m); }
        throw new InvalidOperationException("manifest not found: " + exe);
    }
    public static void Write(string exe, string text, ushort language) {
        // 中身を変えると元の署名は無効になる。無効な署名を残さず外す
        using (FileStream f = new FileStream(exe, FileMode.Open, FileAccess.ReadWrite)) ImageRemoveCertificate(f.SafeFileHandle.DangerousGetHandle(), 0);
        byte[] b = new UTF8Encoding(false).GetBytes(text);
        IntPtr h = BeginUpdateResource(exe, false);
        if (h == IntPtr.Zero) throw new Win32Exception();
        if (!UpdateResource(h, (IntPtr)24, (IntPtr)1, language, b, b.Length)) { int e = Marshal.GetLastWin32Error(); EndUpdateResource(h, true); throw new Win32Exception(e); }
        if (!EndUpdateResource(h, false)) throw new Win32Exception();
    }
}
'@
    }
    $setting = '<activeCodePage xmlns="http://schemas.microsoft.com/SMI/2019/WindowsSettings">UTF-8</activeCodePage>'
    [uint16]$language = 0
    $text = [ManifestEditor]::Read($exe, [ref]$language)
    if ($text -match '<activeCodePage') { return }
    if ($text -notmatch '</(\w+:)?assembly>\s*$') { throw "マニフェストの形が想定と違います: $exe" }
    $end = $text.LastIndexOf('</')
    $text = $text.Substring(0, $end) + '<application xmlns="urn:schemas-microsoft-com:asm.v3"><windowsSettings>' + $setting + '</windowsSettings></application>' + $text.Substring($end)
    [ManifestEditor]::Write($exe, $text, $language)
    if ([ManifestEditor]::Read($exe, [ref]$language) -notmatch '<activeCodePage') { throw "マニフェストを書き換えられません: $exe" }
}

function Add-McpFiles([string]$mcp) {
    [void](New-Item -ItemType Directory -Force -Path $mcp)
    Copy-Item -Path (Join-Path $payload 'README.txt'), (Join-Path $payload 'setup-claude.ps1'), (Join-Path $payload 'voicevox-characters.md') -Destination $mcp

    # 同梱の jar は SHA256SUMS.txt と照らし合わせる。違う物が混ざったまま配らない
    $sums = Join-Path $RelayDir 'SHA256SUMS.txt'
    if (Test-Path -LiteralPath $sums) {
        foreach ($line in [IO.File]::ReadAllLines($sums)) {
            if ($line -match '^([0-9a-fA-F]{64})\s+\*?(.+)$') {
                $jar = Join-Path $RelayDir $Matches[2].Trim()
                Assert-Exists $jar '中継サーバー'
                $hash = (Get-FileHash -LiteralPath $jar -Algorithm SHA256).Hash
                if ($hash -ne $Matches[1]) { throw "中継サーバーの jar が SHA256SUMS.txt と違います: $jar" }
            }
        }
        Write-Host '中継サーバーの jar のハッシュを確かめました'
    }

    $jars = foreach ($name in 'mcp-debugbridge-relay.jar', 'mcp-debugbridge-relay-impl.jar') {
        $jar = Join-Path $RelayDir $name
        Assert-Exists $jar '中継サーバー'
        Copy-Item -LiteralPath $jar -Destination $mcp
        Join-Path $mcp $name
    }

    # 中継サーバーが使うモジュールだけの Java を作る。相手の PC に Java は要らない
    $jdk = Find-Jdk
    $jdeps = Join-Path $jdk 'bin\jdeps.exe'
    $modules = @('java.management', 'jdk.charsets', 'jdk.zipfs')
    foreach ($jar in $jars) {
        $line = & $jdeps --ignore-missing-deps --multi-release 25 --print-module-deps $jar | Select-Object -Last 1
        if ($LASTEXITCODE -ne 0 -or -not $line) { throw "jdeps に失敗しました: $jar" }
        $modules += $line.Trim().Split(',')
    }
    Invoke-Tool 'jlink' (Join-Path $jdk 'bin\jlink.exe') @('--add-modules', (($modules | Select-Object -Unique) -join ','),
        '--strip-debug', '--no-header-files', '--no-man-pages', '--compress', 'zip-6', '--output', (Join-Path $mcp 'jre'))
    Set-Utf8CodePage (Join-Path $mcp 'jre\bin\java.exe')
    # Java のライセンスの文（legal フォルダ）が入っていない JRE は配らない
    Assert-Exists (Join-Path $mcp 'jre\legal') '同梱 JRE のライセンスの文（jre\legal）'

    if ($WhisperDir -and (Test-Path -LiteralPath (Join-Path $WhisperDir 'whisper-cli.exe'))) {
        $whisper = Join-Path $mcp 'whisper'
        [void](New-Item -ItemType Directory -Path $whisper)
        foreach ($name in 'whisper-cli.exe', 'whisper.dll', 'ggml.dll', 'ggml-base.dll', 'ggml-cpu.dll', 'ggml-vulkan.dll') {
            Copy-Item -LiteralPath (Join-Path $WhisperDir $name) -Destination $whisper
        }
        Set-Utf8CodePage (Join-Path $whisper 'whisper-cli.exe')
        # Visual C++ の実行時 DLL（入っていない PC がある）
        $redist = Find-VcRedist
        foreach ($name in 'CRT\msvcp140.dll', 'CRT\vcruntime140.dll', 'CRT\vcruntime140_1.dll', 'OpenMP\vcomp140.dll') {
            $dll = Get-Item -Path (Join-Path $redist "Microsoft.VC*.$name") -ErrorAction SilentlyContinue | Select-Object -First 1
            if (-not $dll) { throw "Visual C++ の再配布用の DLL がありません: $name（$redist）" }
            Copy-Item -LiteralPath $dll.FullName -Destination $whisper
        }
    } elseif ($RequireWhisper) {
        throw "whisper-cli.exe がありません: $WhisperDir"
    } else {
        Write-Warning "whisper-cli.exe が無いので、文字起こしの道具を入れずに作ります: $WhisperDir"
    }
}

# 開発環境の無い PC に近い形（PATH は Windows だけ）で起動し、AI の窓口からツールの一覧を受け取る。
# 一覧は中継サーバーのキャッシュとして同梱する（Kdenlive を一度も起動していない間も、AI からツールが見える）
#
# 利用者の名前が日本語の PC では、インストール先のパスにも日本語が入る。その形でも素材を読めることまで確かめる。
# Windows の言語の文字コードで表せない文字（英語の Windows での日本語など）でも動くよう、日本語とハングルを混ぜる。
# 両方を表せる言語の設定は無いので、どの PC で作っても同じ確認になる
function Invoke-CheckTool([int]$port, [string]$token, [string]$request) {
    $client = New-Object Net.WebClient
    $client.Encoding = [Text.Encoding]::UTF8
    $client.Headers['Authorization'] = "Bearer $token"
    $client.Headers['Content-Type'] = 'application/json'
    $client.Headers['Accept'] = 'application/json, text/event-stream'
    try { return $client.UploadString("http://127.0.0.1:$port/mcp", $request) } finally { $client.Dispose() }
}

function Write-SilentWav([string]$path) {
    $rate = 48000
    $writer = New-Object IO.BinaryWriter([IO.File]::Create($path))
    try {
        $writer.Write([Text.Encoding]::ASCII.GetBytes('RIFF')); $writer.Write([int](36 + $rate * 2))
        $writer.Write([Text.Encoding]::ASCII.GetBytes('WAVEfmt ')); $writer.Write([int]16)
        $writer.Write([int16]1); $writer.Write([int16]1); $writer.Write([int]$rate); $writer.Write([int]($rate * 2))
        $writer.Write([int16]2); $writer.Write([int16]16)
        $writer.Write([Text.Encoding]::ASCII.GetBytes('data')); $writer.Write([int]($rate * 2))
        $writer.Write((New-Object byte[] ($rate * 2)))
    } finally { $writer.Dispose() }
}

function Test-MediaImport([int]$port, [string]$token, [string]$folder) {
    $wav = Join-Path $folder '確認 音声.wav'
    Write-SilentWav $wav
    $path = $wav.Replace('\', '/')
    $request = '{"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"media_import","arguments":{"paths":["' + $path + '"]}}}'
    # 窓口は、最初のプロジェクトが開くより先に答え始める。開くまでは NO_PROJECT か BUSY が返る
    $deadline = (Get-Date).AddSeconds(60)
    while (($reply = Invoke-CheckTool $port $token $request) -match '"code":\s*"(NO_PROJECT|BUSY)"') {
        if ((Get-Date) -gt $deadline) { throw '作った Kdenlive のプロジェクトが、1 分待っても開きません' }
        Start-Sleep -Milliseconds 500
    }
    if ($reply -notmatch 'bin_id') { throw "作った Kdenlive が素材を読み込めません: $reply" }
}

# 異常終了の記録（イベントログ）から、落ちた DLL と位置を読む
function Get-CrashReport([int]$processId) {
    $hex = '0x{0:x}' -f $processId
    for ($i = 0; $i -lt 10; $i++) {
        $event = Get-WinEvent -FilterHashtable @{ LogName = 'Application'; ProviderName = 'Application Error'; StartTime = (Get-Date).AddMinutes(-5) } -ErrorAction SilentlyContinue |
            Where-Object { $_.Message -match "(?i)$hex\b" } | Select-Object -First 1
        if ($event) { return "`n--- 異常終了の記録 ---`n$($event.Message)" }
        Start-Sleep -Seconds 1
    }
    return ''
}

# 中継サーバーが、このフォルダから起動できるか。つなぐ相手を指定しない時は、案内を出して終了コード 2 で終わる
# （java.exe が起動できない・jar を開けない時は 1）
function Test-Relay([string]$mcp) {
    $previous = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try { $output = @(& (Join-Path $mcp 'jre\bin\java.exe') -jar (Join-Path $mcp 'mcp-debugbridge-relay.jar') 2>&1 | ForEach-Object { "$_" }) } finally { $ErrorActionPreference = $previous }
    if ($LASTEXITCODE -ne 2) { throw "中継サーバーを起動できません（終了コード $LASTEXITCODE）: $($output -join ' ')" }
}

function Test-AndCollectTools([string]$toolsFile) {
    $packed = $stage
    $stage = Join-Path $work '確認 확인 stage'
    Remove-Folder $stage
    Move-Item -LiteralPath $packed -Destination $stage
    $listener = New-Object Net.Sockets.TcpListener([Net.IPAddress]::Loopback, 0)
    $listener.Start(); $port = $listener.LocalEndpoint.Port; $listener.Stop()
    $tokenDir = Join-Path $work 'check-tokens'
    Remove-Folder $tokenDir
    [void](New-Item -ItemType Directory -Path $tokenDir)
    $configName = 'kdenlive-installer-checkrc'
    $exe = Join-Path $stage 'bin\kdenlive.exe'

    $start = New-Object Diagnostics.ProcessStartInfo($exe, "--no-welcome --config $configName")
    $start.UseShellExecute = $false
    $start.WorkingDirectory = Join-Path $stage 'bin'
    # Craft・開発用の設定を引き継がない
    foreach ($key in @($start.EnvironmentVariables.Keys)) {
        if ($key -match '^(QT_|QML|MLT_|KDE|XDG_|CRAFT|FREI0R|LADSPA|PYTHON|KDENLIVE_)') { $start.EnvironmentVariables.Remove($key) }
    }
    $start.EnvironmentVariables['PATH'] = "$env:SystemRoot\System32;$env:SystemRoot"
    $start.EnvironmentVariables['KDENLIVE_AI_CONTROL_PORT'] = "$port"
    $start.EnvironmentVariables['KDENLIVE_AI_TOKEN_DIR'] = $tokenDir
    $start.EnvironmentVariables['QT_FORCE_STDERR_LOGGING'] = '1'
    # 起動で止まった時の理由を残す
    $start.RedirectStandardOutput = $true
    $start.RedirectStandardError = $true
    $process = $null
    $errTask = $null
    $outTask = $null
    try {
        Test-Relay (Join-Path $stage 'mcp')
        $process = [Diagnostics.Process]::Start($start)
        $errTask = $process.StandardError.ReadToEndAsync()
        $outTask = $process.StandardOutput.ReadToEndAsync()
        $tokenFile = Join-Path $tokenDir "app-kdenlive-$port.token"
        $body = '{"jsonrpc":"2.0","id":1,"method":"tools/list"}'
        $text = $null
        $lastError = ''
        $deadline = (Get-Date).AddSeconds(300)
        while (-not $text) {
            if ($process.HasExited) { throw "作った Kdenlive が起動の途中で終了しました（終了コード $($process.ExitCode)）" }
            if ((Get-Date) -gt $deadline) {
                $process.Refresh()
                $diag = "応答=$($process.Responding) ウィンドウ='$($process.MainWindowTitle)' トークンファイル=$(Test-Path -LiteralPath $tokenFile) 読み込んだDLL=$(@($process.Modules).Count)個"
                try {
                    Add-Type -TypeDefinition 'using System;using System.Runtime.InteropServices;using System.Text;public class WinEnum{public delegate bool Cb(IntPtr h,IntPtr l);[DllImport("user32.dll")]public static extern bool EnumWindows(Cb cb,IntPtr p);[DllImport("user32.dll")]public static extern int GetWindowText(IntPtr h,StringBuilder s,int n);[DllImport("user32.dll")]public static extern uint GetWindowThreadProcessId(IntPtr h,out uint pid);[DllImport("user32.dll")]public static extern bool IsWindowVisible(IntPtr h);}'
                    $titles = New-Object Collections.Generic.List[string]
                    [void][WinEnum]::EnumWindows({ param($h,$l) $pid2 = 0; [void][WinEnum]::GetWindowThreadProcessId($h,[ref]$pid2); if ($pid2 -eq $process.Id -and [WinEnum]::IsWindowVisible($h)) { $sb = New-Object Text.StringBuilder 512; [void][WinEnum]::GetWindowText($h,$sb,512); $titles.Add($sb.ToString()) }; return $true }, [IntPtr]::Zero)
                    $diag += " 表示中='$($titles -join ' | ')'"
                } catch { $diag += " ウィンドウ列挙失敗=$_" }
                $diag += " stage=$((Get-ChildItem -LiteralPath $stage | ForEach-Object Name) -join ',')"
                $shareDir = Join-Path $stage 'share'
                if (Test-Path -LiteralPath $shareDir) { $diag += " share=$((Get-ChildItem -LiteralPath $shareDir | ForEach-Object Name) -join ',')" }
                $libDir = Join-Path $stage 'lib'
                if (Test-Path -LiteralPath $libDir) { $diag += " lib=$((Get-ChildItem -LiteralPath $libDir -Directory | ForEach-Object Name) -join ',')" }
                $mltMods = @($process.Modules | Where-Object { $_.FileName -match '\\lib\\mlt\\' })
                $diag += " mltDLL=$($mltMods.Count)個"
                try {
                    $listen = @(Get-NetTCPConnection -State Listen -OwningProcess $process.Id -ErrorAction SilentlyContinue)
                    $diag += " listen=$($listen.Count)件"
                } catch { $diag += " listen確認失敗" }
                try {
                    Add-Type -AssemblyName UIAutomationClient, UIAutomationTypes
                    $rootEl = [Windows.Automation.AutomationElement]::FromHandle($process.MainWindowHandle)
                    $names = @()
                    foreach ($el in $rootEl.FindAll([Windows.Automation.TreeScope]::Descendants, [Windows.Automation.Condition]::TrueCondition)) {
                        if ($el.Current.Name) { $names += $el.Current.Name }
                    }
                    $diag += " UI='$($names -join ' | ')'"
                } catch { $diag += " UI取得失敗=$_" }
                throw "作った Kdenlive の AI の窓口が、5 分待っても答えません。$diag $lastError"
            }
            Start-Sleep -Seconds 1
            if (-not (Test-Path -LiteralPath $tokenFile)) { continue }
            $token = [IO.File]::ReadAllText($tokenFile).Trim()
            try { $text = Invoke-CheckTool $port $token $body } catch { $lastError = "$_" }
        }
        Test-MediaImport $port $token $tokenDir

        $process.Refresh()
        $foreign = @($process.Modules | Where-Object {
                -not $_.FileName.StartsWith($stage + '\', [StringComparison]::OrdinalIgnoreCase) -and
                $_.FileName.StartsWith($CraftRoot.TrimEnd('\') + '\', [StringComparison]::OrdinalIgnoreCase) })
        if ($foreign.Count -gt 0) { throw "インストール先の外の DLL を読んでいます: $($foreign.FileName -join ', ')" }

        # 応答は {"id":1,"jsonrpc":"2.0","result":{"tools":[...]}}。中身を作り直さず、そのまま写す
        $from = $text.IndexOf('{"tools":')
        if ($from -lt 0 -or -not $text.TrimEnd().EndsWith('}}')) { throw 'ツールの一覧の形が想定と違います' }
        $cache = '{"version":1,' + $text.TrimEnd().Substring($from + 1)
        $cache = $cache.Substring(0, $cache.Length - 1)
        $count = @(($cache | ConvertFrom-Json).tools).Count
        if ($count -lt 1) { throw 'ツールの一覧が空です' }
    } catch {
        $failure = "$_"
        if ($process -and -not $process.HasExited) { Stop-Process -Id $process.Id -Force -ErrorAction SilentlyContinue }
        elseif ($process) { $failure += Get-CrashReport $process.Id }
        foreach ($task in @($errTask, $outTask)) {
            if ($task) { try { $logText = $task.Result; if ($logText) { $failure += "`n--- Kdenlive の出力（末尾）---`n$($logText.Substring([Math]::Max(0, $logText.Length - 2500)))" } } catch { } }
        }
        throw $failure
    } finally {
        # 自分が起動した物（作業フォルダの中のプログラム）だけを止める
        if ($process -and -not $process.HasExited) { [void]$process.CloseMainWindow(); [void]$process.WaitForExit(8000) }
        foreach ($left in Get-ProcessesUnder $stage) { Stop-Process -Id $left.Id -Force -ErrorAction SilentlyContinue; try { [void]$left.WaitForExit(5000) } catch { } }
        Remove-Item -Path (Join-Path $env:LOCALAPPDATA "$configName*") -Force -ErrorAction SilentlyContinue
        Remove-Folder $tokenDir
        Move-Item -LiteralPath $stage -Destination $packed
    }
    [void](New-Item -ItemType Directory -Force -Path (Split-Path -Parent $toolsFile))
    [IO.File]::WriteAllText($toolsFile, $cache, (New-Object Text.UTF8Encoding($false)))
    Write-Host "起動と素材の読み込みを確かめました（AI のツール $count 個）" -ForegroundColor Green
}

try {
    $begin = Get-Date
    Assert-Exists $sevenZip '7-Zip（Craft の dev-utils）'
    Assert-Exists $makensis 'NSIS（Craft の dev-utils）'

    $version = @(Get-SourceVersion)
    $commit = (& git -C $repo rev-parse --short HEAD)
    if ($LASTEXITCODE -ne 0) { throw 'git でコミットを読めません' }
    $dirty = [bool](& git -C $repo status --porcelain)
    $versionText = $version -join '.'
    if ($ReleaseTag) {
        # タグとソースのバージョンが違う物は配らない
        if ($ReleaseTag -notmatch "^v$([regex]::Escape($versionText))-ai\d+$") {
            throw "タグ $ReleaseTag がソースのバージョン $versionText と合いません（形は v$versionText-ai<番号>）"
        }
        $displayVersion = "$($ReleaseTag.Substring(1)) ($($begin.ToString('yyyy-MM-dd HH:mm')), $commit$(if ($dirty) { '+' }))"
        $setup = Join-Path $OutputDir "Kdenlive-MCP-$($ReleaseTag.Substring(1))-Setup.exe"
    } else {
        $displayVersion = "$versionText ($($begin.ToString('yyyy-MM-dd HH:mm')), $commit$(if ($dirty) { '+' }))"
        $setup = Join-Path $OutputDir "Kdenlive-MCP-$versionText-$($begin.ToString('yyyyMMdd-HHmm'))-Setup.exe"
    }
    $script:DisplayVersion = $displayVersion
    Write-Host "Kdenlive (MCP) $displayVersion"
    if ($dirty -and $RequireClean) {
        throw "作業ツリーに未コミットの変更があります。配る物はコミット済みのソースから作ってください:`n$(& git -C $repo status --porcelain)"
    }
    if ($dirty) { Write-Warning 'コミットしていない変更があります。変更を含めて作ります（バージョンの表示に + が付きます）' }

    if ($Package) {
        Assert-Exists $Package 'パッケージ'
    } elseif ($SkipBuild) {
        $Package = Find-Package ([datetime]::MinValue)
        Write-Warning "ビルドを省き、前に作ったパッケージを使います: $Package"
    } else {
        Write-Step '1/4 Kdenlive をビルドしてパッケージにします'
        Invoke-CraftBuild
        $Package = Find-Package $begin
    }

    Write-Step '2/4 AI とつなぐ道具を足します'
    Remove-Folder $work
    [void](New-Item -ItemType Directory -Force -Path $stage)
    Invoke-Tool '展開' $sevenZip @('x', '-y', '-bso0', '-bsp0', "-o$stage", $Package)
    Assert-CompletePackage
    Add-MissingDlls
    Assert-Redistributable
    Add-McpFiles (Join-Path $stage 'mcp')
    Add-Licenses

    if ($SkipCheck) {
        Write-Warning '起動の確認を省きます。ツールの一覧は、Kdenlive を最初に起動した時に AI へ届きます'
    } else {
        Write-Step '3/4 作った Kdenlive を起動して確かめます（ウィンドウが少しの間開きます）'
        Test-AndCollectTools (Join-Path $stage 'mcp\relay\tools-app-kdenlive.json')
    }

    Write-Step '4/4 インストーラーにします'
    $list = Join-Path $stage 'installed-files.txt'
    $names = @(Get-ChildItem -LiteralPath $stage -Force | ForEach-Object { $_.Name }) + 'installed-files.txt'
    [IO.File]::WriteAllLines($list, [string[]]($names | Select-Object -Unique), (New-Object Text.UTF8Encoding($false)))
    $sizeKb = [int]((Get-ChildItem -LiteralPath $stage -Recurse -File -Force | Measure-Object Length -Sum).Sum / 1KB)
    $bundle = Join-Path $work 'bundle'
    [void](New-Item -ItemType Directory -Path $bundle)
    # インストーラーの中では 7za.exe という名前で使う。7z.exe の場合は隣の 7z.dll も要る
    Copy-Item -LiteralPath $sevenZip -Destination (Join-Path $bundle '7za.exe')
    $sevenZipDll = Join-Path (Split-Path -Parent $sevenZip) '7z.dll'
    if ((Split-Path -Leaf $sevenZip) -eq '7z.exe' -and (Test-Path -LiteralPath $sevenZipDll)) {
        Copy-Item -LiteralPath $sevenZipDll -Destination $bundle
    }
    Invoke-Tool '圧縮' $sevenZip @('a', '-t7z', '-mx=7', '-bso0', '-bsp0', (Join-Path $bundle 'payload.7z'), (Join-Path $stage '*'))
    Invoke-Tool 'NSIS' $makensis @('/V2', '/INPUTCHARSET', 'UTF8', "/DOUTFILE=$setup", "/DSTAGE=$bundle", "/DSCRIPTS=$payload",
        "/DICON=$(Join-Path $repo 'data\icons\kdenlive.ico')", "/DLICENSE=$(Join-Path $payload 'LICENSE.txt')", "/DDISPLAY_VERSION=$displayVersion",
        "/DFILE_VERSION=$(($version | ForEach-Object { [int]$_ }) -join '.').0", "/DINSTALL_KB=$sizeKb", (Join-Path $PSScriptRoot 'installer.nsi'))
    Assert-Exists $setup 'インストーラー'
    Remove-Folder $work

    Write-Host ''
    Write-Host 'インストーラーができました:' -ForegroundColor Green
    Write-Host "  $setup"
    Write-Host ("  {0:N0} MB / {1:N0} 分" -f ((Get-Item -LiteralPath $setup).Length / 1MB), ((Get-Date) - $begin).TotalMinutes)
    exit 0
} catch {
    Write-Host ''
    Write-Host "インストーラーを作れませんでした: $_" -ForegroundColor Red
    # CI のログが読めない時でも理由が分かるよう、annotation としても出す
    if ($env:GITHUB_ACTIONS) { Write-Host "::error::$(("$_" -replace '%','%25' -replace "`r",'%0D' -replace "`n",'%0A'))" }
    Write-Host $_.ScriptStackTrace -ForegroundColor DarkGray
    exit 1
}
