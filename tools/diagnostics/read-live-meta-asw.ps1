$ErrorActionPreference = 'Stop'
Add-Type @'
using System;
using System.Runtime.InteropServices;
using System.Threading;

public static class MetaAswRead {
    [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
    static extern IntPtr LoadLibraryEx(string path, IntPtr file, uint flags);
    [DllImport("kernel32.dll", ExactSpelling=true, CharSet=CharSet.Ansi)]
    static extern IntPtr GetProcAddress(IntPtr library, string name);
    [DllImport("kernel32.dll")]
    static extern bool FreeLibrary(IntPtr library);

    [StructLayout(LayoutKind.Sequential)]
    struct InitParams {
        public uint Flags, RequestedMinor;
        public IntPtr Callback, UserData;
        public uint TimeoutMs;
    }
    [StructLayout(LayoutKind.Sequential, Size=8)] struct Luid { public long Value; }
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] delegate int Init(ref InitParams init);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] delegate int Create(out IntPtr session, out Luid id);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] delegate int Stats(IntPtr session, IntPtr data);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] delegate void Destroy(IntPtr session);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] delegate void Shutdown();

    static T Find<T>(IntPtr runtime, string name) where T : Delegate {
        IntPtr proc = GetProcAddress(runtime, name);
        if (proc == IntPtr.Zero) throw new InvalidOperationException("Missing export: " + name);
        return Marshal.GetDelegateForFunctionPointer<T>(proc);
    }

    public static void Read(string path) {
        IntPtr runtime = LoadLibraryEx(path, IntPtr.Zero, 0x8);
        if (runtime == IntPtr.Zero) throw new System.ComponentModel.Win32Exception(Marshal.GetLastWin32Error());
        IntPtr session = IntPtr.Zero, buffer = IntPtr.Zero;
        bool initialized = false;
        Shutdown shutdown = null;
        Destroy destroy = null;
        try {
            var init = Find<Init>(runtime, "ovr_Initialize");
            var create = Find<Create>(runtime, "ovr_Create");
            var stats = Find<Stats>(runtime, "ovr_GetPerfStats");
            destroy = Find<Destroy>(runtime, "ovr_Destroy");
            shutdown = Find<Shutdown>(runtime, "ovr_Shutdown");
            // Request a backwards-compatible stats ABI and create an invisible
            // session that never submits any frames or requests focus.
            var options = new InitParams { Flags = 0x14, RequestedMinor = 32, TimeoutMs = 3000 };
            int status = init(ref options);
            Console.WriteLine("init={0}", status);
            if (status < 0) return;
            initialized = true;
            Luid id;
            status = create(out session, out id);
            Console.WriteLine("create={0}", status);
            if (status < 0 || session == IntPtr.Zero) return;

            // Five 72-byte SDK compositor-frame stats, followed by the
            // count, dropped flag, adaptive scale, availability and visible PID.
            var clear = new byte[4096];
            buffer = Marshal.AllocHGlobal(clear.Length);
            for (int sample = 0; sample < 12; ++sample) {
                Marshal.Copy(clear, 0, buffer, clear.Length);
                status = stats(session, buffer);
                int count = Marshal.ReadInt32(buffer, 360);
                int visible = Marshal.ReadInt32(buffer, 376);
                Console.Write("{0:HH:mm:ss.fff} result={1} visible_pid={2} samples={3} asw_available={4}",
                              DateTime.Now, status, visible, count, Marshal.ReadByte(buffer, 372));
                if (status >= 0 && count > 0 && count <= 5) {
                    Console.Write(" vsync={0} app_frame={1} active={2} toggles={3} presented={4} failed={5}",
                                  Marshal.ReadInt32(buffer, 0), Marshal.ReadInt32(buffer, 4),
                                  Marshal.ReadByte(buffer, 56), Marshal.ReadInt32(buffer, 60),
                                  Marshal.ReadInt32(buffer, 64), Marshal.ReadInt32(buffer, 68));
                }
                Console.WriteLine();
                if (status < 0) break;
                if (sample < 11) Thread.Sleep(250);
            }
        } finally {
            if (buffer != IntPtr.Zero) Marshal.FreeHGlobal(buffer);
            if (session != IntPtr.Zero && destroy != null) destroy(session);
            if (initialized && shutdown != null) shutdown();
            FreeLibrary(runtime);
        }
    }
}
'@
$relative = 'Support\oculus-runtime\LibOVRRT64_1.dll'
$runtime = Join-Path $env:ProgramFiles "Meta Horizon\$relative"
if (!(Test-Path -LiteralPath $runtime -PathType Leaf)) {
    $runtime = Join-Path $env:ProgramFiles "Oculus\$relative"
}
if (!(Test-Path -LiteralPath $runtime -PathType Leaf)) {
    throw 'The 64-bit Quest Link runtime DLL was not found.'
}
[MetaAswRead]::Read($runtime)
