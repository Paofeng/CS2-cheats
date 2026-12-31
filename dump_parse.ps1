param([string]$Path)
$ErrorActionPreference = 'Stop'
$b = [System.IO.File]::ReadAllBytes($Path)
function U32($o) { [BitConverter]::ToUInt32($b, $o) }
function U64($o) { [BitConverter]::ToUInt64($b, $o) }
$sig = [System.Text.Encoding]::ASCII.GetString($b, 0, 4)
$nStreams = U32 8
$dirRva = U32 12
"sig=$sig streams=$nStreams dir=0x$($dirRva.ToString('X'))"

$streams = @{}
for ($i = 0; $i -lt $nStreams; $i++) {
    $o = $dirRva + $i * 12
    $t = U32 $o; $sz = U32 ($o + 4); $rva = U32 ($o + 8)
    $streams[[int]$t] = @{ Size = $sz; Rva = $rva }
    "stream type=$t size=$sz rva=0x$($rva.ToString('X'))"
}

# module list
$mods = @()
if ($streams.ContainsKey(4)) {
    $r = $streams[4].Rva
    $nmod = U32 $r
    "modules=$nmod"
    for ($i = 0; $i -lt $nmod; $i++) {
        $m = $r + 4 + $i * 108
        $base = U64 $m
        $size = U32 ($m + 8)
        $nameRva = U32 ($m + 20)
        $name = '?'
        if ($nameRva -ne 0 -and ($nameRva + 4) -le $b.Length) {
            $len = U32 $nameRva
            if (($nameRva + 4 + $len) -le $b.Length) { $name = [System.Text.Encoding]::Unicode.GetString($b, $nameRva + 4, $len) }
        }
        $nm = $name
        $bi = $nm.LastIndexOf('\')
        if ($bi -ge 0) { $nm = $nm.Substring($bi + 1) }
        $mods += [pscustomobject]@{ Base = $base; Size = $size; Name = $nm; Full = $name }
    }
    for ($mi = 0; $mi -lt $mods.Count; $mi++) { $mm = $mods[$mi]; "{0:X}-{1:X} {2}" -f $mm.Base, ($mm.Base + $mm.Size), $mm.Name }
}

function FindMod([UInt64]$addr) {
    foreach ($m in $mods) { if ($addr -ge $m.Base -and $addr -lt ($m.Base + $m.Size)) { return $m } }
    return $null
}

# exception stream
$exAddr = [UInt64]0
if ($streams.ContainsKey(6)) {
    $e = $streams[6].Rva
    $tid = U32 $e
    $code = U32 ($e + 8)
    $ea = U64 ($e + 24)
    $exAddr = $ea
    $m = FindMod $ea
    $modName = if ($m) { $m.Name } else { "?" }
    $off = if ($m) { $ea - $m.Base } else { 0 }
    "exception tid=$tid code=0x$($code.ToString('X')) addr=0x$($ea.ToString('X')) -> $modName + 0x$($off.ToString('X'))"
    # faulting thread context
    $ctxSize = U32 ($e + 0xA0)
    $ctxRva = U32 ($e + 0xA4)
    "context size=$ctxSize rva=0x$($ctxRva.ToString('X'))"
    if ($ctxRva -ne 0 -and $ctxSize -ge 0x100) {
        $rip = U64 ($ctxRva + 0xF8)
        $rsp = U64 ($ctxRva + 0x98)
        "rip=0x$($rip.ToString('X')) rsp=0x$($rsp.ToString('X'))"
        # memory ranges
        $ranges = @()
        if ($streams.ContainsKey(9)) {
            $r = $streams[9].Rva
            $nr = U64 $r
            $baseRva = U64 ($r + 8)
            $pos = [int64]$baseRva
            for ($i = 0; $i -lt $nr; $i++) {
                $d = $r + 16 + $i * 16
                $start = U64 $d
                $size = U32 ($d + 8)
                $ranges += [pscustomobject]@{ Start = $start; Size = $size; Off = $pos }
                $pos += $size
            }
        }
        if ($streams.ContainsKey(5)) {
            $r = $streams[5].Rva
            $nr = U32 $r
            for ($i = 0; $i -lt $nr; $i++) {
                $d = $r + 4 + $i * 16
                $start = U64 $d
                $size = U32 ($d + 8)
                $rva = U32 ($d + 12)
                $ranges += [pscustomobject]@{ Start = $start; Size = $size; Off = [int64]$rva }
            }
        }
        "memranges=$($ranges.Count)"
        function ReadMem([UInt64]$addr, [int]$size) {
            foreach ($r in $ranges) {
                if ($addr -ge $r.Start -and ($addr + $size) -le ($r.Start + $r.Size)) {
                    $po = $r.Off + ($addr - $r.Start)
                    $out = New-Object byte[] $size
                    [Array]::Copy($b, [int64]$po, $out, 0, $size)
                    return $out
                }
            }
            return $null
        }
        # stack scan
        $scanStart = $rsp
        $scanSize = 0x400
        $sm = ReadMem $scanStart $scanSize
        if ($sm -ne $null) {
            "--- stack words (module+offset) ---"
            for ($i = 0; $i -lt $scanSize; $i += 8) {
                $v = [BitConverter]::ToUInt64($sm, $i)
                $mm = FindMod $v
                if ($mm) { "{0:X3} 0x{1:X} {2}+0x{3:X}" -f $i, $v, $mm.Name, ($v - $mm.Base) }
            }
        } else { "stack memory not in dump (rsp=0x$($rsp.ToString('X')))" }
        # registers
        "regs: rax=0x{0:X} rbx=0x{1:X} rcx=0x{2:X} rdx=0x{3:X} rsi=0x{4:X} rdi=0x{5:X} rbp=0x{6:X}" -f (U64 ($ctxRva + 0x78)), (U64 ($ctxRva + 0x90)), (U64 ($ctxRva + 0x80)), (U64 ($ctxRva + 0x88)), (U64 ($ctxRva + 0xA8)), (U64 ($ctxRva + 0xB0)), (U64 ($ctxRva + 0xA0))
        "regs2: r8=0x{0:X} r9=0x{1:X} r10=0x{2:X} r11=0x{3:X} r12=0x{4:X} r13=0x{5:X} r14=0x{6:X} r15=0x{7:X}" -f (U64 ($ctxRva + 0xB8)), (U64 ($ctxRva + 0xC0)), (U64 ($ctxRva + 0xC8)), (U64 ($ctxRva + 0xD0)), (U64 ($ctxRva + 0xD8)), (U64 ($ctxRva + 0xE0)), (U64 ($ctxRva + 0xE8)), (U64 ($ctxRva + 0xF0))
    }
}
