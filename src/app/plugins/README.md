# Plugins of the streaming SDK

Eclipse can host plugins written for [Nonary's Streaming SDK](https://github.com/Nonary/Streaming-SDK), through the
SDK's own plugin manager (`plugins/capi`). Today it runs one kind: a **session provider**, which takes the place of the
app's own connection. The co-op stream is the reason for it: the provider connects to both PCs, joins their pictures
into one HEVC stream without decoding them, and mixes their sound; the app plays the result and sends input back.

The rest of the app is not involved. Hosts, pairing, the launcher, the decoder, HDR, the sound output, controllers and
the stream menu are the same code with and without a plugin.

## Building

```
scripts/plugins/build_manager.sh --out build/plugin-manager
cmake ... -DECLIPSE_STREAMING_PLUGINS=$PWD/build/plugin-manager
```

Without `ECLIPSE_STREAMING_PLUGINS` (the default) nothing here is compiled and the app has no plugin support. The SDK
is fetched at a pinned commit, never copied into this repository. For Android, `scripts/android/build_apk.sh
--plugins src/coop-plugin/bindings` does all of it, the co-op plugin included.

## Installing

`path_plugins()` names the directory of the plugins that come with the app. For each slot it holds the binding
`<slot>.json` and, beside it, the library `<id>.so` that the binding names:

| Platform | Directory |
|---|---|
| Android | `assets/eclipse/plugins` of the APK for the bindings; the libraries are packaged as `lib<id>.so` |
| webOS | `$HOME/plugins` |
| Linux | `plugins` beside the program |

A host provider and a session provider come as a pair (`host-provider/1`, `session-provider/1`). With both installed
and switched on, starting co-op uses them; without them co-op runs as it always has. Ordinary streams never use a
plugin.

The libraries run inside the app, with its rights. Only the app's installation may write to the directory.

On Android an APK can only install files named `lib*.so`, away from the bindings. `plugin_stage()` therefore copies
each library next to its binding, inside the app's private data, before the manager looks.

## The contract

It is the SDK's `runtime/stream-providers.md`: `authorize`, `negotiate`, `start`, `pump`, `stop`, stream-io/1 and
the report and reply formats. `plugin_session.c` is the app's side. What follows is only what Eclipse adds. Every
addition is an extra member or an extra event, so a provider written for the SDK's own player works here unchanged.

### The request

`viewer.max_video_bytes` is 8 MiB, `viewer.max_pixels` 8192x4320. `mode` is the whole picture, both halves together.
Co-op is described in `invocation`:

| Member | Meaning |
|---|---|
| `eclipse` | the app's version |
| `kind` | `"coop"` |
| `orientation` | `"vertical"` (a vertical seam: side by side, player 1 left) or `"horizontal"` (stacked, player 1 above) |
| `hdr` | HDR may be used if both PCs offer it |
| `refresh_x100` | the display's refresh rate in 1/100 Hz, 0 when unknown |
| `key_dir` | directory with the client certificate and key the PCs are paired with |
| `peer` | the app's own executable, for a provider that runs its second connection in a process of its own |
| `host_bitrate_kbps` | bitrate for each PC, 0 for the default |
| `stream_mode`, `gpu_hevc`, `host_tuning` | the co-op settings of the same names |
| `hosts` | two objects, player 1's PC first |

Each host has `address`, `http_port`, `https_port`, `uuid`, `name`, `app_id`, `app_name`, `pads` (numbers of the
controllers that play there; one may be on both) and, when the user set one, `volume` (`pc`, `programs`).

### The negotiation reply

`"audio":{"rate":48000,"channels":2}` lets the app open its sound output before the stream starts. Without it the
output opens at the first block.

A `negotiate` that fails may write the `error` message below instead of a reply, and the user is shown its text. The
SDK has no way to say why.

### Reports to the provider

| Report | Addition |
|---|---|
| `scroll` | `"fine":[x,y]` in 1/120 of a click; `x` and `y` stay whole clicks |
| `motion`, `pad_touch` | `"pad"`, the controller's number: the SDK only reports the first controller |
| `additional` | `"capabilities"` for each controller |
| `quit` | new, sent before `stop`: close the applications on **both** PCs. Without it `stop` only disconnects |

### Messages from the provider

`submit("data-output")` with encoding `application/x-eclipse-event+json` and the JSON object as `descriptor`. The
result is -1 for a kind or values the app does not understand; the stream goes on.

| `kind` | Members |
|---|---|
| `rumble` | `pad`, `low`, `high` (0-65535, until changed) |
| `trigger_rumble` | `pad`, `left`, `right` |
| `led` | `pad`, `r`, `g`, `b` |
| `motion` | `pad`, `sensor`, `rate`: start or stop (0) a motion sensor |
| `hdr` | `enabled` and optionally `metadata`: `red_x` ... `white_y`, `max_luminance`, `min_luminance`, `max_cll`, `max_fall`, in the units of `SS_HDR_METADATA`. Only after `start` |
| `stats` | about once a second, for the statistics overlay, each optional: `rtt_ms` with `rtt_variance_ms`; `dropped`, pictures the network lost since the last one; `host_10us` with `submitted`, the sum of the PC's processing times (in 1/10 ms) and the pictures it is for |
| `notice` | `text` shown over the picture; empty hides it |
| `error` | `text`: why the stream is about to fail, shown to the user |

An H.265 provider may send pictures that are only there for later ones to refer to (`pic_output_flag` 0), as the co-op
plugin's exact join does: two for every picture shown. The app never shows them, on Android even where the decoder hands
them back, and leaves them out of the statistics, so the frame rate shown is that of the pictures seen. Each access unit is
one message.

`submit("video")` returns 1 only when the decoder really needs an independent picture. A provider should pass that on
to its hosts and otherwise not ask for one.

## Tests

`tests/app/plugins` builds a provider as a plugin author would, with the SDK's headers only, and runs it through the
SDK's real manager. The tests exist only in a build with `ECLIPSE_STREAMING_PLUGINS`.
