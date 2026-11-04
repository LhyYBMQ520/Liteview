param([string]$Mode, [string]$SourcePath, [string]$Work, [string]$StoreId)
$ErrorActionPreference = 'Stop'
try {
    if ($Mode -eq 'Download') {
        if ($StoreId -cnotmatch '^[a-p]{32}$') { throw 'Invalid store ID.' }
        [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
        $uri = 'https://edge.microsoft.com/extensionwebstorebase/v1/crx?response=redirect&x=id%3D' + $StoreId + '%26installsource%3Dondemand%26uc'
        # The official service sometimes redirects to an HTTP CDN. The host
        # verifies the CRX3 signature and exact publisher ID before extraction.
        $request = [Net.HttpWebRequest]::Create($uri)
        $request.Timeout = 30000; $request.ReadWriteTimeout = 30000; $request.MaximumAutomaticRedirections = 10
        $response = $request.GetResponse()
        try {
            if ($response.ContentLength -gt 104857600) { throw 'Package exceeds 100 MiB.' }
            $inputStream = $response.GetResponseStream()
            $outputStream = [IO.File]::Create((Join-Path $Work 'download.crx'))
            try {
                $buffer = New-Object byte[] 65536
                $size = 0L
                while (($read = $inputStream.Read($buffer, 0, $buffer.Length)) -gt 0) {
                    $size += $read
                    if ($size -gt 104857600) { throw 'Package exceeds 100 MiB.' }
                    $outputStream.Write($buffer, 0, $read)
                }
            } finally { $outputStream.Dispose(); $inputStream.Dispose() }
        } finally { $response.Dispose() }
        exit 0
    }
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $root = [IO.Path]::GetFullPath((Join-Path $Work 'extension')).TrimEnd('\') + '\'
    [IO.Directory]::CreateDirectory($root) | Out-Null
    $seen = New-Object 'System.Collections.Generic.HashSet[string]' ([StringComparer]::OrdinalIgnoreCase)
    $total = 0L
    $count = 0
    function Target([string]$relative, [long]$length) {
        if ([string]::IsNullOrEmpty($relative) -or $relative.Contains(':') -or
            $relative -match '[\x00-\x1f]' -or [IO.Path]::IsPathRooted($relative)) { throw 'Unsafe entry name.' }
        foreach ($part in $relative.Replace('/', '\').Split('\')) {
            if ($part -eq '..' -or $part -eq '.' -or $part.EndsWith('.') -or $part.EndsWith(' ') -or
                $part -match '^(?i:CON|PRN|AUX|NUL|COM[0-9]|LPT[0-9])(?:\.|$)') { throw 'Unsafe entry path.' }
        }
        $path = [IO.Path]::GetFullPath([IO.Path]::Combine($root, $relative))
        if (-not $path.StartsWith($root, [StringComparison]::OrdinalIgnoreCase) -or -not $seen.Add($path)) { throw 'Unsafe or duplicate entry.' }
        $script:count++; $script:total += $length
        if ($script:count -gt 10000 -or $script:total -gt 104857600) { throw 'Extension exceeds 100 MiB or 10000 entries.' }
        return $path
    }
    if ([IO.Path]::GetExtension($SourcePath) -ieq '.json') {
        if ([IO.Path]::GetFileName($SourcePath) -ine 'manifest.json') { throw 'Select manifest.json.' }
        $source = (Get-Item -LiteralPath ([IO.Path]::GetDirectoryName($SourcePath))).FullName
        if ($root.StartsWith($source.TrimEnd('\') + '\', [StringComparison]::OrdinalIgnoreCase)) { throw 'Source cannot contain the import destination.' }
        if (((Get-Item -LiteralPath $source).Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0) { throw 'Links are not supported.' }
        $queue = New-Object 'System.Collections.Generic.Queue[string]'
        $queue.Enqueue($source)
        while ($queue.Count) {
            foreach ($item in Get-ChildItem -LiteralPath $queue.Dequeue() -Force) {
                if (($item.Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0) { throw 'Links are not supported.' }
                $relative = $item.FullName.Substring($source.Length).TrimStart('\')
                $length = if ($item.PSIsContainer) { 0 } else { $item.Length }
                $path = Target $relative $length
                if ($item.PSIsContainer) { [IO.Directory]::CreateDirectory($path) | Out-Null; $queue.Enqueue($item.FullName) }
                else { [IO.File]::Copy($item.FullName, $path, $false) }
            }
        }
    } else {
        if ((Get-Item -LiteralPath $SourcePath).Length -gt 104857600) { throw 'Package exceeds 100 MiB.' }
        $zip = [IO.Compression.ZipFile]::OpenRead($SourcePath)
        try {
            foreach ($entry in $zip.Entries) {
                if ((($entry.ExternalAttributes -shr 16) -band 0xF000) -eq 0xA000 -or
                    ($entry.ExternalAttributes -band 0x400) -ne 0) { throw 'Links are not supported.' }
                $path = Target $entry.FullName $entry.Length
                if ($entry.FullName.EndsWith('/') -or $entry.FullName.EndsWith('\')) { [IO.Directory]::CreateDirectory($path) | Out-Null; continue }
                [IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($path)) | Out-Null
                $inputStream = $entry.Open(); $outputStream = [IO.File]::Create($path)
                try {
                    $buffer = New-Object byte[] 65536
                    $written = 0L
                    while (($read = $inputStream.Read($buffer, 0, $buffer.Length)) -gt 0) {
                        $written += $read
                        if ($written -gt $entry.Length) { throw 'Entry exceeds declared size.' }
                        $outputStream.Write($buffer, 0, $read)
                    }
                    if ($written -ne $entry.Length) { throw 'Truncated archive entry.' }
                } finally { $outputStream.Dispose(); $inputStream.Dispose() }
            }
        } finally { $zip.Dispose() }
    }
    $manifestPath = Join-Path $root 'manifest.json'
    if (-not [IO.File]::Exists($manifestPath)) { throw 'manifest.json must be at the package root.' }
    $manifest = [IO.File]::ReadAllText($manifestPath) | ConvertFrom-Json
    if (-not $manifest.name -or -not $manifest.version -or $manifest.manifest_version -notin @(2, 3)) { throw 'Invalid extension manifest.' }
    if (Test-Path -LiteralPath (Join-Path $Work 'key.txt')) {
        $key = [IO.File]::ReadAllText((Join-Path $Work 'key.txt'))
        $manifest | Add-Member -NotePropertyName key -NotePropertyValue $key -Force
        [IO.File]::WriteAllText($manifestPath, ($manifest | ConvertTo-Json -Depth 100))
    } elseif (-not $manifest.key -and (Test-Path -LiteralPath (Join-Path $Work 'fallback-key.txt'))) {
        $manifest | Add-Member -NotePropertyName key -NotePropertyValue ([IO.File]::ReadAllText((Join-Path $Work 'fallback-key.txt')))
        [IO.File]::WriteAllText($manifestPath, ($manifest | ConvertTo-Json -Depth 100))
    }
    $name = [string]$manifest.name
    if ($name -match '^__MSG_(.+)__$') {
        $messageKey = $Matches[1]
    }
    if ($messageKey -and $manifest.default_locale -match '^[A-Za-z0-9_@-]+$') {
        $messages = Join-Path $root ('_locales\' + $manifest.default_locale + '\messages.json')
        if (Test-Path -LiteralPath $messages) { $name = ([IO.File]::ReadAllText($messages) | ConvertFrom-Json).$messageKey.message }
    }
    $summary = 'Name: ' + $name + "`r`nVersion: " + $manifest.version + "`r`nPermissions: " +
        (@($manifest.permissions) -join ', ') + "`r`nWebsites: " + (@($manifest.host_permissions) -join ', ') +
        "`r`nContent scripts: " + (@($manifest.content_scripts | ForEach-Object { $_.matches }) -join ', ')
    [IO.File]::WriteAllText((Join-Path $Work 'summary.txt'), $summary)
    $popup = $manifest.action.default_popup
    if (-not $popup) { $popup = $manifest.browser_action.default_popup }
    $options = $manifest.options_ui.page
    if (-not $options) { $options = $manifest.options_page }
    foreach ($pair in @(@('popup.txt', $popup), @('options.txt', $options))) {
        $value = [string]$pair[1]
        if ($value -and $value -notmatch '[:\\?#\x00-\x20]' -and $value -notmatch '(^|/)\.\.(/|$)' -and -not $value.StartsWith('/')) {
            [IO.File]::WriteAllText((Join-Path $Work $pair[0]), $value)
        }
    }
    exit 0
} catch {
    [IO.File]::WriteAllText((Join-Path $Work 'error.txt'), $_.Exception.Message)
    exit 1
}
