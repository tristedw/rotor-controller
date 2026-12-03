# rotor-server - web panel and N1MM link for the VE7TXK rotor controller
#
# owns the Arduino's COM port and does three things:
#   - serves the control panel on http://<this pc>:8450
#   - listens for N1MM Logger+ turn/stop packets on UDP 12040, the same ones
#     N1MM Rotor takes, so N1MM Rotor isn't needed anymore
#   - broadcasts the heading back to N1MM on UDP 13010
#
# plain PowerShell 5.1, nothing to install. one loop, no threads.

param(
    [string]$Port = 'COM9',
    [int]$Http = 8450,
    [string]$Name = 'rotor'
)

$ErrorActionPreference = 'Continue'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$panelPath = Join-Path $root 'rotor-panel.html'
$prefsPath = Join-Path $root 'rotor-prefs.json'
$logPath = Join-Path $root 'rotor-server.log'

$status = $null
$settings = $null
$events = New-Object System.Collections.Generic.List[object]
$lastN1mm = ''
$serialBuf = ''
$sp = $null
$nextOpen = [DateTime]::MinValue
$nextPoll = [DateTime]::MinValue
$nextCfg = [DateTime]::MinValue
$nextBeat = [DateTime]::MinValue
$lastLine = [DateTime]::MinValue

function Log($m) {
    $t = (Get-Date).ToString('HH:mm:ss')
    $events.Add(@{ t = $t; m = $m })
    while ($events.Count -gt 60) { $events.RemoveAt(0) }
    try { Add-Content -Path $logPath -Value "$(Get-Date -Format s) $m" } catch { }
}

# ---------------------------------------------------------------- serial

function Open-Serial {
    try {
        $p = New-Object System.IO.Ports.SerialPort $Port, 115200, None, 8, One
        $p.Handshake = 'None'
        $p.DtrEnable = $false     # don't reset the Uno every time we connect
        $p.RtsEnable = $false
        $p.ReadTimeout = 50
        $p.WriteTimeout = 200
        $p.NewLine = "`r"
        $p.Open()
        Log "connected to $Port"
        return $p
    } catch {
        return $null
    }
}

function Send-Rotor($cmd) {
    if (-not $sp) { return $false }
    try { $sp.Write("$cmd`r"); return $true } catch { return $false }
}

function Read-Serial {
    if (-not $sp) { return }
    try {
        $n = $sp.BytesToRead
        if ($n -le 0) { return }
        $script:serialBuf += $sp.ReadExisting()
    } catch {
        Log "lost $Port"
        try { $sp.Close() } catch { }
        $script:sp = $null
        $script:status = $null
        return
    }
    while (($i = $script:serialBuf.IndexOf("`n")) -ge 0) {
        $line = $script:serialBuf.Substring(0, $i).Trim()
        $script:serialBuf = $script:serialBuf.Substring($i + 1)
        if (-not $line) { continue }
        $script:lastLine = Get-Date
        if ($line.StartsWith('{"t":"s"')) { $script:status = $line }
        elseif ($line.StartsWith('{"t":"c"')) { $script:settings = $line }
        elseif ($line.StartsWith('{"t":"e"')) {
            if ($line -match '"m":"([^"]*)"') { Log $matches[1] }
        }
    }
}

# ---------------------------------------------------------------- http

$listener = New-Object System.Net.Sockets.TcpListener ([System.Net.IPAddress]::Any), $Http
$listener.Start()

function Json-Str($s) {
    if ($null -eq $s) { return 'null' }
    return '"' + ($s -replace '\\', '\\' -replace '"', '\"') + '"'
}

function State-Json {
    $ev = ($events | ForEach-Object { '{"t":' + (Json-Str $_.t) + ',"m":' + (Json-Str $_.m) + '}' }) -join ','
    $online = if ($sp -and ((Get-Date) - $lastLine).TotalSeconds -lt 3) { 'true' } else { 'false' }
    $s = if ($status) { $status } else { 'null' }
    $c = if ($settings) { $settings } else { 'null' }
    return '{"online":' + $online + ',"port":' + (Json-Str $Port) + ',"name":' + (Json-Str $Name) +
        ',"n1mm":' + (Json-Str $lastN1mm) + ',"s":' + $s + ',"c":' + $c + ',"log":[' + $ev + ']}'
}

