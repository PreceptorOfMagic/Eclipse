# Co-op as a plugin

Eclipse's co-op stream as a **host-provider/1** and **session-provider/1** pair for
[Nonary's Streaming SDK](https://github.com/Nonary/Streaming-SDK). The plugin connects to both PCs, joins their HEVC
pictures into one without decoding them, mixes their sound and routes each player's input. The application only sees
one ordinary stream, so any device with a single HEVC decoder can show it: that is what the LG TV needs.

The joining, mixing and input code is Eclipse's own (`stream/video/coop_*`, `session_video.c` and the rest), linked in
unchanged. `coop_shim.c` stands where the application used to be: it defines the player, the UI bus and the controllers
those sources call, and turns them into queues the SDK's session thread empties. `coop_provider.c` is the contract.

The application's side, the request, the reports and the messages are described in
[`src/app/plugins/README.md`](../app/plugins/README.md).

## Building

Part of every build with `-DECLIPSE_STREAMING_PLUGINS=<dir>`. For the TV, `<dir>` comes from
`scripts/plugins/build_manager.sh --out <dir> --webos <toolchain>`; the package then holds the manager in
`lib/backports` and the plugin with its two bindings in `plugins`.

One library, `core.host-provider.eclipse-coop.so`, serves both contracts. It exports only the SDK's entry point. If the
link reports a symbol defined twice, a source file started to use something of the application's: define it in
`coop_shim.c` too, so that the real one is not pulled in.

## What it relies on

- **The application's folder.** Settings, the list of PCs and the pairing keys are read from the folder holding
  `key_dir`, and never written.
- **The application's executable.** The second PC's connection runs in a second process, `<this program>
  --coop-secondary`, because moonlight-common-c keeps one connection per process. It reads the saved settings;
  `COOP_STREAM_FPS` and `COOP_STREAM_KBPS` tell it what the request changed.
- **The encoders of the two PCs.** HEVC, one reference picture, one slice, and *constrained* encoding: prediction must
  not reach outside a PC's own half. Without that the picture is damaged along the join. An Umbra host does it when
  asked (`umbraCoop=1`); a stock host does not.

No picture reaches the application until both PCs are in it. After 15 seconds without one the session ends with an
error. One session at a time.

## Beyond the contract

It also sends a `stats` message once a second (the first PC's connection). The application may ignore it.

## Trying it without a screen

`cmake --build <build> --target eclipse-coop-probe` makes a viewer that writes the joined stream to a file. It takes
the request as JSON and, if wanted, timed input events:

```
ECLIPSE_APP=<build>/moonlight-tv eclipse-coop-probe PLUGINS PRIVATE REQUEST.json 10 out.h265 out.pcm events.txt
```
