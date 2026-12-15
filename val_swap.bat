@echo off & chcp 65001 >nul & title VAL Cosmetic Asset Swapper FULL
set "SCRIPT_PATH=%~f0"
powershell -NoProfile -ExecutionPolicy Bypass -Command "$code = [System.IO.File]::ReadAllText($env:SCRIPT_PATH, [System.Text.Encoding]::UTF8); $idx = $code.IndexOf('#__PS_START__'); Invoke-Expression $code.Substring($idx)"
exit /b
#__PS_START__
$ErrorActionPreference = "Stop"
$scriptDir = Split-Path -Parent $env:SCRIPT_PATH
$configPath = Join-Path $scriptDir "val_swap_config.json"

function Load-Config {
    if (Test-Path $configPath) {
        try { return (Get-Content $configPath -Raw -Encoding UTF8 | ConvertFrom-Json) } catch {}
    }
    return [PSCustomObject]@{ paksDir = ""; aesKey = "" }
}

function Save-Config($cfg) {
    [System.IO.File]::WriteAllText($configPath, ($cfg | ConvertTo-Json -Depth 5), [System.Text.Encoding]::UTF8)
}

function Find-ValorantPaks {
    $yamlPath = "C:\ProgramData\Riot Games\Metadata\valorant.live\valorant.live.product_settings.yaml"
    if (Test-Path $yamlPath) {
        $lines = Get-Content $yamlPath -ErrorAction SilentlyContinue
        foreach ($line in $lines) {
            if ($line -match 'product_install_full_path:\s*"?([^"]+)"?') {
                $paks = Join-Path $Matches[1].Trim() "ShooterGame\Content\Paks"
                if (Test-Path $paks) { return $paks }
            }
        }
    }
    foreach ($drv in @("C", "D", "E", "F", "G")) {
        $candidate = "${drv}:\Riot Games\VALORANT\live\ShooterGame\Content\Paks"
        if (Test-Path $candidate) { return $candidate }
    }
    return $null
}

function Parse-HexBytes([string]$hex) {
    $h = $hex.Trim()
    if ($h.StartsWith("0x", [System.StringComparison]::OrdinalIgnoreCase)) { $h = $h.Substring(2) }
    $h = $h -replace '\s+', ''
    if ($h.Length -ne 64) { throw "AES Key phai du 64 ky tu hex (32 bytes / 256-bit)." }
    $bytes = New-Object byte[] 32
    for ($i = 0; $i -lt 32; $i++) {
        $bytes[$i] = [Convert]::ToByte($h.Substring($i * 2, 2), 16)
    }
    return $bytes
}

function Parse-ChunkId([string]$str) {
    $s = $str.Trim().ToLower()
    if ($s.StartsWith("0x")) { return [Convert]::ToUInt64($s.Substring(2), 16) }
    return [Convert]::ToUInt64($s, 10)
}

function Read-FString([System.IO.BinaryReader]$br) {
    $len = $br.ReadInt32()
    if ($len -eq 0) { return "" }
    if ($len -gt 0) {
        $b = $br.ReadBytes($len)
        return [System.Text.Encoding]::UTF8.GetString($b, 0, [Math]::Max(0, $b.Length - 1))
    } else {
        $charCount = -$len
        $b = $br.ReadBytes($charCount * 2)
        return [System.Text.Encoding]::Unicode.GetString($b, 0, [Math]::Max(0, $b.Length - 2))
    }
}