function Send-Http($stream, [int]$code, [string]$type, [byte[]]$body) {
    $reason = @{ 200 = 'OK'; 400 = 'Bad Request'; 404 = 'Not Found'; 503 = 'Service Unavailable' }[$code]
    $head = "HTTP/1.1 $code $reason`r`nContent-Type: $type`r`nContent-Length: $($body.Length)`r`n" +
        "Cache-Control: no-store`r`nAccess-Control-Allow-Origin: *`r`nConnection: close`r`n`r`n"
    $h = [Text.Encoding]::ASCII.GetBytes($head)
    $stream.Write($h, 0, $h.Length)
    if ($body.Length) { $stream.Write($body, 0, $body.Length) }
}

function Send-Text($stream, $code, $type, $text) {
    Send-Http $stream $code $type ([Text.Encoding]::UTF8.GetBytes($text))
}

function Query($q) {
    $h = @{}
    if (-not $q) { return $h }
    foreach ($pair in $q.Split('&')) {
        $kv = $pair.Split('=', 2)
        if ($kv.Count -eq 2) { $h[$kv[0]] = [Uri]::UnescapeDataString($kv[1].Replace('+', ' ')) }
    }
    return $h
}

function Serve-Client($client) {
    $client.ReceiveTimeout = 1000
    $client.SendTimeout = 2000
    $stream = $client.GetStream()
    try {
        # read headers, then the body if there is one
        $buf = New-Object byte[] 65536
        $got = 0
        $headEnd = -1
        $deadline = (Get-Date).AddSeconds(2)
        while ($headEnd -lt 0 -and (Get-Date) -lt $deadline) {
            if ($stream.DataAvailable) {
                $got += $stream.Read($buf, $got, $buf.Length - $got)
                $txt = [Text.Encoding]::ASCII.GetString($buf, 0, $got)
                $headEnd = $txt.IndexOf("`r`n`r`n")
            } else { Start-Sleep -Milliseconds 5 }
        }
        if ($headEnd -lt 0) { return }
        $head = $txt.Substring(0, $headEnd)
        $lines = $head.Split("`n")
        $parts = $lines[0].Trim().Split(' ')
        $method = $parts[0]
        $url = $parts[1]
        $len = 0
        foreach ($l in $lines) { if ($l -match '^Content-Length:\s*(\d+)') { $len = [int]$matches[1] } }
        $bodyStart = $headEnd + 4
        while ($got - $bodyStart -lt $len -and (Get-Date) -lt $deadline) {
            if ($stream.DataAvailable) { $got += $stream.Read($buf, $got, $buf.Length - $got) }
            else { Start-Sleep -Milliseconds 5 }
        }
        $body = if ($len -gt 0) { [Text.Encoding]::UTF8.GetString($buf, $bodyStart, [Math]::Min($len, $got - $bodyStart)) } else { '' }

        $path, $qs = $url.Split('?', 2)
        $q = Query $qs

        switch ($path) {
            { $_ -eq '/' -or $_ -eq '/index.html' } {
                if (Test-Path $panelPath) {
                    Send-Http $stream 200 'text/html; charset=utf-8' ([IO.File]::ReadAllBytes($panelPath))
                } else { Send-Text $stream 404 'text/plain' 'rotor-panel.html is missing' }
            }
            '/api/state' { Send-Text $stream 200 'application/json' (State-Json) }
            '/api/cmd' {
                $c = "$($q['c'])".Trim().ToUpper()
                if ($c -notmatch '^[A-Z0-9 ,?]{1,24}$') { Send-Text $stream 400 'application/json' '{"ok":false,"err":"bad command"}'; break }
                $ok = Send-Rotor $c
                if ($c -match '^(CAL|H\d+|P|X |DEF)') { Log "> $c" }
                if ($ok) { Send-Text $stream 200 'application/json' '{"ok":true}' }
                else { Send-Text $stream 503 'application/json' '{"ok":false,"err":"rotor offline"}' }
            }
            '/api/prefs' {
                if ($method -eq 'POST') {
                    try { $null = $body | ConvertFrom-Json; Set-Content -Path $prefsPath -Value $body -Encoding UTF8
                        Send-Text $stream 200 'application/json' '{"ok":true}' }
                    catch { Send-Text $stream 400 'application/json' '{"ok":false}' }
                } else {
                    $p = if (Test-Path $prefsPath) { Get-Content $prefsPath -Raw } else { '{}' }
                    Send-Text $stream 200 'application/json' $p
                }
            }
            default { Send-Text $stream 404 'text/plain' 'not found' }
        }
    } catch {
    } finally {
        try { $stream.Close() } catch { }
        try { $client.Close() } catch { }
    }
}

