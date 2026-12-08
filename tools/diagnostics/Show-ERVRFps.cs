using System;
using System.Diagnostics;
using System.Drawing;
using System.IO;
using System.Text.RegularExpressions;
using System.Windows.Forms;

internal sealed class FpsWindow : Form
{
    private readonly Label readout = new Label();
    private readonly Timer timer = new Timer();
    private readonly MetaAswMonitor asw = new MetaAswMonitor();
    private const string Waiting = "Waiting for ERVR stereo frames...";

    protected override bool ShowWithoutActivation { get { return true; } }

    private FpsWindow()
    {
        Text = "ERVR FPS";
        TopMost = true;
        FormBorderStyle = FormBorderStyle.FixedToolWindow;
        StartPosition = FormStartPosition.Manual;
        ClientSize = new Size(370, 145);
        Rectangle area = Screen.PrimaryScreen.WorkingArea;
        Location = new Point(area.Right - Width - 20, area.Top + 35);
        BackColor = Color.FromArgb(22, 22, 26);
        readout.Dock = DockStyle.Fill;
        readout.Padding = new Padding(12, 8, 8, 0);
        readout.Font = new Font("Segoe UI", 11);
        readout.ForeColor = Color.WhiteSmoke;
        readout.Text = Waiting;
        Controls.Add(readout);
        timer.Interval = 750;
        timer.Tick += delegate { RefreshReading(); };
        timer.Start();
    }


    private void RefreshReading()
    {
        foreach (Process game in Process.GetProcessesByName("eldenring"))
        {
            using (game)
            {
                string path = Path.Combine(Path.GetTempPath(), "ERVR-FPS-" + game.Id + ".txt");
                if (File.GetLastWriteTimeUtc(path) < DateTime.UtcNow.AddSeconds(-4))
                    continue;

                try
                {
                    Match data = Regex.Match(File.ReadAllText(path),
                        @"\A(\d+) (\d+) (\d+)(?:\|([^\r\n|]+))?(?:\|(\d+) (?:\d+ )?([A-Z]+))?\s*\z");
                    if (!data.Success)
                        continue;

                    string panel = data.Groups[3].Value == "0" ? "\u2014" : data.Groups[3].Value;
                    asw.SetGame(game.Id);
                    readout.Text = data.Groups[1].Value + " FPS / " + panel + " Hz" +
                        "\r\nLink ASW last active: " + MetaAswMonitor.ReadStatus(game.Id) +
                        "\r\nDesktop: " + data.Groups[2].Value + " presents/s" +
                        "\r\nMode: " + (data.Groups[4].Success ? data.Groups[4].Value : "Unavailable") +
                        "\r\nAMD test: " + AmdStatus(data);
                    return;
                }
                catch (IOException)
                {
                    return; // Keep the previous reading during a write.
                }
            }
        }
        asw.SetGame(0);
        readout.Text = Waiting;
    }

    private static string AmdStatus(Match data)
    {
        if (!data.Groups[6].Success)
            return "Unavailable";
        string state = data.Groups[6].Value;
        if (state == "SINGLEFRAME")
            return "Waiting for Single-frame";
        return state + "   " + data.Groups[5].Value + " generated/s";
    }

    protected override void Dispose(bool disposing)
    {
        if (disposing) { timer.Dispose(); asw.Dispose(); }
        base.Dispose(disposing);
    }

    [STAThread]
    private static void Main()
    {
        Application.EnableVisualStyles();
        Application.Run(new FpsWindow());
    }
}
