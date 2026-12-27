# <img width="64" height="64" alt="64x64" src="https://github.com/user-attachments/assets/bfa0f32f-ecb4-4e21-975f-7ab867ed68be" /> HSMAdvisor Plugin for Fusion 360

An unofficial, third-party Fusion 360 plugin that brings
[HSMAdvisor](https://hsmadvisor.com/)'s feeds and speeds calculator into the
Manufacture workspace. Pick a CAM operation, open HSMAdvisor pre-filled with that
tool, and apply the result back to the operation. Similar in spirit to
*HSMAdvisor for Mastercam*.

> **Unofficial plugin.** Made by UnperfektLab. Not supported by HSMAdvisor / Eldar Gerfanov. 
> It only drives your own separately installed, licensed copy of HSMAdvisor through its official DLL SDK.
>
> **Support and feedback:** report a bug in
> [Issues](https://github.com/UnperfektLab/HSMAdvisor-Plugin-for-Fusion-360/issues),
> ask a question or share an idea in
> [Discussions](https://github.com/UnperfektLab/HSMAdvisor-Plugin-for-Fusion-360/discussions),
> or [send an email](mailto:unperfektlab+hsmforfusion@gmail.com).

<p align="center">
  <a href="https://github.com/UnperfektLab/HSMAdvisor-Plugin-for-Fusion-360/releases/latest/download/HSMAdvisor-Plugin-for-Fusion360-Setup.exe">
    <img src="https://img.shields.io/badge/Download-install%20latest-2ea44f?style=for-the-badge" alt="Download the latest installer">
  </a>
  &nbsp;&nbsp;
  <a href="https://github.com/UnperfektLab/HSMAdvisor-Plugin-for-Fusion-360/releases/latest">
    <img src="https://img.shields.io/github/v/release/UnperfektLab/HSMAdvisor-Plugin-for-Fusion-360?style=for-the-badge&label=version&color=blue" alt="Latest release">
  </a>
</p>

<p align="center"><b>Download → run the installer → restart Fusion 360.</b></p>

<img width="700" height="394" alt="HSM" src="https://github.com/user-attachments/assets/8b188a5c-61db-42d0-a51f-7cbe7e6f5a48" />

## Requirements

- Windows 10 (1903+) or Windows 11, 64-bit.
- Autodesk Fusion 360.
- HSMAdvisor 3.2.1 or later, installed and licensed (<https://hsmadvisor.com/download>).

## Install

Click the button above to download the installer and run it. It checks for HSMAdvisor,
copies the add-in into Fusion's add-ins folder, and enables it. Restart Fusion 360; the
**HSMAdvisor Plugin** button appears in the Manufacture workspace, Manage panel
(Milling and Turning tabs).

SmartScreen may warn about an unknown publisher (the installer is not code-signed).
Click **More info → Run anyway**.

Manual install: copy the `HSMAdvisor Plugin` folder into

```
%APPDATA%\Autodesk\Autodesk Fusion 360\API\AddIns\
```

then in Fusion press **Shift+S → Add-Ins → HSMAdvisor Plugin → Run** (tick *Run on Startup*).

## Usage

1. In the Manufacture workspace, select a CAM operation.
2. Click **HSMAdvisor Plugin** in the Manage panel.
3. Choose material and machine in the HSMAdvisor window, click **OK**.
4. Tick which values to apply and click **OK**. The toolpath is regenerated (untick
   *Regenerate toolpath* to skip it).

The apply window shows each value's current (Old) and new value in the same unit, hover
Old to see the operation's expression. Each row remembers whether you left it ticked.

| Operation | Values applied |
|---|---|
| Milling | spindle speed, cutting feed (also entry, exit, transition), plunge and ramp feed, ramp spindle speed, depth of cut, width of cut, ramp type (helix) and angle only when *Circle/Ramp* is enabled in HSMAdvisor |
| Drilling | spindle speed, feed (as plunge feed), peck depth |
| Tapping | spindle speed only (Fusion derives the feed from the thread pitch) |
| Chamfer (2D Chamfer, or 2D Contour with a chamfer tool) | as milling, with chamfer width and tip offset instead of depth and width of cut |

If the tool is in your HSMAdvisor tool library under the same name as its Fusion description
or product id, its saved data is loaded, otherwise HSMAdvisor opens with the tool geometry
from Fusion. For a tap, the thread form is read from the tool's description (UNC, UNF, UNEF,
UNS, UN, or ISO for metric names like *M6x1*). Stick-out is the tool's body length plus any
holder neck no wider than the shank (e.g. a threaded head on a matching neck), see Settings.

**Units.** HSMAdvisor opens in the setup's units, with the tool data in the tool's own units.
Values are written back in the units HSMAdvisor used, and Fusion converts them.

Fusion stays responsive while the HSMAdvisor window is open. The first open in a session
starts HSMAdvisor in the background (a few seconds), later opens are instant.

## Settings

Manage panel drop-down → **HSMAdvisor Plugin Settings**:

- **Include slim holder neck** (on by default): adds the holder segments next to the tool that
  are no wider than **Neck limit** (100-200 % of the shank diameter, default 105 %) to the
  stick-out.
- **Check for updates automatically** (on by default): see **Updates** below.
- **Report a bug** opens a new GitHub issue with the plugin, Fusion and HSMAdvisor versions
  filled in; **Suggest an idea** opens the Ideas discussions. Both need a GitHub account.

All of the plugin's settings, including the last material, machine and apply-window choices,
are kept in `settings.txt` in the add-in folder.

**Updates.** When a newer version is released, the plugin offers it once per session, **Yes**
downloads the installer in your browser. Close Fusion and run it. The check can be turned off
in Settings, where **Check now** checks on demand.

## Troubleshooting

- **"HSMAdvisor could not be started."** HSMAdvisor is not installed or licensed.
  Install it, run it once, then retry.
- **"This integration requires HSMAdvisor 3.2.1 or newer..."** Update HSMAdvisor.
- **"HSMAdvisor already has a dialog open."** Another integration (e.g. Mastercam) has an
  HSMAdvisor dialog open. Close it, then retry.
- **No button.** Enable the add-in: **Shift+S → Add-Ins → HSMAdvisor Plugin → Run**.
  It lives in the Manage panel of the Milling and Turning tabs.
- **"Could not read a valid tool diameter."** Select a milling or drilling operation
  with a tool assigned. Turning tools are not supported.
- **HSMAdvisor window not visible.** It opens separately from Fusion and can end up behind
  it, bring it forward from the taskbar or with Alt+Tab.
- **Wrong thread form for a tap.** Put the standard in the tool's description (e.g.
  *#10-32 UNF*, *M8x1.25*), or pick it in HSMAdvisor.
- **No change on the toolpath.** Regenerate the operation after applying.
- Depth of cut writes the value but never toggles *Multiple Depths*; that stays your choice.

## Build from source

Requires Visual Studio 2022/2026 with the **Desktop development with C++** workload
(MSVC and Windows SDK) and Fusion 360 installed. HSMAdvisor is only needed to run the
add-in. From a PowerShell prompt in the repo root:

```powershell
.\build.ps1              # Release build to "dist\HSMAdvisor Plugin"
.\build.ps1 -Package     # also build the Inno Setup installer
```

`build.ps1` locates Visual Studio automatically. `third_party/` holds HSMAdvisor's native
integration client (headers and `x64/HSMAdvisorIntegration.dll`) and
[nlohmann/json](https://github.com/nlohmann/json) 3.11.3 (MIT).

## How it works

The add-in (`HSMAdvisor Plugin.dll`) talks to your installed HSMAdvisor through
`HSMAdvisorIntegration.dll`, HSMAdvisor's native integration client. It starts HSMAdvisor
in the background when needed and sends it the operation's tool and cut over a local named
pipe. HSMAdvisor shows its calculator in its own process and window, so the dialog renders
correctly and Fusion stays responsive. Clicking OK sends the result back, and the add-in
applies it on Fusion's main thread. HSMAdvisor exits a few seconds after Fusion closes.

The copy of `HSMAdvisorIntegration.dll` that HSMAdvisor installs is used when present, so
the client stays matched to your HSMAdvisor, the copy shipped with the add-in is the
fallback. Nothing from HSMAdvisor is loaded into Fusion's process, and your HSMAdvisor
installation is never modified.

## License

MIT (see `LICENSE`). This is an unofficial, independent add-in, not affiliated with or
supported by HSMAdvisor / Eldar Gerfanov, it requires a separately installed, licensed
copy of HSMAdvisor.

## Credits

- HSMAdvisor © Eldar Gerfanov, HSMAdvisor Inc., <https://hsmadvisor.com/>.
- HSMAdvisor integration client and demo: <https://github.com/swindex/HSMAdvisor.Integration-Demo>.
