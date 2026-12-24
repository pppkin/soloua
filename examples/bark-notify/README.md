# bark-notify

Turn-end Bark push notification plugin for Soloua, ported from the pi
extension. It notifies your phone when a turn ends and Soloua is waiting for
your next input. Soloua has no `ask_question` tool, so only the `turn_end`
hook is implemented.

## Build and install

From this directory (or adjust paths):

```sh
cc -shared -fPIC -I../.. $(pkg-config --cflags json-c) \
   -o ~/.config/soloua/plugins/bark-notify.so \
   bark-notify.c $(pkg-config --libs json-c) -lcurl
```

On macOS use `-dynamiclib` instead of `-shared` and place the result in
`~/.config/soloua/plugins/bark-notify.so` or `.dylib`.

Copy `bark-notify.json.example` to `~/.config/soloua/bark-notify.json` and set
your Bark key. The plugin also falls back to `~/.pi/agent/bark-notify.json`
when no Soloua config exists.

## Config

- `enabled`: send notifications (default `true`).
- `server`: Bark server base URL (default `https://api.day.app`).
- `key`: Bark device key; no notifications are sent when empty.
- `group`: Bark group (default `soloua`).
- `minRunSeconds`: skip turns shorter than this (default `8`).
- `onSettled`: send on turn end (default `true`).
- `showProject`: prefix the title with the working directory name (default `true`).

`delaySeconds`, `onQuestion`, and `timeSensitive` from the pi config are
accepted but ignored. A Soloua hook worker is one-shot, so it cannot keep a
timer or cancel a pending push; notifications are sent immediately at
`turn_end`. Use `minRunSeconds` to suppress quick turns.