function Read-UtocHeader([System.IO.BinaryReader]$br) {
    $br.BaseStream.Seek(0, [System.IO.SeekOrigin]::Begin) | Out-Null
    $hdr = $br.ReadBytes(144)
    if ($hdr.Length -lt 144) { throw "File .utoc khong du 144 bytes header." }
    $magic = [System.Text.Encoding]::ASCII.GetString($hdr, 0, 16)
    if ($magic -ne "-==--==--==--==-") { throw "Sai UTOC magic: $magic" }

    $version = $hdr[16]
    $headerSize = [BitConverter]::ToUInt32($hdr, 0x14)
    $entryCount = [BitConverter]::ToUInt32($hdr, 0x18)
    $compBlockCount = [BitConverter]::ToUInt32($hdr, 0x1C)
    $compBlockSize = [BitConverter]::ToUInt32($hdr, 0x20)
    $compMethodCount = [BitConverter]::ToUInt32($hdr, 0x24)
    $compMethodLen = [BitConverter]::ToUInt32($hdr, 0x28)
    $dirIndexSize = [BitConverter]::ToUInt32($hdr, 0x30)
    $containerId = [BitConverter]::ToUInt64($hdr, 0x38)
    $containerFlags = $hdr[0x50]
    $perfectHashSeedsCount = [BitConverter]::ToUInt32($hdr, 0x54)
    $withoutPerfectHashCount = [BitConverter]::ToUInt32($hdr, 0x60)

    $off = [int64]$headerSize
    $chunkIdsOffset = $off
    $off += [int64]$entryCount * 12

    $offsetLengthsOffset = $off
    $off += [int64]$entryCount * 10

    if ($version -ge 3) {
        $off += [int64]$perfectHashSeedsCount * 4
        $off += [int64]$withoutPerfectHashCount * 4
    }
    $off += [int64]$compBlockCount * [int64]$compBlockSize
    $off += [int64]$compMethodCount * [int64]$compMethodLen
    $dirIndexOffset = $off
    $off += [int64]$dirIndexSize
    $chunkMetasOffset = $off

    return [PSCustomObject]@{
        Version = $version
        HeaderSize = $headerSize
        EntryCount = $entryCount
        CompBlockCount = $compBlockCount
        DirIndexSize = $dirIndexSize
        DirIndexOffset = $dirIndexOffset
        ContainerId = $containerId
        ContainerFlags = $containerFlags
        ChunkIdsOffset = $chunkIdsOffset
        OffsetLengthsOffset = $offsetLengthsOffset
        ChunkMetasOffset = $chunkMetasOffset
    }
}

