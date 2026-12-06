using System;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Runtime.InteropServices;
using System.Threading;

internal sealed class MetaAswMonitor : IDisposable
{
    private const int BufferSize = 4096;
    private readonly Thread worker;
    private volatile bool stopping;
    private volatile int gamePid;
    private int historyPid;
    private bool sawAswStatus;
    private DateTime? lastActive;

    public MetaAswMonitor()
    {
        worker = new Thread(Run) { IsBackground = true };
        worker.Start();
    }

    public void SetGame(int pid) { gamePid = pid; }
    public void Dispose() { stopping = true; }

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)]
    private static extern IntPtr LoadLibraryEx(string path, IntPtr file, uint flags);
    [DllImport("kernel32.dll", CharSet = CharSet.Ansi, ExactSpelling = true)]
    private static extern IntPtr GetProcAddress(IntPtr library, string name);
    [DllImport("kernel32.dll")]
    private static extern bool FreeLibrary(IntPtr library);

    [StructLayout(LayoutKind.Sequential)]
    private struct InitParams
    {
        public uint Flags, RequestedMinor;
        public IntPtr Callback, UserData;
        public uint TimeoutMs;
    }

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate int Initialize(ref InitParams options);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate int Create(out IntPtr session, out long luid);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate int GetStats(IntPtr session, IntPtr data);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate void Destroy(IntPtr session);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate void Shutdown();

    private static T Export<T>(IntPtr library, string name) where T : class
    {
        IntPtr address = GetProcAddress(library, name);
        if (address == IntPtr.Zero) throw new EntryPointNotFoundException(name);
        return (T)(object)Marshal.GetDelegateForFunctionPointer(address, typeof(T));
    }

    private void Run()
    {
        while (!stopping)
        {
            int pid = gamePid;
            if (pid != historyPid)
            {
                historyPid = pid;
                sawAswStatus = false;
                lastActive = null;
            }
            if (pid != 0)
            {
                try { PollSession(pid); }
                catch (EntryPointNotFoundException) { }
                catch (InvalidOperationException) { }
                if (gamePid == pid && !stopping) Publish(pid);
            }
            Thread.Sleep(1000);
        }
    }

    private static bool MetaServerRunning()
    {
        Process[] servers = Process.GetProcessesByName("OVRServer_x64");
        foreach (Process server in servers) server.Dispose();
        return servers.Length != 0;
    }

    private void PollSession(int pid)
    {
        if (!MetaServerRunning()) return;
        string root = Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles);
        string relative = @"Support\oculus-runtime\LibOVRRT64_1.dll";
        string path = Path.Combine(root, "Meta Horizon", relative);
        if (!File.Exists(path)) path = Path.Combine(root, "Oculus", relative);
        IntPtr library = LoadLibraryEx(path, IntPtr.Zero, 8);
        if (library == IntPtr.Zero) return;

        IntPtr session = IntPtr.Zero, data = IntPtr.Zero;
        Shutdown shutdown = null;
        Destroy destroy = null;
        bool initialized = false;
        try
        {
            var init = Export<Initialize>(library, "ovr_Initialize");
            var create = Export<Create>(library, "ovr_Create");
            var stats = Export<GetStats>(library, "ovr_GetPerfStats");
            destroy = Export<Destroy>(library, "ovr_Destroy");
            shutdown = Export<Shutdown>(library, "ovr_Shutdown");
            // Invisible PC SDK client. It neither requests focus nor submits layers.
            var options = new InitParams { Flags = 0x14, RequestedMinor = 32, TimeoutMs = 3000 };
            if (init(ref options) < 0) return;
            initialized = true;
            long luid;
            if (create(out session, out luid) < 0 || session == IntPtr.Zero) return;

            data = Marshal.AllocHGlobal(BufferSize);
            byte[] clear = new byte[BufferSize];
            int previousVsync = -1, previousPid = 0, previousPresented = 0;
            while (!stopping && gamePid == pid)
            {
                Marshal.Copy(clear, 0, data, clear.Length);
                if (stats(session, data) < 0) return;
                // PC SDK ABI: five 72-byte frame records followed by the sample count,
                // availability flag and visible application's process ID.
                int count = Marshal.ReadInt32(data, 360);
                int visiblePid = Marshal.ReadInt32(data, 376);
                int vsync = Marshal.ReadInt32(data, 0);
                int presented = Marshal.ReadInt32(data, 64);
                if (count > 0 && count <= 5 && visiblePid == previousPid && vsync > previousVsync &&
                    Marshal.ReadByte(data, 372) != 0 && IsGameOrSteamVr(visiblePid, pid))
                {
                    sawAswStatus = true;
                    bool observedActive = presented > previousPresented;
                    for (int index = 0; index < count && !observedActive; ++index)
                    {
                        int offset = index * 72;
                        observedActive = Marshal.ReadInt32(data, offset) > previousVsync &&
                            Marshal.ReadByte(data, offset + 56) != 0;
                    }
                    if (observedActive) lastActive = DateTime.Now;
                }
                if (count > 0 && count <= 5)
                {
                    previousVsync = vsync;
                    previousPid = visiblePid;
                    previousPresented = presented;
                }
                if (gamePid == pid && !stopping) Publish(pid);
                Thread.Sleep(250);
            }
        }
        finally
        {
            if (data != IntPtr.Zero) Marshal.FreeHGlobal(data);
            if (session != IntPtr.Zero && destroy != null) destroy(session);
            if (initialized && shutdown != null) shutdown();
            FreeLibrary(library);
        }
    }

    private static bool IsGameOrSteamVr(int visiblePid, int game)
    {
        if (visiblePid == game) return true;
        if (visiblePid <= 0) return false;
        try
        {
            using (Process visible = Process.GetProcessById(visiblePid))
            {
                return visible.ProcessName.Equals("vrserver", StringComparison.OrdinalIgnoreCase) ||
                    visible.ProcessName.Equals("vrcompositor", StringComparison.OrdinalIgnoreCase);
            }
        }
        catch (ArgumentException) { return false; }
        catch (System.ComponentModel.Win32Exception) { return false; }
    }

    public static string StatusPath(int pid)
    {
        return Path.Combine(Path.GetTempPath(), "ERVR-ASW-" + pid + ".txt");
    }

    private void Publish(int pid)
    {
        string value = lastActive.HasValue ? lastActive.Value.ToString("HH:mm:ss", CultureInfo.InvariantCulture) :
            sawAswStatus ? "NOT SEEN YET" : "UNKNOWN";
        try { File.WriteAllText(StatusPath(pid), value); }
        catch (IOException) { }
        catch (UnauthorizedAccessException) { }
    }

    public static string ReadStatus(int pid)
    {
        string path = StatusPath(pid);
        try
        {
            if (DateTime.UtcNow - File.GetLastWriteTimeUtc(path) < TimeSpan.FromSeconds(3))
            {
                string value = File.ReadAllText(path);
                DateTime time;
                if (value == "NOT SEEN YET" || DateTime.TryParseExact(value, "HH:mm:ss",
                    CultureInfo.InvariantCulture, DateTimeStyles.None, out time)) return value;
            }
        }
        catch (IOException) { }
        catch (UnauthorizedAccessException) { }
        return "UNKNOWN";
    }
}
