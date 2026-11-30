<#
.SYNOPSIS
  Windows regression & offline self-test helper for LCKFB SZPI ESP32-S3.

.EXAMPLE
  .\scripts\lckfb-regression.ps1 -SelfTest
  .\scripts\lckfb-regression.ps1 -Capture -DurationSec 60 -Tag "baseline"
  .\scripts\lckfb-regression.ps1 -Compare .\docs\baselines\a.json .\docs\baselines\b.json
#>
param(
  [switch]$SelfTest,
  [switch]$Capture,
  [int]$DurationSec = 60,
  [string]$Tag = 'run',
  [string]$LogPort = '',
  [string]$ConsolePort = '',
  [string[]]$Compare
)

$ErrorActionPreference = 'Stop'
$repoRoot = Split-Path -Parent $PSScriptRoot
$py = 'D:\Espressif\v6.0.1-tools\python\8c19b15\venv\Scripts\python.exe'
$outDir = Join-Path $repoRoot 'docs\baselines'

function Find-Ports {
  $json = & $py -c "import json, serial.tools.list_ports as lp; print(json.dumps([{'dev':p.device,'desc':p.description or '','hwid':p.hwid or ''} for p in lp.comports()]))"
  return ($json | ConvertFrom-Json)
}

if ($Compare -and $Compare.Count -eq 2) {
  $a = Get-Content $Compare[0] -Raw | ConvertFrom-Json
  $b = Get-Content $Compare[1] -Raw | ConvertFrom-Json
  Write-Host "=== Firmware Regression Compare ==="
  Write-Host ("Baseline A: {0} ({1}, {2})" -f $Compare[0], $a.commit, $a.tag)
  Write-Host ("Baseline B: {0} ({1}, {2})" -f $Compare[1], $b.commit, $b.tag)
  Write-Host ""
  $rows = @(
    [pscustomobject]@{ Metric='Wakes count';            A=$a.summary.wakes;                B=$b.summary.wakes }
    [pscustomobject]@{ Metric='Wake queue avg (ms)';    A=$a.summary.wake_queue_avg_ms;    B=$b.summary.wake_queue_avg_ms }
    [pscustomobject]@{ Metric='Wake infer avg (ms)';    A=$a.summary.wake_infer_avg_ms;    B=$b.summary.wake_infer_avg_ms }
    [pscustomobject]@{ Metric='Post-ack wait avg (ms)'; A=$a.summary.post_ack_wait_avg_ms; B=$b.summary.post_ack_wait_avg_ms }
    [pscustomobject]@{ Metric='Calls count';            A=$a.summary.calls;                B=$b.summary.calls }
    [pscustomobject]@{ Metric='Calls with end stats';   A=@($a.calls | Where-Object { $null -ne $_.underrun }).Count; B=@($b.calls | Where-Object { $null -ne $_.underrun }).Count }
    [pscustomobject]@{ Metric='Call live avg (ms)';     A=$a.summary.call_live_avg_ms;     B=$b.summary.call_live_avg_ms }
    [pscustomobject]@{ Metric='Total underruns';        A=$a.summary.total_underruns;      B=$b.summary.total_underruns }
    [pscustomobject]@{ Metric='Total dropped audio';    A=$a.summary.total_dropped;        B=$b.summary.total_dropped }
    [pscustomobject]@{ Metric='Max rx gap (ms)';        A=$a.summary.max_rx_gap_ms;        B=$b.summary.max_rx_gap_ms }
    [pscustomobject]@{ Metric='Max audio loop (ms)';    A=$a.summary.max_loop_ms;          B=$b.summary.max_loop_ms }
  )
  $rows | Format-Table -AutoSize
  exit 0
}

$ports = Find-Ports
if (!$LogPort) {
  $ch = $ports | Where-Object { $_.hwid -match '1A86' -or $_.desc -match 'CH340' } | Select-Object -First 1
  if ($ch) { $LogPort = $ch.dev }
}
if (!$ConsolePort) {
  $usb = $ports | Where-Object { $_.hwid -match '303A' } | Select-Object -First 1
  if ($usb) { $ConsolePort = $usb.dev } else { $ConsolePort = $LogPort }
}

if ($SelfTest) {
  if (!$ConsolePort) { throw "No ESP32 console COM port found." }
  Write-Host "Running offline self-test on $ConsolePort ..."
  @'
import sys, serial, time
port = sys.argv[1]
ser = serial.Serial()
ser.port = port
ser.baudrate = 115200
ser.timeout = 0.3
ser.dtr = False
ser.rts = False
ser.open()
ser.reset_input_buffer()
ser.write(b">selftest\n")
ser.flush()
t0 = time.time()
found = False
while time.time() - t0 < 5.0:
    b = ser.readline()
    if b:
        s = b.decode("utf-8", "replace").rstrip()
        if s.startswith("@selftest") or "selftest:" in s:
            print(s)
            if s.startswith("@selftest"):
                found = True
                break
ser.close()
sys.exit(0 if found else 1)
'@ | & $py - $ConsolePort
  exit $LASTEXITCODE
}

