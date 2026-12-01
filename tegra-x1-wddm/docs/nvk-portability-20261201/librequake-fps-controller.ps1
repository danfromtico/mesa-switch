param([Parameter(Mandatory)][string]$Root)
$ErrorActionPreference='Stop';$ProgressPreference='SilentlyContinue'
. "$Root\TrialCommon.ps1"

function Get-Digest($p){Digest $p}
function Require-Hash($p,$h){if((Digest $p) -ne $h){throw "Hash mismatch: $p"}}
function Check-Recovery { $profile=Get-Content ($Root+'\baseline-profile.json') -Raw|ConvertFrom-Json;RequireProfile $base $profile.components }
function ReportState {
 $s=State;$s['dir']=$s.directory;$s['persistent']=$s.permanent;$s['oneTime']=$s.one_time;$s['latest_system']=$s.last_system;return $s
}

$enc=[Text.UTF8Encoding]::new($false)
function W($p,$o){[IO.File]::WriteAllText($p,($o|ConvertTo-Json -Depth 14),$enc)}
Check-Recovery;$start=ReportState
$t=Get-Content "$Root\trial-profile.json" -Raw -Encoding UTF8|ConvertFrom-Json
$expected=Get-Content "$Root\game-start.json" -Raw -Encoding UTF8|ConvertFrom-Json
if($start.boot -ne $expected.boot -or $start.code -ne 0 -or $start.dir -ne $t.dir -or $start.persistent -or !$start.oneTime -or $start.token -ne 0){throw 'Wrong one-time candidate'}
$meta=Get-Content "$Root\game-fixture.json" -Raw -Encoding UTF8|ConvertFrom-Json
$exe="$Root\game\x64\fteqw64.exe";Require-Hash $exe $meta.files.'x64/fteqw64.exe'
if([Diagnostics.Process]::GetProcessesByName('fteqw64').Count){throw 'An existing game is running'}
$out="$Root\observed-fps";if(Test-Path $out){throw 'Existing game observation'};[void][IO.Directory]::CreateDirectory($out)
Add-Type -AssemblyName System.Drawing;Add-Type -AssemblyName System.Windows.Forms
Add-Type @'
using System;using System.Runtime.InteropServices;
public static class Q27Game {
 [StructLayout(LayoutKind.Sequential)] public struct Rect {public int L,T,R,B;}
 [StructLayout(LayoutKind.Sequential)] public struct Point {public int X,Y;}
 [DllImport("user32.dll",CharSet=CharSet.Unicode)] static extern IntPtr FindWindowEx(IntPtr p,IntPtr a,string c,string t);
 [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr w,out uint p);
 [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr w,out Rect r);
 [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr w,out Rect r);
 [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr w,ref Point p);
 [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr w);
 [DllImport("user32.dll")] public static extern bool IsIconic(IntPtr w);
 [DllImport("user32.dll")] public static extern bool MoveWindow(IntPtr w,int x,int y,int a,int b,bool redraw);
 [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr w,uint m,IntPtr a,IntPtr b);
 [DllImport("user32.dll",EntryPoint="MapVirtualKeyW")] public static extern uint MapVirtualKey(uint code,uint mapType);
 public static IntPtr KeyMessage(uint key,bool up){uint scan=MapVirtualKey(key,4);if((scan&255)==0)throw new InvalidOperationException("No keyboard scan code");long bits=1|((long)(scan&255)<<16);if((scan&0xff00)==0xe000)bits|=1L<<24;if(up)bits|=3L<<30;return new IntPtr(bits);}

 public static IntPtr Find(uint id){IntPtr w=IntPtr.Zero;while((w=FindWindowEx(IntPtr.Zero,w,"FTED3D11QUAKE",null))!=IntPtr.Zero){uint p;GetWindowThreadProcessId(w,out p);if(p==id)return w;}return IntPtr.Zero;}
}
'@
function Capture($name,$window){
 if($window -ne [IntPtr]::Zero){$rect=[Q27Game+Rect]::new();$point=[Q27Game+Point]::new();if(![Q27Game]::GetClientRect($window,[ref]$rect) -or ![Q27Game]::ClientToScreen($window,[ref]$point) -or ![Q27Game]::IsWindowVisible($window) -or [Q27Game]::IsIconic($window)){throw 'Game window not visible'};$width=$rect.R-$rect.L;$height=$rect.B-$rect.T;$x=$point.X;$y=$point.Y}
 else{$rect=[Windows.Forms.Screen]::PrimaryScreen.Bounds;$width=$rect.Width;$height=$rect.Height;$x=$rect.X;$y=$rect.Y}
 if($width -lt 16 -or $height -lt 16){throw 'Empty screenshot rectangle'}
 $bmp=[Drawing.Bitmap]::new($width,$height);$g=[Drawing.Graphics]::FromImage($bmp)
 try{$g.CopyFromScreen($x,$y,0,0,$bmp.Size);$bmp.Save("$out\$name.png",[Drawing.Imaging.ImageFormat]::Png)}finally{$g.Dispose();$bmp.Dispose()}
 return @{name=$name;utc=[DateTime]::UtcNow.ToString('o');width=$width;height=$height;sha=Get-Digest "$out\$name.png"}
}
function Key($window,$key){$down=[Q27Game]::KeyMessage([uint32]$key,$false);$up=[Q27Game]::KeyMessage([uint32]$key,$true);if(![Q27Game]::PostMessage($window,0x100,[IntPtr]$key,$down)){throw 'Key down failed'};Start-Sleep -Milliseconds 80;if(![Q27Game]::PostMessage($window,0x101,[IntPtr]$key,$up)){throw 'Key up failed'};$inputs.Add(@{key=$key;down=$down.ToInt64();up=$up.ToInt64()})}
function GetPowerState {
 return @{PowerLineStatus=[string][Windows.Forms.SystemInformation]::PowerStatus.PowerLineStatus;utc=[DateTime]::UtcNow.ToString('o');performance_comparison=$false}
}