function Parse-DirectoryIndex([string]$utocPath, [string]$aesHex) {
    $fs = [System.IO.File]::OpenRead($utocPath)
    try {
        $br = New-Object System.IO.BinaryReader($fs)
        $meta = Read-UtocHeader $br
        if ($meta.DirIndexSize -eq 0) {
            throw "File .utoc khong chua DirectoryIndex (DirIndexSize = 0)."
        }

        $br.BaseStream.Seek($meta.ChunkIdsOffset, [System.IO.SeekOrigin]::Begin) | Out-Null
        $chunkIdsBuf = $br.ReadBytes([int]($meta.EntryCount * 12))

        $br.BaseStream.Seek($meta.DirIndexOffset, [System.IO.SeekOrigin]::Begin) | Out-Null
        $dirBytes = $br.ReadBytes([int]$meta.DirIndexSize)

        $isEncrypted = ($meta.ContainerFlags -band 2) -ne 0
        if ($isEncrypted) {
            if ([string]::IsNullOrWhiteSpace($aesHex)) {
                throw "DirectoryIndex bi ma hoa AES. Hay nhap AES Key o muc [6]."
            }
            $keyBytes = Parse-HexBytes $aesHex
            $aes = [System.Security.Cryptography.Aes]::Create()
            $aes.Mode = [System.Security.Cryptography.CipherMode]::ECB
            $aes.Padding = [System.Security.Cryptography.PaddingMode]::None
            $aes.Key = $keyBytes
            $dec = $aes.CreateDecryptor()
            $dirBytes = $dec.TransformFinalBlock($dirBytes, 0, $dirBytes.Length)
            $aes.Dispose()
        }

        $ms = New-Object System.IO.MemoryStream(, $dirBytes)
        $dbr = New-Object System.IO.BinaryReader($ms)

        $mountPoint = Read-FString $dbr
        $dirCount = $dbr.ReadInt32()
        if ($dirCount -lt 0 -or $dirCount -gt 500000) {
            throw "Giai ma DirectoryIndex that bai (sai AES Key hoac sai format)."
        }

        $dirs = New-Object object[] $dirCount
        for ($i = 0; $i -lt $dirCount; $i++) {
            $dirs[$i] = [PSCustomObject]@{
                NameIdx = $dbr.ReadUInt32()
                FirstChild = $dbr.ReadUInt32()
                NextSibling = $dbr.ReadUInt32()
                FirstFile = $dbr.ReadUInt32()
            }
        }

        $fileCount = $dbr.ReadInt32()
        $files = New-Object object[] $fileCount
        for ($i = 0; $i -lt $fileCount; $i++) {
            $files[$i] = [PSCustomObject]@{
                NameIdx = $dbr.ReadUInt32()
                NextFile = $dbr.ReadUInt32()
                UserData = $dbr.ReadUInt32()
            }
        }

        $strCount = $dbr.ReadInt32()
        $strings = New-Object string[] $strCount
        for ($i = 0; $i -lt $strCount; $i++) {
            $strings[$i] = Read-FString $dbr
        }

        $results = New-Object System.Collections.Generic.List[object]
        $noneIdx = [uint32]::MaxValue

        $stack = New-Object System.Collections.Stack
        if ($dirCount -gt 0) {
            $stack.Push([PSCustomObject]@{ DirIdx = 0; Path = $mountPoint.TrimEnd('/') })
        }

        while ($stack.Count -gt 0) {
            $cur = $stack.Pop()
            $d = $dirs[$cur.DirIdx]
            $curPath = $cur.Path
            if ($cur.DirIdx -ne 0 -and $d.NameIdx -ne $noneIdx -and $d.NameIdx -lt $strCount) {
                $curPath = "$curPath/$($strings[$d.NameIdx])"
            }

            $fIdx = $d.FirstFile
            while ($fIdx -ne $noneIdx -and $fIdx -lt $fileCount) {
                $f = $files[$fIdx]
                $fname = if ($f.NameIdx -lt $strCount) { $strings[$f.NameIdx] } else { "unknown" }
                $tocIdx = $f.UserData
                $cidHex = ""
                $ctype = 0
                if ($tocIdx -lt $meta.EntryCount) {
                    $cpos = [int]$tocIdx * 12
                    $cid = [BitConverter]::ToUInt64($chunkIdsBuf, $cpos)
                    $ctype = $chunkIdsBuf[$cpos + 11]
                    $cidHex = ("0x{0:X16}" -f $cid)
                }
                $results.Add([PSCustomObject]@{
                    Path = "$curPath/$fname"
                    FileName = $fname
                    TocIndex = $tocIdx
                    ChunkId = $cidHex
                    Type = $ctype
                })
                $fIdx = $f.NextFile
            }

            if ($d.NextSibling -ne $noneIdx -and $d.NextSibling -lt $dirCount) {
                $stack.Push([PSCustomObject]@{ DirIdx = $d.NextSibling; Path = $cur.Path })
            }
            if ($d.FirstChild -ne $noneIdx -and $d.FirstChild -lt $dirCount) {
                $stack.Push([PSCustomObject]@{ DirIdx = $d.FirstChild; Path = $curPath })
            }
        }
        return $results
    }
    finally {
        $fs.Close()
    }
}

