# windows-installer.yml の各ステップから読み込む共通処理（PowerShell 7）。
# 写した元（2026-12-08 に取得）:
#   https://invent.kde.org/sysadmin/craft-ci/-/raw/master/gitlab-templates/blocks/windows-base.yml
#   の Run-CraftMaster 関数と、準備・ビルド・パッケージの流れ。

$ErrorActionPreference = 'Stop'

$script:CraftMasterDir = 'C:\CM'
$script:CraftMasterCommit = '8a19d8fcab223b8b27126d98a46ed824b5948665'
$script:CraftTarget = 'windows-mingw_64-gcc'
$script:CraftConfig = Join-Path $env:GITHUB_WORKSPACE '.github/craftmaster/CraftConfig.ini'
$script:CraftRootDir = "C:\CR\$($script:CraftTarget)"

function Show-Disk {
    param([string]$Label)
    Write-Host "=== ディスクの空き（$Label） ==="
    Get-PSDrive -PSProvider FileSystem | Where-Object { $_.Used -ne $null } |
        ForEach-Object { '{0}: 空き {1:N1} GB / 使用 {2:N1} GB' -f $_.Name, ($_.Free / 1GB), ($_.Used / 1GB) } |
        Write-Host
}

function Initialize-CraftMaster {
    if (-not (Test-Path (Join-Path $script:CraftMasterDir 'CraftMaster.py'))) {
        git clone https://invent.kde.org/packaging/craftmaster.git $script:CraftMasterDir
        if ($LASTEXITCODE -ne 0) { throw 'CraftMaster の clone に失敗' }
    }
    git -C $script:CraftMasterDir checkout -f $script:CraftMasterCommit
    if ($LASTEXITCODE -ne 0) { throw 'CraftMaster の checkout に失敗' }
}

# キャッシュから戻した C:\CR の craft へのジャンクションが壊れていたら消す
# （CraftMaster が --setup で張り直す）
function Repair-CraftJunction {
    $link = Join-Path $script:CraftRootDir 'craft'
    if ((Test-Path $link) -and -not (Test-Path (Join-Path $link 'craftenv.ps1'))) {
        Write-Host "壊れたジャンクションを消す: $link"
        cmd /c rmdir "$link"
    }
}

function Run-CraftMaster {
    $python = $env:pythonLocation
    if (-not $python) { throw 'pythonLocation が空（setup-python の後に呼ぶこと）' }
    python (Join-Path $script:CraftMasterDir 'CraftMaster.py') `
        --config $script:CraftConfig `
        --variables "Python=$python" `
        --targets $script:CraftTarget `
        @args
    if ($LASTEXITCODE -ne 0) { throw "CraftMaster が失敗（終了コード $LASTEXITCODE）: $args" }
}

# ブループリントのリポジトリを、設定のコミットに合わせる（--update craft の後に呼ぶ）
function Sync-PinnedBlueprints {
    $rev = (Select-String -Path $script:CraftConfig -Pattern '^craft/craft-blueprints-kde\.revision\s*=\s*(\S+)').Matches[0].Groups[1].Value
    $bp = Join-Path $script:CraftRootDir 'etc\blueprints\locations\craft-blueprints-kde'
    if (-not (Test-Path $bp)) { Write-Host "ブループリントのフォルダが無い: $bp"; return }
    git -C $bp fetch --depth=1 origin $rev
    git -C $bp checkout -f $rev
    if ($LASTEXITCODE -ne 0) { throw "ブループリントを $rev に合わせられない" }
    Write-Host "ブループリント: $(git -C $bp rev-parse HEAD)"
}

function Get-SrcDir {
    return ($env:GITHUB_WORKSPACE -replace '\\', '/')
}