if ($Capture) {
  if (!$LogPort) { throw "No CH340/UART log COM port found." }
  New-Item -ItemType Directory -Force -Path $outDir | Out-Null
  $commit = (git -C $repoRoot rev-parse --short HEAD).Trim()
  $branch = (git -C $repoRoot rev-parse --abbrev-ref HEAD).Trim()
  $ts = Get-Date -Format 'yyyyMMdd-HHmmss'
  $jsonPath = Join-Path $outDir "$ts-$commit-$Tag.json"
  Write-Host "Capturing $DurationSec s from $LogPort (commit=$commit, tag=$Tag) ..."
  @'
import json, re, sys, time, serial

port, duration, out_json, commit, branch, tag = sys.argv[1], int(sys.argv[2]), sys.argv[3], sys.argv[4], sys.argv[5], sys.argv[6]
ser = serial.Serial()
ser.port = port
ser.baudrate = 115200
ser.timeout = 0.25
ser.dtr = False
ser.rts = False
ser.open()

wakes, wake_live, calls_by_id, loops = [], [], {}, []
t0 = time.time()
while time.time() - t0 < duration:
    b = ser.readline()
    if not b:
        continue
    s = b.decode("utf-8", "replace").rstrip()
    m = re.search(r"wake heard.*queue=(\d+) ms infer=(\d+) ms tap_drops=(\d+)", s)
    if m:
        wakes.append({"queue_ms": int(m.group(1)), "infer_ms": int(m.group(2)), "tap_drops": int(m.group(3))})
        print(f"[WAKE] {s}", flush=True)
    m = re.search(r"wake->live timing: ack=(\d+) ms post_ack_wait=(\d+) ms total=(\d+) ms", s)
    if m:
        wake_live.append({"ack_ms": int(m.group(1)), "post_ack_wait_ms": int(m.group(2)), "total_ms": int(m.group(3))})
        print(f"[LIVE] {s}", flush=True)
    m = re.search(r"call ([0-9a-f-]+) live after (\d+) ms", s)
    if m:
        calls_by_id.setdefault(m.group(1), {})["live_ms"] = int(m.group(2))
    m = re.search(r"call ([0-9a-f-]+) ended: .*?(\d+) audio frames played, (\d+) dropped, (\d+) bad audio.*underrun=(\d+) max_rx_gap=(\d+) ms min_avail=(\d+) B", s)
    if m:
        rec = calls_by_id.setdefault(m.group(1), {})
        rec.update({"frames": int(m.group(2)), "dropped": int(m.group(3)), "bad_audio": int(m.group(4)),
                    "underrun": int(m.group(5)), "max_rx_gap_ms": int(m.group(6)), "min_avail_b": int(m.group(7))})
        print(f"[CALL] {s}", flush=True)
    m = re.search(r"call loop summary: cap_fail=(\d+) tx_drop=(\d+) max_loop_ms=(\d+)", s)
    if m:
        loops.append({"cap_fail": int(m.group(1)), "tx_drop": int(m.group(2)), "max_loop_ms": int(m.group(3))})
        print(f"[LOOP] {s}", flush=True)
ser.close()
calls = list(calls_by_id.values())
ended = [call for call in calls if "underrun" in call]

def avg(xs): return round(sum(xs) / len(xs), 1) if xs else 0
data = {
    "timestamp": time.strftime("%Y-%m-%dT%H:%M:%S"),
    "commit": commit, "branch": branch, "tag": tag, "duration_s": duration,
    "wakes": wakes, "wake_live": wake_live, "calls": calls, "loops": loops,
    "summary": {
        "wakes": len(wakes),
        "wake_queue_avg_ms": avg([x["queue_ms"] for x in wakes]),
        "wake_infer_avg_ms": avg([x["infer_ms"] for x in wakes]),
        "post_ack_wait_avg_ms": avg([x["post_ack_wait_ms"] for x in wake_live]),
        "calls": len(calls),
        "calls_with_end_stats": len(ended),
        "call_live_avg_ms": avg([x["live_ms"] for x in calls if "live_ms" in x]),
        "total_underruns": sum(x["underrun"] for x in ended) if ended else None,
        "total_dropped": sum(x["dropped"] for x in ended) if ended else None,
        "max_rx_gap_ms": max((x["max_rx_gap_ms"] for x in ended), default=None),
        "max_loop_ms": max([x.get("max_loop_ms", 0) for x in loops], default=0),
    }
}
with open(out_json, "w", encoding="utf-8") as f:
    json.dump(data, f, indent=2, ensure_ascii=False)
print("Saved baseline:", out_json)
print(json.dumps(data["summary"], indent=2))
'@ | & $py - $LogPort $DurationSec $jsonPath $commit $branch $Tag
  exit $LASTEXITCODE
}

Write-Host "Specify -SelfTest, -Capture, or -Compare <a.json> <b.json>. Run Get-Help .\scripts\lckfb-regression.ps1 -Examples"