function Swap-UtocByIndices([string]$utocPath, [array]$indexPairs, [string]$outShadowPath = "") {
    $workPath = $utocPath
    if (-not [string]::IsNullOrWhiteSpace($outShadowPath)) {
        $shadowDir = Split-Path -Parent $outShadowPath
        if (-not (Test-Path $shadowDir)) { New-Item -ItemType Directory -Path $shadowDir -Force | Out-Null }
        Copy-Item -Path $utocPath -Destination $outShadowPath -Force
        $workPath = $outShadowPath
        Write-Host "[SHADOW] Tao ban shadow (file goc giu nguyen): $workPath" -ForegroundColor Cyan
    } else {
        $bakPath = "$utocPath.bak"
        if (-not (Test-Path $bakPath)) {
            Copy-Item -Path $utocPath -Destination $bakPath -Force
            Write-Host "[BACKUP] Da tao: $bakPath" -ForegroundColor Cyan
        }
    }

    $fs = [System.IO.File]::Open($workPath, [System.IO.FileMode]::Open, [System.IO.FileAccess]::ReadWrite)
    try {
        $br = New-Object System.IO.BinaryReader($fs)
        $bw = New-Object System.IO.BinaryWriter($fs)
        $meta = Read-UtocHeader $br
        $swapped = 0

        foreach ($p in $indexPairs) {
            $idxA = [int]$p.srcIdx
            $idxB = [int]$p.dstIdx
            if ($idxA -ge $meta.EntryCount -or $idxB -ge $meta.EntryCount) { continue }

            $posOlA = $meta.OffsetLengthsOffset + [int64]$idxA * 10
            $posOlB = $meta.OffsetLengthsOffset + [int64]$idxB * 10
            $fs.Seek($posOlA, [System.IO.SeekOrigin]::Begin) | Out-Null; $olA = $br.ReadBytes(10)
            $fs.Seek($posOlB, [System.IO.SeekOrigin]::Begin) | Out-Null; $olB = $br.ReadBytes(10)
            $fs.Seek($posOlA, [System.IO.SeekOrigin]::Begin) | Out-Null; $bw.Write($olB)
            $fs.Seek($posOlB, [System.IO.SeekOrigin]::Begin) | Out-Null; $bw.Write($olA)

            $posMetaA = $meta.ChunkMetasOffset + [int64]$idxA * 33
            $posMetaB = $meta.ChunkMetasOffset + [int64]$idxB * 33
            if (($posMetaA + 33 -le $fs.Length) -and ($posMetaB + 33 -le $fs.Length)) {
                $fs.Seek($posMetaA, [System.IO.SeekOrigin]::Begin) | Out-Null; $mA = $br.ReadBytes(33)
                $fs.Seek($posMetaB, [System.IO.SeekOrigin]::Begin) | Out-Null; $mB = $br.ReadBytes(33)
                $fs.Seek($posMetaA, [System.IO.SeekOrigin]::Begin) | Out-Null; $bw.Write($mB)
                $fs.Seek($posMetaB, [System.IO.SeekOrigin]::Begin) | Out-Null; $bw.Write($mA)
            }
            $swapped++
        }
        $bw.Flush()
        Write-Host "[OK] Da swap $swapped cap asset thanh cong." -ForegroundColor Green
    }
    finally {
        $fs.Close()
    }
}

function Swap-UtocByChunkIds([string]$utocPath, [array]$pairs, [string]$outShadowPath = "") {
    $fs = [System.IO.File]::OpenRead($utocPath)
    try {
        $br = New-Object System.IO.BinaryReader($fs)
        $meta = Read-UtocHeader $br
        $br.BaseStream.Seek($meta.ChunkIdsOffset, [System.IO.SeekOrigin]::Begin) | Out-Null
        $buf = $br.ReadBytes([int]($meta.EntryCount * 12))
    } finally { $fs.Close() }

    $idxPairs = New-Object System.Collections.Generic.List[object]
    foreach ($p in $pairs) {
        $sId = Parse-ChunkId $p.source
        $dId = Parse-ChunkId $p.target
        $ctype = $p.type
        $sList = @()
        $dList = @()
        for ($i = 0; $i -lt $meta.EntryCount; $i++) {
            $pos = $i * 12
            $cid = [BitConverter]::ToUInt64($buf, $pos)
            $ct = $buf[$pos + 11]
            if ($null -eq $ctype -or $ct -eq [byte]$ctype) {
                if ($cid -eq $sId) { $sList += $i }
                if ($cid -eq $dId) { $dList += $i }
            }
        }
        $cnt = [Math]::Min($sList.Count, $dList.Count)
        for ($k = 0; $k -lt $cnt; $k++) {
            $idxPairs.Add([PSCustomObject]@{ srcIdx = $sList[$k]; dstIdx = $dList[$k] })
            Write-Host ("[MATCH] Entry {0} (0x{1:X16}) <-> Entry {2} (0x{3:X16})" -f $sList[$k], $sId, $dList[$k], $dId) -ForegroundColor Cyan
        }
    }
    if ($idxPairs.Count -gt 0) {
        Swap-UtocByIndices $utocPath $idxPairs.ToArray() $outShadowPath
    } else {
        Write-Host "[WARN] Khong tim thay cap ChunkId nao khop." -ForegroundColor Yellow
    }
}

