Eclipse 1.3.8 lets you choose what co-op opens on each PC, sets a PC's volume while you stream from it, and fixes co-op showing only one of the PCs when one of them uses Intel graphics. Use it with **Umbra 0.5.4** on Windows PCs.

## Downloads

| Device | Asset | Notes |
|---|---|---|
| LG webOS TV | `com.aurora.gamestream_1.3.8_arm.ipk` | Install with webOS Dev Manager (Developer Mode). Same app id, so settings and pairings are kept. |
| Windows x64 (installer) | `eclipse-windows-x64-setup-unsigned.exe` | Per-user install, no administrator rights. Upgrades an existing install in place. |
| Windows x64 (portable) | `eclipse-windows-x64-unsigned.zip` | Extract everything and run `moonlight-tv.exe` (inherited executable name). |
| Linux x86_64 | `Eclipse-1.3.8-linux-x86_64.flatpak` | `flatpak install --user --reinstall Eclipse-1.3.8-linux-x86_64.flatpak`. Settings and pairings are kept. |
| NVIDIA SHIELD TV | `eclipse-android.apk` | Sideload with the Downloader app or `adb install`. Signed with the project's release key, so it updates 1.3.7 in place. |

Each asset has a matching `.sha256` file, and `SHA256SUMS` covers everything. Source archives for the exact build are attached.

## What's new

- **Choose the app co-op opens.** The co-op screen has an App row: the same app on both PCs, or a different one on each, such as Steam Big Picture or a game. "Co-op desktop" is still there and works as before. Nothing needs updating on the PCs for this.
- **Volume while streaming.** Set how loud a PC is while you stream from it, and single programs on it, for example a chat program at 30 %. Open it in Settings > Host Settings, or hold OK (or the mouse button) on a computer in the list. The PC's own levels come back when the stream ends. Needs Umbra 0.5.4 for Windows.

## What's fixed

- **Co-op with an Intel PC showed only the other PC.** Both halves of a co-op screen are one picture, so both PCs have to encode it the same way. Intel graphics encode differently from NVIDIA and AMD, and Umbra's shared encoder did not accept Intel. With Umbra 0.5.4 it does, and Eclipse now uses it for every pair with an Intel or AMD graphics card.
- **Co-op no longer carries on with half a picture.** If the two halves cannot be joined, the session ends and says so, instead of showing one PC and leaving the other half empty.
- **Co-op errors show the real reason.** "Error occurred while in streaming" had replaced every specific message, such as the other PC already running a game.
- **A PC can be used in co-op straight after pairing it.** Until Eclipse was closed and opened again, co-op could fail with a PC you had just paired.
- **The co-op screen offers only PCs you have paired,** and this PC. It also listed unpaired ones and duplicates, which could not start.
- **The graphics card no longer has to be entered by hand** for a PC with Umbra 0.5.4: Umbra reports it.

## Tested

- **Windows:** the same two PCs (NVIDIA RTX 4070, and Intel HD 615 with Umbra 0.5.4) with 1.3.7 and with 1.3.8. 1.3.7 showed only the NVIDIA PC; 1.3.8 showed both.
- **LG TV:** beta builds of this code: co-op with the same two PCs, and with a Windows 11 and a Windows 10 PC (both NVIDIA); the same app on both PCs, a desktop on one and an app on the other, resuming and quitting; and the volume of a PC and of one program, set and put back. The released package itself: a PC's volume, and starting co-op with two NVIDIA PCs, both with Umbra (Vibepollo).
- **The released Windows package with Umbra 0.5.4:** co-op with an Intel and an NVIDIA PC, disconnecting and resuming; and a PC's volume.
- **Not tested:** choosing apps with the vertical split, with controllers or with this PC as one of the two; volume when the sound plays on the PC's own speakers; the Linux and SHIELD packages of 1.3.8 (shared code); Intel together with AMD, and newer Intel graphics.

## Known issues

- **A program closed before the stream ends keeps its streaming volume** on that audio device until you change it in Windows' volume mixer.
- **Co-op on small Intel graphics works but is not fast enough to play.** The shared encoder runs on the graphics card's general compute units, and built-in Intel graphics have few. Speed of the encoder alone, with a moving picture and no game running:

  | Half of the screen, each PC | Intel HD 615 (2016, Surface Go) | NVIDIA RTX 2060 SUPER |
  |---|---|---|
  | 1280x720 screen | 18 fps | 350 fps |
  | 1920x1080 screen | 10 fps | 270 fps |
  | 2560x1440 screen | 5 fps | 210 fps |
  | 3840x2160 screen | 2 fps | 100 fps |

  The HD 615 dropped to about half of that once it was hot. Newer and larger Intel graphics have not been measured. If the PC also has an NVIDIA or AMD card, let Umbra use that one (Configuration > Audio/Video > Adapter Name). Ordinary streams from an Intel PC are not affected: they use its video hardware.
- **Resuming co-op at 60 fps with Umbra (Vibepollo) 2.18.9-umbra.1** can show the PCs' normal desktops instead of their halves. Quit co-op and start it again. Umbra 0.5.4 does not have this fault in its code.
- **A locked PC can show an empty half.** Unlock both PCs before starting co-op.
- **Windows packages are unsigned.** Windows SmartScreen may warn. Check the SHA-256 before running.
- The other known issues of [1.3.7](https://github.com/PreceptorOfMagic/Eclipse/releases/tag/eclipse-v1.3.7) still apply.
