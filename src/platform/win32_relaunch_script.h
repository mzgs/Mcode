#ifndef APP_WIN32_RELAUNCH_SCRIPT_H
#define APP_WIN32_RELAUNCH_SCRIPT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

static inline bool app_win32_is_valid_b64(const char *s) {
    if (!s || !s[0]) return false;
    for (const char *p = s; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') || c == '+' || c == '/' || c == '=';
        if (!ok) return false;
    }
    return true;
}

/* Build the PowerShell relaunch script written to <work_dir>\relaunch.ps1.
 * Waits for old_pid to exit, finishes swapping cur_exe if not already swapped
 * in place, removes any .old backup, restarts McodeWorker only after its state
 * actually returns to Ready and a new process PID is observed, and falls back
 * to launching cur_exe directly otherwise. */
static inline bool app_win32_build_relaunch_ps1(unsigned long old_pid,
                                                const char *dat_b64,
                                                int wait_task_iters,
                                                bool unregister_helper_task,
                                                char *out, size_t cap) {
    if (!out || cap == 0) return false;
    out[0] = '\0';
    if (old_pid == 0 || !app_win32_is_valid_b64(dat_b64) || wait_task_iters <= 0) {
        return false;
    }

    const char *cleanup_task = unregister_helper_task
        ? "try { Unregister-ScheduledTask -TaskName 'McodeWorkerRestart' -Confirm:$false -ErrorAction SilentlyContinue } catch {}\r\n"
        : "";

    int n = snprintf(
        out, cap,
        "$ErrorActionPreference = 'SilentlyContinue'\r\n"
        "$old = %lu\r\n"
        "try { Wait-Process -Id $old -Timeout 60 } catch {}\r\n"
        "Start-Sleep -Milliseconds 150\r\n"
        "$f = [Text.Encoding]::UTF8.GetString([Convert]::FromBase64String('%s'))\r\n"
        "$l = [IO.File]::ReadAllLines($f)\r\n"
        "$dec = { param($x) if ($x) { [Text.Encoding]::UTF8.GetString([Convert]::FromBase64String($x)) } else { '' } }\r\n"
        "$s = & $dec $l[0]\r\n"
        "$d = & $dec $l[1]\r\n"
        "$w = & $dec $l[2]\r\n"
        "$a = if ($l.Length -ge 4) { & $dec $l[3] } else { '' }\r\n"
        "$b = if ($l.Length -ge 5) { & $dec $l[4] } else { '' }\r\n"
        "$dn = [IO.Path]::GetFileNameWithoutExtension($d)\r\n"
        "if ($s -and (Test-Path -LiteralPath $s)) {\r\n"
        "  for ($i = 0; $i -lt 30; $i++) {\r\n"
        "    try { Move-Item -LiteralPath $s -Destination $d -Force -ErrorAction Stop; break } catch {\r\n"
        "      try { Copy-Item -LiteralPath $s -Destination $d -Force -ErrorAction Stop; break } catch { Start-Sleep -Milliseconds 500 }\r\n"
        "    }\r\n"
        "  }\r\n"
        "}\r\n"
        "if ($b -and (Test-Path -LiteralPath $b)) {\r\n"
        "  for ($i = 0; $i -lt 10; $i++) {\r\n"
        "    try { Remove-Item -LiteralPath $b -Force -ErrorAction Stop; break } catch { Start-Sleep -Milliseconds 200 }\r\n"
        "  }\r\n"
        "}\r\n"
        "$ok = $false\r\n"
        "try {\r\n"
        "  $t = Get-ScheduledTask -TaskName 'McodeWorker' -ErrorAction Stop\r\n"
        "  $act = $t.Actions | Select-Object -First 1\r\n"
        "  if ($act -and $act.Execute -and ($act.Execute.Trim([char]34) -ieq $d) -and (([string]$act.Arguments).Replace([char]34,'').Trim() -eq $a.Replace([char]34,'').Trim())) {\r\n"
        "    $ready = $false\r\n"
        "    for ($j = 0; $j -lt %d; $j++) {\r\n"
        "      $st = [string](Get-ScheduledTask -TaskName 'McodeWorker').State\r\n"
        "      if ($st -eq 'Ready') { $ready = $true; break }\r\n"
        "      if ($st -eq 'Disabled') { break }\r\n"
        "      Start-Sleep -Milliseconds 250\r\n"
        "    }\r\n"
        "    if ($ready) {\r\n"
        "      $before = @((Get-Process -Name $dn -ErrorAction SilentlyContinue) | ForEach-Object { $_.Id })\r\n"
        "      Start-ScheduledTask -TaskName 'McodeWorker' -ErrorAction Stop\r\n"
        "      for ($k = 0; $k -lt 24; $k++) {\r\n"
        "        $now = @((Get-Process -Name $dn -ErrorAction SilentlyContinue) | ForEach-Object { $_.Id })\r\n"
        "        if (@($now | Where-Object { $before -notcontains $_ }).Count -gt 0) { $ok = $true; break }\r\n"
        "        Start-Sleep -Milliseconds 250\r\n"
        "      }\r\n"
        "    }\r\n"
        "  }\r\n"
        "} catch {}\r\n"
        "if (-not $ok) {\r\n"
        "  $p = New-Object System.Diagnostics.ProcessStartInfo\r\n"
        "  $p.FileName = $d\r\n"
        "  $p.Arguments = $a\r\n"
        "  $p.UseShellExecute = $false\r\n"
        "  $p.CreateNoWindow = $true\r\n"
        "  [System.Diagnostics.Process]::Start($p) | Out-Null\r\n"
        "}\r\n"
        "Remove-Item -LiteralPath $w -Recurse -Force -ErrorAction SilentlyContinue\r\n"
        "%s",
        old_pid, dat_b64, wait_task_iters, cleanup_task);

    if (n <= 0 || (size_t)n >= cap) {
        out[0] = '\0';
        return false;
    }
    return true;
}

