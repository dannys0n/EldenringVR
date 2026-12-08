# AMD frame-generation test

Build ERVR normally from frame-gen-test. Get the signed
[AMD FidelityFX SDK v1.1.4 D3D12 runtime](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/blob/v1.1.4/PrebuiltSignedDLL/amd_fidelityfx_dx12.dll)
and place it beside ERVR.dll. Check that its Authenticode signature is valid
and issued to Advanced Micro Devices. The tested DLL has SHA-256
`12A5081257EC95B0B53AD51B4A87FB3C03F97FE0BBB59F9496968F8D50EF93A6`.

Run Single-frame with the FPS overlay enabled. Press Ctrl+Shift+F9 to
toggle the AMD test while playing. It starts off unless
`[Experimental] ReplayAmdFrameGenProbe=1`. The generated/s readout counts
completed offscreen stereo pairs. The headset continues to show real pairs.
The test uses game colors with placeholder depth and zero motion. Look for
`[amd-framegen]` in ERVR.log for GPU timings, skipped pairs and pixel checks.

To investigate game motion resources, use a separate run with
`ReplayFrameGenGuideCapture=1` and `ReplayPassLogSeconds=8`. This logs shaders
and texture bindings and may slow frames while capturing. Set both options
to zero for performance comparisons.
