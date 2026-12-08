# ERVR diagnostics

Build the ERVR DLL from `dev` with the repository’s normal build. In the active
`ERVR.ini`, set `[VR] ShowFpsOverlay=true` to enable headset FPS and the desktop
monitor data feed.

Build the Windows desktop monitor from the repository root and run the resulting
executable while testing ERVR.

```powershell
.\tools\diagnostics\build.ps1
.\build\diagnostics\ERVRFpsMonitor.exe
```

Press Ctrl+Shift+F8 during ERVR to switch both displays between full diagnostics
and a compact view showing fresh stereo FPS. The shortcut stays at the top of
both views.

The headset and desktop readouts show the rate of fresh stereo pairs, panel
refresh, desktop presents, and the last local time at which Meta ASW was observed
for the active game process. The desktop monitor supplies the ASW timestamp to
both views. ASW sampling uses an invisible Meta PC SDK session and requires an
active Quest Link session. `NOT SEEN YET` indicates that valid samples were
received without detecting ASW. `UNKNOWN` indicates that no usable sample was
available.

For a short capture of the raw Meta counters, run
`pwsh -File .\tools\diagnostics\read-live-meta-asw.ps1` during a Quest Link
session. Compare the reported visible PID with the game or SteamVR process.

For a replay pass capture, set `[Experimental] ReplayPassLogSeconds` to a positive
number before launch. The value is the number of gameplay seconds before
capture. Set it to `0` to disable it. The `ERVR_PASS_LOG` environment variable
can override the INI value.