/* Build the powershell.exe command line that loads and runs relaunch.ps1
 * without relying on ExecutionPolicy or nested quote escaping. */
static inline bool app_win32_build_relaunch_run_cmd(const char *ps1_b64,
                                                    char *out, size_t cap) {
    if (!out || cap == 0) return false;
    out[0] = '\0';
    if (!app_win32_is_valid_b64(ps1_b64)) return false;

    int n = snprintf(
        out, cap,
        "powershell.exe -NoProfile -NonInteractive -WindowStyle Hidden -Command \""
        "&([scriptblock]::Create([IO.File]::ReadAllText([Text.Encoding]::UTF8.GetString([Convert]::FromBase64String('%s')),[Text.Encoding]::UTF8)))\"",
        ps1_b64);
    if (n <= 0 || (size_t)n >= cap) {
        out[0] = '\0';
        return false;
    }
    return true;
}

/* Build the synchronous powershell.exe command that registers and starts a
 * one-shot McodeWorkerRestart task so svchost.exe runs relaunch.ps1 outside
 * McodeWorker's Task Scheduler Job Object. */
static inline bool app_win32_build_relaunch_task_cmd(const char *ps_exe_b64,
                                                     const char *ps1_b64,
                                                     char *out, size_t cap) {
    if (!out || cap == 0) return false;
    out[0] = '\0';
    if (!app_win32_is_valid_b64(ps_exe_b64) || !app_win32_is_valid_b64(ps1_b64)) {
        return false;
    }

    int n = snprintf(
        out, cap,
        "powershell.exe -NoProfile -NonInteractive -WindowStyle Hidden -Command \""
        "$ErrorActionPreference='Stop';"
        "$q=[char]34;"
        "$exe=[Text.Encoding]::UTF8.GetString([Convert]::FromBase64String('%s'));"
        "$arg='-NoProfile -NonInteractive -WindowStyle Hidden -Command '+$q+'&([scriptblock]::Create([IO.File]::ReadAllText([Text.Encoding]::UTF8.GetString([Convert]::FromBase64String(''%s'')),[Text.Encoding]::UTF8)))'+$q;"
        "$act=New-ScheduledTaskAction -Execute $exe -Argument $arg;"
        "$trg=New-ScheduledTaskTrigger -Once -At (Get-Date).AddYears(10);"
        "$set=New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -StartWhenAvailable -ExecutionTimeLimit ([TimeSpan]::Zero) -MultipleInstances StopExisting;"
        "Register-ScheduledTask -TaskName 'McodeWorkerRestart' -Action $act -Trigger $trg -Settings $set -Force | Out-Null;"
        "Start-ScheduledTask -TaskName 'McodeWorkerRestart'\"",
        ps_exe_b64, ps1_b64);
    if (n <= 0 || (size_t)n >= cap) {
        out[0] = '\0';
        return false;
    }
    return true;
}

#endif