function Pick-UtocFile([string]$paksDir) {
    $utocs = Get-ChildItem -Path $paksDir -Filter "*.utoc" -File | Sort-Object Length -Descending
    if ($utocs.Count -eq 0) { throw "Khong co file .utoc nao trong $paksDir" }
    for ($i = 0; $i -lt $utocs.Count; $i++) {
        Write-Host ("  ({0}) {1} ({2:N2} MB)" -f $i, $utocs[$i].Name, ($utocs[$i].Length / 1MB))
    }
    $idx = [int](Read-Host "Chon so thu tu file .utoc")
    return $utocs[$idx].FullName
}

function Restore-AllBackups([string]$paksDir) {
    $baks = Get-ChildItem -Path $paksDir -Filter "*.utoc.bak" -File
    if ($baks.Count -eq 0) {
        Write-Host "[INFO] Khong co file .utoc.bak nao trong $paksDir" -ForegroundColor Yellow
        return
    }
    foreach ($bak in $baks) {
        $orig = $bak.FullName.Substring(0, $bak.FullName.Length - 4)
        Copy-Item -Path $bak.FullName -Destination $orig -Force
        Write-Host "[RESTORE] $orig" -ForegroundColor Green
    }
}

# --- KHOI TAO ---
$cfg = Load-Config
if ([string]::IsNullOrWhiteSpace($cfg.paksDir) -or -not (Test-Path $cfg.paksDir)) {
    $detected = Find-ValorantPaks
    if ($detected) {
        $cfg.paksDir = $detected
        Save-Config $cfg
    }
}