$reason='';$p=$null;$rows=[Collections.Generic.List[object]]::new()
try {
 foreach($name in @('warmup','measure-1','measure-2')) {
  $now=ReportState
  if($now.boot -ne $start.boot -or $now.code -ne 0 -or $now.persistent -or !$now.oneTime -or $now.token -ne 0){throw 'Candidate state changed'}
  foreach($f in @('id1/q4_lq_e0m1.dem','id1/q22a_replay.cfg')){Require-Hash (Join-Path "$Root\game" $f) $meta.files.$f}
  $before=GetPowerState
  $label='nvk-fps-'+$name
  W "$Root\fps-progress.json" @{case=$name;utc=[DateTime]::UtcNow.ToString('o');completed=$rows.Count}
  $pi=[Diagnostics.ProcessStartInfo]::new($exe);$pi.WorkingDirectory="$Root\game\x64";$pi.UseShellExecute=$false;$pi.RedirectStandardOutput=$true;$pi.RedirectStandardError=$true
  $pi.Arguments="-nohome -noupdates -basedir $Root\game -window -width 640 -height 360 +set vid_renderer D3D11 +set vid_fullscreen 0 +set vid_desktopsettings 0 +set cl_maxfps 0 +set cl_idlefps 0 +set cl_yieldcpu 0 +set vid_vsync 0 +set log_name $label +set log_enable 1 +exec q22a_replay.cfg"
  foreach($f in @('TGD3D_FL11_1_APPLICATION','TGD3D_GRAPHICS_SHADER_SHORTCUT','TGD3D_NATIVE_SHADER_IMPORT','TGD3D_SHADER_PROGRAM_INTERNING','TGD3D_RESOURCE_SLICE_REUSE','VK_DRIVER_FILES','VK_ICD_FILENAMES')){$pi.EnvironmentVariables.Remove($f)}
  $pi.EnvironmentVariables['TGD3D_MAX_FPS']='0';$pi.EnvironmentVariables['MESA_SHADER_CACHE_DIR']="$Root\game-cache";$pi.EnvironmentVariables['MESA_SHADER_CACHE_DISABLE']='false'
  $begin=[DateTime]::UtcNow.ToString('o');$p=[Diagnostics.Process]::Start($pi);$null=$p.Handle;$pidGame=$p.Id;$birth=$p.StartTime.ToUniversalTime().ToFileTimeUtc();$so=$p.StandardOutput.ReadToEndAsync();$se=$p.StandardError.ReadToEndAsync()
  $mods=@{};$visible=$false;$shot=$null;$deadline=[DateTime]::UtcNow.AddSeconds(240)
  while(!$p.HasExited -and [DateTime]::UtcNow -lt $deadline){
   $h=[Q27Game]::Find([uint32]$pidGame)
   if($h -ne [IntPtr]::Zero){
    $rect=[Q27Game+Rect]::new()
    if([Q27Game]::GetClientRect($h,[ref]$rect) -and [Q27Game]::IsWindowVisible($h) -and ![Q27Game]::IsIconic($h) -and ($rect.R-$rect.L) -eq 640 -and ($rect.B-$rect.T) -eq 360){$visible=$true}
    if($visible -and !$shot -and $name -eq 'warmup'){$shot=Capture 'timedemo-warmup' $h}
   }
   if($mods.Count -lt 5){
    $p.Refresh()
    try{foreach($m in $p.Modules){if($m.ModuleName -in @('TegraGpuD3DVk.dll','libvulkan_nouveau.dll','tg_nvk_x64.dll','tg_d3d_arm64.dll','tg_d3d_x64.dll','d3d10warp.dll','d3d11.dll','dxgi.dll')){$mods[$m.ModuleName]=@{path=$m.FileName}}}}catch [ComponentModel.Win32Exception]{if(!$p.HasExited){throw}}
   }
   [void]$p.WaitForExit(200)
  }
  $done=$p.HasExited;if(!$done){throw 'Timedemo exceeded 240 seconds'}
  $rc=$p.ExitCode
  [IO.File]::WriteAllText("$out\$name.stdout.txt",$so.Result,$enc);[IO.File]::WriteAllText("$out\$name.stderr.txt",$se.Result,$enc)
  foreach($m in $mods.Values){$m.sha=Get-Digest $m.path}
  foreach($leaf in @('TegraGpuD3DVk.dll','libvulkan_nouveau.dll','tg_nvk_x64.dll')){if($mods[$leaf].path -ine "$($t.dir)\app\$leaf" -or $mods[$leaf].sha -ne $t.components.$leaf){throw "Wrong timedemo module $leaf"}}
  foreach($leaf in @('tg_d3d_arm64.dll','tg_d3d_x64.dll','d3d10warp.dll')){if($mods.ContainsKey($leaf)){throw "Unexpected timedemo module $leaf"}}
  foreach($leaf in @('d3d11.dll','dxgi.dll')){if($mods[$leaf].path -ine "$env:windir\System32\$leaf"){throw 'Timedemo used a different runtime'}}
  $logs=@(@("$Root\game\fte\$label.log","$Root\game\id1\$label.log")|Where-Object{Test-Path $_})
  if($logs.Count -ne 1){throw 'Timedemo log missing or ambiguous'}
  $text=[IO.File]::ReadAllText($logs[0]);[IO.File]::WriteAllText("$out\$name.engine.log",$text,$enc)
  $match=[regex]::Matches($text,'(?im)(\d+) frames\s+([\d.]+) seconds\s+([\d.]+) fps')
  if($match.Count -ne 1){throw 'Timedemo FPS result missing or ambiguous'}
  $engine=@{frames=[int]$match[0].Groups[1].Value;seconds=[double]::Parse($match[0].Groups[2].Value,[Globalization.CultureInfo]::InvariantCulture);fps=[double]::Parse($match[0].Groups[3].Value,[Globalization.CultureInfo]::InvariantCulture)}
  foreach($setting in @('cl_maxfps','cl_idlefps','cl_yieldcpu','vid_vsync')){if(!$text.Contains('"'+$setting+'" is "0"')){throw 'Frame cap setting not confirmed'}}
  if(!$visible -or $rc -ne 0 -or !$text.Contains('Q22A_TIMEDEMO_END') -or !$text.Contains('D3D11 Feature level:') -or $engine.frames -le 0){throw 'Timedemo incomplete or wrong rendering mode'}
  $after=GetPowerState
  $row=@{name=$name;measurement=($name -ne 'warmup');engine=$engine;begin=$begin;end=[DateTime]::UtcNow.ToString('o');pid=$pidGame;birth=$birth;finished=$done;exit=$rc;visible=$visible;width=640;height=360;modules=$mods;before_power=$before;after_power=$after;fps_cap=0;vsync=0;screenshot=$shot;boot=$start.boot}
  W "$out\$name.json" $row;$rows.Add($row);$p.Dispose();$p=$null
 }
}catch{$reason=($_|Out-String)}finally{
 if($p){if(!$p.HasExited){$p.Kill();$p.WaitForExit()};$p.Dispose()}
}
$finish=ReportState
$events=@(Get-WinEvent -LogName System -FilterXPath "*[System[EventRecordID > $($start.latest_system) and (EventID=12 or EventID=1074 or EventID=41 or EventID=6008 or EventID=1001 or EventID=4101 or EventID=2004)]]" -ErrorAction SilentlyContinue|ForEach-Object{@{id=$_.Id;record=$_.RecordId;provider=$_.ProviderName}})
W "$out\result.json" @{start=$start;finish=$finish;error=$reason;events=$events;cases=$rows.ToArray();method='FTE fixed recorded demo q4_lq_e0m1, one warmup then two measured runs';power_policy_changed=$false;realtime_etw=$false;performance_comparison=$false}
Add-Type -AssemblyName System.IO.Compression.FileSystem
$archive="$Root\game-fps.zip";[IO.Compression.ZipFile]::CreateFromDirectory($out,$archive,[IO.Compression.CompressionLevel]::Fastest,$false)
W "$Root\fps-terminal.tmp" @{boot=$finish.boot;code=$finish.code;error=$reason;cases=$rows.Count;sha=Get-Digest $archive;bytes=[IO.FileInfo]::new($archive).Length}
[IO.File]::Move("$Root\fps-terminal.tmp","$Root\fps-terminal.json")
if($reason){exit 1}