# ---------------------------------------------------------------- n1mm

$udpIn = $null
try {
    $udpIn = New-Object System.Net.Sockets.UdpClient
    $udpIn.Client.SetSocketOption('Socket', 'ReuseAddress', $true)
    $udpIn.Client.Bind((New-Object System.Net.IPEndPoint ([System.Net.IPAddress]::Any), 12040))
} catch {
    Log 'UDP 12040 busy, close N1MM Rotor'
    $udpIn = $null
}
$udpOut = New-Object System.Net.Sockets.UdpClient
$udpOut.EnableBroadcast = $true
$n1mmTargets = @(
    (New-Object System.Net.IPEndPoint ([System.Net.IPAddress]::Loopback), 13010),
    (New-Object System.Net.IPEndPoint ([System.Net.IPAddress]::Broadcast), 13010)
)

function Xml-Get($xml, $tag) {
    if ($xml -match "<$tag>([^<]*)</$tag>") { return $matches[1] } else { return $null }
}

function Read-N1mm {
    if (-not $udpIn) { return }
    while ($udpIn.Available -gt 0) {
        $ep = New-Object System.Net.IPEndPoint ([System.Net.IPAddress]::Any), 0
        $bytes = $udpIn.Receive([ref]$ep)
        $xml = [Text.Encoding]::UTF8.GetString($bytes)
        $rot = Xml-Get $xml 'rotor'
        $stop = Xml-Get $xml 'stop'
        if ($null -ne $stop) {
            Send-Rotor 'S' | Out-Null
            $script:lastN1mm = "stop $(Get-Date -Format HH:mm:ss)"
            Log 'N1MM: stop'
            continue
        }
        $go = Xml-Get $xml 'goazi'
        if ($null -eq $go) { continue }
        $off = Xml-Get $xml 'offset'
        $deg = [double]::Parse($go, [Globalization.CultureInfo]::InvariantCulture)
        if ($off) { $deg -= [double]::Parse($off, [Globalization.CultureInfo]::InvariantCulture) }
        $deg = (([Math]::Round($deg) % 360) + 360) % 360
        Send-Rotor ('M{0:000}' -f [int]$deg) | Out-Null
        $script:lastN1mm = "go $deg $(Get-Date -Format HH:mm:ss)"
        Log "N1MM: turn to $deg"
    }
}

function Beat-N1mm {
    if (-not $status) { return }
    if ($status -match '"az":(-?[\d.]+)') {
        $az = [double]::Parse($matches[1], [Globalization.CultureInfo]::InvariantCulture)
        $msg = [Text.Encoding]::ASCII.GetBytes(('{0} @ {1}' -f $Name, [int][Math]::Round($az * 10)))
        foreach ($t in $n1mmTargets) { try { $udpOut.Send($msg, $msg.Length, $t) | Out-Null } catch { } }
    }
}

# ---------------------------------------------------------------- main loop

Log "rotor-server up on :$Http"
while ($true) {
    $now = Get-Date
    if (-not $sp -and $now -ge $nextOpen) {
        $sp = Open-Serial
        $nextOpen = $now.AddSeconds(3)
        if ($sp) { $nextCfg = $now }
    }
    Read-Serial
    if ($sp -and $now -ge $nextPoll) { Send-Rotor '?' | Out-Null; $nextPoll = $now.AddMilliseconds(200) }
    if ($sp -and $now -ge $nextCfg) { Send-Rotor '?S' | Out-Null; $nextCfg = $now.AddSeconds(5) }
    if ($now -ge $nextBeat) { Beat-N1mm; $nextBeat = $now.AddMilliseconds(500) }
    Read-N1mm
    while ($listener.Pending()) { Serve-Client ($listener.AcceptTcpClient()) }
    Start-Sleep -Milliseconds 10
}
