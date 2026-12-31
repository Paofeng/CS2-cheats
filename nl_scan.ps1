param(
  [string]$dll = 'C:\Users\Lenovo\Downloads\neverlose.dll',
  [string]$mode = 'str',
  [string]$arg = '',
  [string]$arg2 = ''
)
$ErrorActionPreference = 'Stop'
$b = [IO.File]::ReadAllBytes($dll)
$pe = [BitConverter]::ToInt32($b, 0x3C)
$ns = [BitConverter]::ToUInt16($b, $pe + 6)
$optSize = [BitConverter]::ToUInt16($b, $pe + 20)
$st = $pe + 24 + $optSize
$secs = @()
for ($i = 0; $i -lt $ns; $i++) {
  $o = $st + 40 * $i
  $secs += [pscustomobject]@{
    name = [Text.Encoding]::ASCII.GetString($b, $o, 8).TrimEnd([char]0)
    va   = [BitConverter]::ToUInt32($b, $o + 12)
    vs   = [BitConverter]::ToUInt32($b, $o + 8)
    raw  = [BitConverter]::ToUInt32($b, $o + 20)
    rs   = [BitConverter]::ToUInt32($b, $o + 16)
  }
}
function F2R([long]$off) {
  foreach ($s in $secs) { if ($off -ge $s.raw -and $off -lt ($s.raw + $s.rs)) { return [long]($off - $s.raw + $s.va) } }
  return -1
}
function R2F([long]$rva) {
  foreach ($s in $secs) { if ($rva -ge $s.va -and $rva -lt ($s.va + [Math]::Max($s.vs, $s.rs))) { return [long]($rva - $s.va + $s.raw) } }
  return -1
}
$asc = [Text.Encoding]::GetEncoding(28591).GetString($b)

if ($mode -eq 'str') {
  $p = $asc.IndexOf($arg)
  $count = 0
  while ($p -ge 0 -and $count -lt 20) {
    "HIT off=0x{0:X} rva=0x{1:X}" -f $p, (F2R $p)
    $p = $asc.IndexOf($arg, $p + 1)
    $count++
  }
  if ($count -eq 0) { "not found: $arg" }
}
elseif ($mode -eq 'xref') {
  $tgt = [Convert]::ToInt64($arg, 16)
  foreach ($sec in $secs) {
    if ($sec.name -notmatch '\.text|\.nlui|\.model') { continue }
    $t0 = [int]$sec.raw
    $t1 = [int]($sec.raw + $sec.rs)
    $hits = 0
    for ($i = $t0; $i -lt $t1 - 8; $i++) {
      $p1 = $b[$i]
      if ($p1 -ne 0x8D -and $p1 -ne 0x8B -and $p1 -ne 0x89 -and $p1 -ne 0x3B -and $p1 -ne 0x39 -and $p1 -ne 0xFF -and $p1 -ne 0x0F) { continue }
      $modrm = $b[$i + 1]
      if (($modrm -band 0xC7) -ne 0x05) { continue }
      $disp = [BitConverter]::ToInt32($b, $i + 2)
      $instrRva = [long]($sec.va + ($i - $t0))
      $t = $instrRva + 6 + $disp
      if ($t -eq $tgt) {
        "XREF sec={0} rva=0x{1:X} va=0x{2:X}" -f $sec.name, ($instrRva - 1), (0x180000000 + $instrRva - 1)
        $hits++
        if ($hits -gt 60) { break }
      }
    }
  }
}
elseif ($mode -eq 'call') {
  $tgt = [Convert]::ToInt64($arg, 16)
  foreach ($sec in $secs) {
    if ($sec.name -notmatch '\.text|\.nlui|\.model') { continue }
    $t0 = [int]$sec.raw
    $t1 = [int]($sec.raw + $sec.rs)
    for ($i = $t0; $i -lt $t1 - 5; $i++) {
      if ($b[$i] -ne 0xE8 -and $b[$i] -ne 0xE9) { continue }
      $rel = [BitConverter]::ToInt32($b, $i + 1)
      $instrRva = [long]($sec.va + ($i - $t0))
      if (($instrRva + 5 + $rel) -eq $tgt) {
        "CALL {0} rva=0x{1:X} va=0x{2:X} op={3:X}" -f $sec.name, $instrRva, (0x180000000 + $instrRva), $b[$i]
      }
    }
  }
}
elseif ($mode -eq 'dis') {
  $db = 'C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\MSVC\14.52.37025\bin\Hostx64\x64\dumpbin.exe'
  $rva = [Convert]::ToInt64($arg, 16)
  $sz = [Convert]::ToInt64($arg2, 16)
  $lo = 0x180000000 + $rva
  $hi = $lo + $sz
  $lines = @()
  for ($cur = $lo; $cur -lt $hi; $cur += 0x200) {
    $end = $cur + 0x200
    if ($end -gt $hi) { $end = $hi }
    $o = & $db /disasm ("/range:0x{0:X},0x{1:X}" -f $cur, $end) $dll 2>&1
    $lines += $o | Where-Object { $_ -match '^\s+00000001' }
  }
  $lines
}
elseif ($mode -eq 'func') {
  $rva = [Convert]::ToInt64($arg, 16)
  $off = R2F 0x197E4DC
  $n = 0x31A88 / 12
  for ($i = 0; $i -lt $n; $i++) {
    $o = $off + 12 * $i
    $beg = [BitConverter]::ToUInt32($b, $o)
    $end = [BitConverter]::ToUInt32($b, $o + 4)
    if ($rva -ge $beg -and $rva -lt $end) { "FUNC 0x{0:X} - 0x{1:X} size {2}" -f $beg, $end, ($end - $beg) }
  }
}