while ($true) {
    Clear-Host
    Write-Host "==========================================================" -ForegroundColor Cyan
    Write-Host "      VAL COSMETIC ASSET SWAPPER - FULL LOCAL EDITION     " -ForegroundColor Cyan
    Write-Host "==========================================================" -ForegroundColor Cyan
    Write-Host ("Paks Dir : {0}" -f $(if ($cfg.paksDir) { $cfg.paksDir } else { "[CHUA CAU HINH]" })) -ForegroundColor White
    Write-Host ("AES Key  : {0}" -f $(if ($cfg.aesKey) { "Da luu (" + $cfg.aesKey.Substring(0, [Math]::Min(10, $cfg.aesKey.Length)) + "...)" } else { "[CHUA CO - Chi can khi tim theo ten]" })) -ForegroundColor White
    Write-Host "----------------------------------------------------------"
    Write-Host "[1] Quet & Tim Asset / ChunkId theo ten (Vandal, Prime, Knife...)"
    Write-Host "[2] Auto-Swap theo ten Skin / Tu khoa (ghep cap tu dong)"
    Write-Host "[3] Swap thu cong theo ChunkId (Source <-> Target)"
    Write-Host "[4] Swap hang loat tu file swap_preset.json"
    Write-Host "[5] Khoi phuc toan bo .utoc goc tu .bak"
    Write-Host "[6] Cai dat duong dan Paks & AES Key"
    Write-Host "[7] Xuat Shadow .utoc + shadow_config.ini (Khong sua file goc tren dia)"
    Write-Host "[8] Ghi cau hinh Registry cho Kernel Minifilter (ShadowUtocFilter.sys)"
    Write-Host "[0] Thoat"
    $choice = Read-Host "Chon chuc nang"

    try {
        switch ($choice) {
            "1" {
                $utocPath = Pick-UtocFile $cfg.paksDir
                Write-Host "[*] Dang doc DirectoryIndex..." -ForegroundColor Cyan
                $entries = Parse-DirectoryIndex $utocPath $cfg.aesKey
                Write-Host ("[OK] Da tai {0} assets." -f $entries.Count) -ForegroundColor Green
                $kw = Read-Host "Nhap tu khoa tim kiem (vd: Vandal_Prime hoac Reaver)"
                $matched = $entries | Where-Object { $_.Path -like "*$kw*" }
                Write-Host ("Tim thay {0} ket qua (hien thi toi da 40):" -f $matched.Count) -ForegroundColor Yellow
                $matched | Select-Object -First 40 | ForEach-Object {
                    Write-Host ("  [{0}] {1} -> {2}" -f $_.Type, $_.ChunkId, $_.Path)
                }
                $saveCsv = Read-Host "Luu toan bo danh sach tim duoc ra file CSV? (y/n)"
                if ($saveCsv -eq "y") {
                    $csvOut = Join-Path $scriptDir "asset_search_result.csv"
                    $matched | Export-Csv -Path $csvOut -NoTypeInformation -Encoding UTF8
                    Write-Host "[OK] Da xuat: $csvOut" -ForegroundColor Green
                }
                Pause
            }
            "2" {
                $utocPath = Pick-UtocFile $cfg.paksDir
                Write-Host "[*] Dang doc DirectoryIndex..." -ForegroundColor Cyan
                $entries = Parse-DirectoryIndex $utocPath $cfg.aesKey
                $srcKw = Read-Host "Nhap tu khoa Skin GOC (Source, vd: Guns/Rifles/AK/Default)"
                $dstKw = Read-Host "Nhap tu khoa Skin DICH (Target, vd: Guns/Rifles/AK/Prime)"

                $srcFiles = $entries | Where-Object { $_.Path -like "*$srcKw*" }
                $dstFiles = $entries | Where-Object { $_.Path -like "*$dstKw*" }

                Write-Host ("Source tim thay: {0} files | Target tim thay: {1} files" -f $srcFiles.Count, $dstFiles.Count) -ForegroundColor Cyan

                $pairs = New-Object System.Collections.Generic.List[object]
                foreach ($sf in $srcFiles) {
                    $suffix = $sf.FileName -replace '^.*?(Mesh|Mat|MI|Tex|Diffuse|Normal|MRA|Anim|SkeletalMesh)', '$1'
                    $matchDst = $dstFiles | Where-Object { $_.FileName -eq $sf.FileName -or ($suffix.Length -ge 3 -and $_.FileName -like "*$suffix*") } | Select-Object -First 1
                    if ($matchDst) {
                        Write-Host ("  [PAIR] {0} <-> {1}" -f $sf.FileName, $matchDst.FileName) -ForegroundColor Gray
                        $pairs.Add([PSCustomObject]@{ srcIdx = $sf.TocIndex; dstIdx = $matchDst.TocIndex })
                    }
                }
                if ($pairs.Count -eq 0) {
                    Write-Host "[WARN] Khong tu dong ghep duoc cap nao. Hay dung muc [1] lay ChunkId roi swap bang [3] hoac [4]." -ForegroundColor Yellow
                } else {
                    $ok = Read-Host ("Xac nhan swap {0} cap tren? (y/n)" -f $pairs.Count)
                    if ($ok -eq "y") {
                        Swap-UtocByIndices $utocPath $pairs.ToArray()
                    }
                }
                Pause
            }
            "3" {
                $utocPath = Pick-UtocFile $cfg.paksDir
                $src = Read-Host "Nhap Source ChunkId (vd 0x1A2B3C4D5E6F0001)"
                $dst = Read-Host "Nhap Target ChunkId (vd 0x9F8E7D6C5B4A0001)"
                $ctypeIn = Read-Host "Loc EIoChunkType (Enter de bo qua, hoac nhap 1 / 3)"
                $ctype = if ([string]::IsNullOrWhiteSpace($ctypeIn)) { $null } else { [int]$ctypeIn }
                Swap-UtocByChunkIds $utocPath @([PSCustomObject]@{ source = $src; target = $dst; type = $ctype })
                Pause
            }
            "4" {
                $presetPath = Join-Path $scriptDir "swap_preset.json"
                if (-not (Test-Path $presetPath)) {
                    $presetPath = (Read-Host "Nhap duong dan file preset JSON").Trim('"')
                }
                $json = Get-Content $presetPath -Raw -Encoding UTF8 | ConvertFrom-Json
                $utocPath = if ($json.utoc) { Join-Path $cfg.paksDir $json.utoc } else { Pick-UtocFile $cfg.paksDir }
                Swap-UtocByChunkIds $utocPath $json.pairs
                Pause
            }
            "5" {
                Restore-AllBackups $cfg.paksDir
                Pause
            }
            "6" {
                $newPaks = Read-Host ("Nhap duong dan Paks moi (Enter de giu [{0}])" -f $cfg.paksDir)
                if (-not [string]::IsNullOrWhiteSpace($newPaks)) { $cfg.paksDir = $newPaks.Trim('"') }
                $newAes = Read-Host "Nhap AES Key 64 ky tu hex (Enter de giu nguyen)"
                if (-not [string]::IsNullOrWhiteSpace($newAes)) { $cfg.aesKey = $newAes.Trim() }
                Save-Config $cfg
                Write-Host "[OK] Da luu cau hinh vao $configPath" -ForegroundColor Green
                Pause
            }
            "7" {
                $presetPath = Join-Path $scriptDir "swap_preset.json"
                if (-not (Test-Path $presetPath)) {
                    $presetPath = (Read-Host "Nhap duong dan file preset JSON").Trim('"')
                }
                $json = Get-Content $presetPath -Raw -Encoding UTF8 | ConvertFrom-Json
                $utocPath = if ($json.utoc) { Join-Path $cfg.paksDir $json.utoc } else { Pick-UtocFile $cfg.paksDir }
                $utocName = Split-Path -Leaf $utocPath
                $shadowOut = Join-Path (Join-Path $scriptDir "shadow_paks") ($utocName + ".swapped")
                Swap-UtocByChunkIds $utocPath $json.pairs $shadowOut

                $iniContent = "[Shadow]`r`nTargetUtoc=$utocName`r`nShadowUtocPath=$shadowOut`r`nRedirectAfterOpen=1`r`n"
                $iniPath = Join-Path $scriptDir "shadow_config.ini"
                [System.IO.File]::WriteAllText($iniPath, $iniContent, [System.Text.Encoding]::ASCII)
                Write-Host "[OK] Da ghi $iniPath de dung voi libshadow_utoc_hook.dll" -ForegroundColor Green
                Pause
            }
            "8" {
                $regPath = "HKLM:\SYSTEM\CurrentControlSet\Services\ShadowUtocFilter\Parameters"
                if (-not (Test-Path $regPath)) {
                    New-Item -Path $regPath -Force | Out-Null
                }
                $utocName = Read-Host "Nhap ten TargetUtoc (mac dinh: pakchunk0-WindowsClient.utoc)"
                if ([string]::IsNullOrWhiteSpace($utocName)) { $utocName = "pakchunk0-WindowsClient.utoc" }
                $defaultShadow = Join-Path (Join-Path $scriptDir "shadow_paks") ($utocName + ".swapped")
                $shadowWinPath = Read-Host ("Nhap duong dan .utoc.swapped (Enter de dung [{0}])" -f $defaultShadow)
                if ([string]::IsNullOrWhiteSpace($shadowWinPath)) { $shadowWinPath = $defaultShadow }
                $shadowWinPath = $shadowWinPath.Trim('"')
                $ntShadowPath = if ($shadowWinPath.StartsWith("\??\")) { $shadowWinPath } else { "\??\$shadowWinPath" }
                $redirAfter = Read-Host "RedirectAfterOpen (mac dinh: 1)"
                if ([string]::IsNullOrWhiteSpace($redirAfter)) { $redirAfter = 1 }

                Set-ItemProperty -Path $regPath -Name "TargetUtoc" -Value $utocName -Type String
                Set-ItemProperty -Path $regPath -Name "ShadowUtocPath" -Value $ntShadowPath -Type String
                Set-ItemProperty -Path $regPath -Name "RedirectAfterOpen" -Value ([int]$redirAfter) -Type DWord
                Write-Host "[OK] Da ghi Registry: $regPath" -ForegroundColor Green
                Write-Host "     TargetUtoc        = $utocName"
                Write-Host "     ShadowUtocPath    = $ntShadowPath"
                Write-Host "     RedirectAfterOpen = $redirAfter"
                Pause
            }
            "0" { exit 0 }
        }
    }
    catch {
        Write-Host "[ERR] $_" -ForegroundColor Red
        Pause
    }
}
